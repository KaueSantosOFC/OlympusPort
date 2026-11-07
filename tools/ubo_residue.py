#!/usr/bin/env python3
"""Prototype: the uniform buffer reads whose word index is known modulo 4 read their component
directly instead of through gow3u_pick (4 loads + selects).

    ubo_residue.py <in.glsl> <out.glsl>

Works on the GLSL as the console compiles it (after ConvertToUbo): reads look like
    gow3u_pick(gow3u_<inst>.data[uint(<E>) >> 2u], uint(<E>) & 3u)
Each scalar variable's value is tracked as "r modulo m" (m a power of two; m = 1: unknown) through
+, *, <<, >>, & and casts; a variable assigned more than once gets what all its assignments agree on.
"""
import re
import sys

CAP = 1 << 16


def tz(c):
    n = 0
    while c and not (c & 1):
        c >>= 1
        n += 1
    return n if c else 32


def meet(a, b):
    (ma, ra), (mb, rb) = a, b
    m = min(ma, mb)
    while m > 1 and (ra % m) != (rb % m):
        m >>= 1
    return (m, ra % m if m > 1 else 0)


class Expr:
    """A tiny recursive-descent evaluator over SPIRV-Cross expressions (residues only)."""

    def __init__(self, text, env):
        self.toks = re.findall(r"\d+\.\d+(?:[eE][-+]?\d+)?|0x[0-9a-fA-F]+u?|\d+u?|[A-Za-z_]\w*|>>|<<|[-+*/&|()^,.\[\]~!<>=?:]", text)
        self.i = 0
        self.env = env

    def peek(self):
        return self.toks[self.i] if self.i < len(self.toks) else None

    def take(self):
        t = self.peek()
        self.i += 1
        return t

    def parse(self):
        v = self.shift()
        return v

    def shift(self):
        v = self.add()
        while self.peek() in (">>", "<<"):
            op = self.take()
            c = self.add()
            if c[0] < CAP:  # shift amount unknown
                v = (1, 0)
                continue
            s = c[1]
            if op == "<<":
                v = (min(v[0] << s, CAP), (v[1] << s) % min(v[0] << s, CAP)) if v[0] > 1 else (min(1 << s, CAP), 0)
            else:
                m = v[0] >> s if v[0] >= (1 << s) else 1
                v = (m, (v[1] >> s) % m if m > 1 else 0)
        return v

    def add(self):
        v = self.mul()
        while self.peek() in ("+", "-"):
            op = self.take()
            w = self.mul()
            m = min(v[0], w[0])
            if m <= 1:
                v = (1, 0)
            else:
                v = (m, (v[1] + w[1]) % m if op == "+" else (v[1] - w[1]) % m)
        return v

    def mul(self):
        v = self.band()
        while self.peek() in ("*",):
            self.take()
            w = self.band()
            if w[0] >= CAP:
                c = w[1]
                m = min(v[0] * (1 << tz(c)) if v[0] > 1 else (1 << tz(c)), CAP)
                v = (m, (v[1] * c) % m if m > 1 else 0)
            elif v[0] >= CAP:
                c = v[1]
                m = min(w[0] * (1 << tz(c)) if w[0] > 1 else (1 << tz(c)), CAP)
                v = (m, (w[1] * c) % m if m > 1 else 0)
            else:
                m = min((v[0] if v[0] > 1 else 1) * (w[0] if w[0] > 1 else 1), CAP)
                # a product of two values each known modulo a power of two
                if v[0] > 1 and w[0] > 1:
                    m = min(v[0], w[0])
                    v = (m, (v[1] * w[1]) % m)
                else:
                    v = (1, 0)
        return v

    def band(self):
        v = self.unary()
        while self.peek() == "&":
            self.take()
            w = self.unary()
            if w[0] >= CAP and v[0] > 1:
                c = w[1]
                # low bits of c below v's modulus keep v's residue there
                m = v[0]
                v = (m, (v[1] & c) % m) if (c % m) == m - 1 else (1, 0)
            else:
                v = (1, 0)
        return v

    def unary(self):
        t = self.peek()
        if t is None:
            return (1, 0)
        if t == "(":
            self.take()
            v = self.parse()
            if self.peek() == ")":
                self.take()
            return v
        if re.fullmatch(r"0x[0-9a-fA-F]+u?|\d+u?", t):
            self.take()
            return (CAP, int(t.rstrip("u"), 0) % CAP)
        if t in ("uint", "int"):
            self.take()
            if self.peek() == "(":
                self.take()
                v = self.parse()
                if self.peek() == ")":
                    self.take()
                return v
            return (1, 0)
        if re.fullmatch(r"_\d+", t):
            self.take()
            if self.peek() in (".", "["):
                self.skip_postfix()
                return (1, 0)
            return self.env.get(t, (1, 0))
        # anything else (calls, floats, members): unknown, skip the whole operand
        self.take()
        if self.peek() == "(":
            self.skip_group()
        self.skip_postfix()
        return (1, 0)

    def skip_group(self):
        depth = 0
        while self.peek() is not None:
            t = self.take()
            if t in ("(", "["):
                depth += 1
            elif t in (")", "]"):
                depth -= 1
                if depth == 0:
                    return

    def skip_postfix(self):
        while self.peek() in (".", "["):
            if self.take() == ".":
                self.take()
            else:
                depth = 1
                while self.peek() is not None and depth:
                    t = self.take()
                    depth += t == "["
                    depth -= t == "]"


def residues(text):
    assigns = {}
    for m in re.finditer(r"(?:\b(?:uint|int)\s+)?(_\d+)\s*=\s*([^;]+);", text):
        assigns.setdefault(m.group(1), []).append(m.group(2))
    env = {}
    for _ in range(8):  # to a fixed point
        changed = False
        for name, exprs in assigns.items():
            val = None
            for e in exprs:
                v = Expr(e, env).parse()
                val = v if val is None else meet(val, v)
            if env.get(name) != val:
                env[name] = val
                changed = True
        if not changed:
            break
    return env


PICK = re.compile(r"gow3u_pick\((gow3u_\w+)\.data\[uint\((.*?)\) >> 2u\], uint\(\2\) & 3u\)")


def rewrite(text):
    env = residues(text)
    out, n_known, n_all = [], 0, 0
    pos = 0
    for m in PICK.finditer(text):
        n_all += 1
        v = Expr(m.group(2), env).parse()
        if v[0] >= 4:
            n_known += 1
            out.append(text[pos:m.start()])
            out.append("%s.data[uint(%s) >> 2u].%s" % (m.group(1), m.group(2), "xyzw"[v[1] & 3]))
            pos = m.end()
    out.append(text[pos:])
    return "".join(out), n_known, n_all


if __name__ == "__main__":
    src = open(sys.argv[1]).read()
    new, k, a = rewrite(src)
    open(sys.argv[2], "w").write(new)
    print(f"{sys.argv[1]}: {k} de {a} leituras com componente conhecido")
