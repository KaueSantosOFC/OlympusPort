#!/usr/bin/env python3
"""Sends one live command to the running game (sdmc:/switch/gow3/live_cmd.txt) through sys-botbase.

    live_cmd.py "<command>"      e.g. live_cmd.py "dof 0", live_cmd.py "quadromedido 1"
"""
import os
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from swbot import Bot, console_ip  # noqa: E402

b = Bot(console_ip(), timeout=60)
b.file_write('/switch/gow3/live_cmd.txt', (sys.argv[1] + '\n').encode())
