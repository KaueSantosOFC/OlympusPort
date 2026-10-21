#!/usr/bin/env bash
# Resolve the [CRASH] report of a Switch log to source functions.
# Usage: scripts/symbolize_crash.sh [.logs/gow3.log]
set -euo pipefail
ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
LOG="${1:-$ROOT/.logs/gow3.log}"
LINE=$(grep -a "^\[CRASH\].*pc_elf=" "$LOG" | tail -1 || true)
if [ -z "$LINE" ]; then echo "Nenhum relatorio [CRASH] em $LOG"; exit 1; fi
echo "$LINE"
ADDRS=$(echo "$LINE" | grep -oE "(pc_elf|lr_elf)=0x[0-9a-f]+" | cut -d= -f2 | tr '\n' ' ')
podman run --rm --security-opt label=disable -v "$ROOT:/w" -w /w/switch docker.io/devkitpro/devkita64:latest \
    /opt/devkitpro/devkitA64/bin/aarch64-none-elf-addr2line -f -C -e gow3_switch.elf $ADDRS
grep -a "^\[CRASH\] guest\|^\[CRASH\] ultimos" "$LOG" | tail -3
