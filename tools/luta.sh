#!/bin/bash
# luta.sh <nro|-> <out dir> [flag=value ...]: opens the game, skips the credits, New Game, skips the cutscene, stays
# 150 s in the opening fight, takes a screenshot and fetches gow3.log (the console via sys-botbase, tools/autotest.py)
cd "$(dirname "$0")/.."
NRO=$1; S=$2; shift 2
timeout 500 python3 tools/autotest.py $NRO $S "$@" --shots 40 --keep 2>&1 | grep "^\[auto\]" | grep -v "log em\|captura"
SW="timeout 60 python3 tools/swbot.py -" # the IP: SWBOT_IP or tools/console_ip.txt
$SW click B; sleep 6; $SW click B; sleep 4; $SW click B; sleep 20; $SW click B; sleep 150
$SW shot $S/g1.jpg >/dev/null 2>&1
$SW raw killGame >/dev/null 2>&1; sleep 3
$SW get /switch/gow3/gow3.log $S/gow3.log >/dev/null
