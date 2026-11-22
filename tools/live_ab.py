#!/usr/bin/env python3
"""Live A/B through sys-botbase (session 218). Run from the repo root.

live_ab.py ab "<setup cmds; ...>" "A | B" ["C | D" ...]   abcmd 6 per spec, 75 s each, B left active
live_ab.py static <out_prefix> "<setup>" <wait_s> "cmds A" ["cmds B" ...]  live.txt saved after each"""
import os, sys, time
sys.path.insert(0, 'tools')
from swbot import Bot, console_ip
b = Bot(console_ip(), timeout=30)
def cmd(c):
    b.file_write('/switch/gow3/live_cmd.txt', (c + '\n').encode()); time.sleep(4)
def first():
    return b.file_read('/switch/gow3/live.txt').decode('utf-8', 'replace').split('\n', 1)[0]
mode = sys.argv[1]
if mode == 'ab':
    for c in sys.argv[2].split(';'):
        if c.strip(): cmd(c.strip())
    for spec in sys.argv[3:]:
        cmd(f'abcmd 6 {spec}')
        time.sleep(71)
        l = first()
        print('==', spec, '->', l[l.find('A/B'):][:200] if 'A/B' in l else l[:200])
        cmd(f'abcmd 0 {spec.split("|")[1].strip()}')
else:
    prefix, setup, wait = sys.argv[2], sys.argv[3], int(sys.argv[4])
    for c in setup.split(';'):
        if c.strip(): cmd(c.strip())
    for i, spec in enumerate(sys.argv[5:]):
        for c in spec.split(';'):
            if c.strip(): cmd(c.strip())
        time.sleep(wait)
        open(f'{prefix}_{i}.txt', 'wb').write(b.file_read('/switch/gow3/live.txt'))
