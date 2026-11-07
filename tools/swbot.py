#!/usr/bin/env python3
"""Client for sys-botbase (masagrator fork, 2.6-files-kill) on the Switch, port 6000.

    swbot.py <ip> version
    swbot.py <ip> ls /switch/gow3
    swbot.py <ip> get /switch/gow3/gow3.log <local file>
    swbot.py <ip> put <local file> /switch/gow3/gow3_switch.nro
    swbot.py <ip> shot <local .jpg>
    swbot.py <ip> click A | press LSTICK | release LSTICK
    swbot.py <ip> combo LSTICK RSTICK          (held together for 150 ms)
    swbot.py <ip> raw "<command line>"

The console's IP: pass "-" to take it from console_ip() (the SWBOT_IP environment variable, or the first line of
tools/console_ip.txt, a local file kept out of git).
"""
import os
import socket
import sys
import time


def console_ip():
    """The console's IP: SWBOT_IP (or SWITCH_IP), else the first line of tools/console_ip.txt (not in git)."""
    ip = os.environ.get("SWBOT_IP") or os.environ.get("SWITCH_IP")
    if not ip:
        path = os.path.join(os.path.dirname(os.path.abspath(__file__)), "console_ip.txt")
        if os.path.exists(path):
            ip = open(path).read().split("\n")[0].strip()
    if not ip:
        sys.exit("[swbot] the console's IP: set SWBOT_IP=<ip> or write it in tools/console_ip.txt")
    return ip


class Bot:
    def __init__(self, ip, port=6000, timeout=30.0):
        self.s = socket.create_connection((ip, port), timeout=timeout)
        self.buf = b""

    def send(self, line):
        self.s.sendall(line.encode() + b"\r\n")

    def readline(self):
        while b"\n" not in self.buf:
            chunk = self.s.recv(65536)
            if not chunk:
                raise ConnectionError("connection closed")
            self.buf += chunk
        line, _, self.buf = self.buf.partition(b"\n")
        return line.rstrip(b"\r").decode(errors="replace")

    def readexact(self, n):
        while len(self.buf) < n:
            chunk = self.s.recv(min(1 << 20, n - len(self.buf) + 65536))
            if not chunk:
                raise ConnectionError("connection closed")
            self.buf += chunk
        data, self.buf = self.buf[:n], self.buf[n:]
        return data

    def cmd(self, line):
        self.send(line)
        return self.readline()

    def file_list(self, path):
        self.send("fileList " + path)
        out = []
        while True:
            line = self.readline()
            if not line:
                return out
            out.append(line)

    def file_read(self, path):
        self.send("fileRead " + path)
        n = int(self.readline())
        if n < 0:
            raise FileNotFoundError(path)
        return self.readexact(n)

    def file_write(self, path, data):
        self.s.sendall(b"fileWrite %s %d\r\n" % (path.encode(), len(data)) + data)
        return self.readline()

    def screenshot(self):
        # pixelPeek: the JPG as hex text on one line
        line = self.cmd("pixelPeek")
        return bytes.fromhex(line.strip())


def main():
    if len(sys.argv) < 3:
        print(__doc__)
        return 2
    ip = console_ip() if sys.argv[1] == "-" else sys.argv[1]
    op, args = sys.argv[2], sys.argv[3:]
    bot = Bot(ip)
    if op == "version":
        print(bot.cmd("getVersion"))
    elif op == "ls":
        print("\n".join(bot.file_list(args[0])))
    elif op == "get":
        data = bot.file_read(args[0])
        open(args[1], "wb").write(data)
        print(f"{len(data)} bytes -> {args[1]}")
    elif op == "put":
        data = open(args[0], "rb").read()
        print(bot.file_write(args[1], data))
    elif op == "shot":
        jpg = bot.screenshot()
        open(args[0], "wb").write(jpg)
        print(f"{len(jpg)} bytes -> {args[0]}")
    elif op in ("click", "press", "release"):
        bot.send(f"{op} {args[0]}")
    elif op == "combo":
        for b in args:
            bot.send(f"press {b}")
        time.sleep(0.15)
        for b in args:
            bot.send(f"release {b}")
    elif op == "raw":
        print(bot.cmd(args[0]))
    else:
        print(__doc__)
        return 2
    return 0


if __name__ == "__main__":
    sys.exit(main())
