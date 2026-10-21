#!/usr/bin/env bash
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
RECOMP_DIR="$(cd "${SCRIPT_DIR}/.." && pwd)"
PROJECT_ROOT="$(cd "${RECOMP_DIR}/../.." && pwd)"

echo "=== 1. Assembling and linking test cases with GCC 14 container ==="
podman run --rm -v "${PROJECT_ROOT}:/w:Z" -w "/w/tools/x64recomp/tests" docker.io/library/gcc:14 bash -c '
    as -64 asm_cases.s -o asm_cases.o
    ld -Ttext 0x400000 -e test_all asm_cases.o -o asm_cases.elf
    echo "Assembled and linked asm_cases.elf"
'

echo "=== 2. Running x64recomp static recompiler ==="
"${PROJECT_ROOT}/.venv-nx/bin/python" "${RECOMP_DIR}/recompiler.py" \
    --elf "${SCRIPT_DIR}/asm_cases.elf" \
    --out "${SCRIPT_DIR}/generated.c" \
    --report

echo "=== 3. Compiling and running differential verification test (Host x86_64) ==="
podman run --rm -v "${PROJECT_ROOT}:/w:Z" -w "/w/tools/x64recomp/tests" docker.io/library/gcc:14 bash -c '
    gcc -std=c11 -O2 -Wall -Wextra -I.. generated.c ../runtime/x64ctx.c test_harness.c -o test_runner -lm
    ./test_runner
'

echo "=== 4. Cross-compiling recompiled code for Nintendo Switch Lite (AArch64 Cortex-A57) ==="
podman run --rm -v "${PROJECT_ROOT}:/w:Z" -w "/w/tools/x64recomp/tests" docker.io/devkitpro/devkita64:latest bash -c '
    /opt/devkitpro/devkitA64/bin/aarch64-none-elf-gcc -std=c11 -O2 -Wall -Wextra -Werror \
        -march=armv8-a+crc+crypto -mtune=cortex-a57 -mtp=soft -fPIE \
        -I.. -I/opt/devkitpro/libnx/include \
        -c generated.c ../runtime/x64ctx.c
    echo "SUCCESS: Recompiled code and runtime compiled cleanly for AArch64 Cortex-A57!"
'

echo "=== ALL TESTS COMPLETED SUCCESSFULLY! ==="
