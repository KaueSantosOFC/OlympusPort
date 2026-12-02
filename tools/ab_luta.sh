#!/bin/bash
# ab_luta.sh <nro|-> <out dir> <seconds> "<A> | <B>": opens the game, reaches the opening fight and runs
# tools/bench_luta.py with an in-game A/B (abcmd 6) over the same stretch; fetches gow3.log
cd "$(dirname "$0")/.."
NRO=$1; S=$2; SECS=$3; AB=$4
timeout 500 python3 tools/autotest.py $NRO $S --shots 40 --keep 2>&1 | grep "^\[auto\]" | grep -v "log em\|captura"
SW="timeout 60 python3 tools/swbot.py -" # the IP: SWBOT_IP or tools/console_ip.txt
$SW click B; sleep 6; $SW click B; sleep 4; $SW click B; sleep 20; $SW click B; sleep 25
timeout $((SECS+120)) python3 tools/bench_luta.py $SECS --ab "$AB" 2>&1 | tail -3
$SW shot $S/g1.jpg >/dev/null 2>&1
$SW raw killGame >/dev/null 2>&1; sleep 3
$SW get /switch/gow3/gow3.log $S/gow3.log >/dev/null
