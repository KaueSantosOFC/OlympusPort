"""Helpers to locate recompiled functions inside the generated C sources."""
import re

FUNC_RE = re.compile(r'^void f_0x([0-9a-f]+)\(X64Ctx \*ctx\) \{\n', re.M)


def func_end(text, open_brace):
    """Index just past the '}' matching the '{' at open_brace (skips strings, chars, comments)."""
    depth, i, n = 0, open_brace, len(text)
    while i < n:
        c = text[i]
        if c == '"' or c == "'":
            i += 1
            while i < n and text[i] != c:
                i += 2 if text[i] == '\\' else 1
        elif text.startswith('/*', i):
            i = text.find('*/', i + 2) + 1
        elif text.startswith('//', i):
            i = text.find('\n', i)
        elif c == '{':
            depth += 1
        elif c == '}':
            depth -= 1
            if depth == 0:
                return i + 1
        i += 1
    raise ValueError('unbalanced braces')


def functions(text):
    """Yield (rva, start, end) for every recompiled function; end includes the trailing newline."""
    for m in FUNC_RE.finditer(text):
        end = func_end(text, m.end() - 2)
        if text.startswith('\n', end):
            end += 1
        yield int(m.group(1), 16), m.start(), end
