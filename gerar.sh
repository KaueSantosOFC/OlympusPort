#!/bin/sh
# OlympusPort: from your PS4 dump to the Switch package, inside the build container (podman, or docker).
#
#   ./gerar.sh <dump folder> [options of scripts/pacote.py]     e.g. ./gerar.sh ~/dumps/CUSA01623
#   ./gerar.sh --de nro                                         rebuild only the NRO and the package
#   ./gerar.sh --help                                           the steps and options
#
# The image (tools/container/Containerfile: devkitA64 + UAM's build tools + iced-x86) is built on the first run
# and again whenever that file changes. The dump is mounted read-only.
set -eu
cd "$(dirname "$0")"
if command -v podman >/dev/null 2>&1; then
    CT=podman; USER_OPT=""
elif command -v docker >/dev/null 2>&1; then
    CT=docker; USER_OPT="--user $(id -u):$(id -g)"
else
    echo "gerar.sh: precisa do podman ou do docker" >&2; exit 1
fi
IMG="olympusport-build:$(sha256sum tools/container/Containerfile | cut -c1-12)"
if [ -z "$($CT images -q "$IMG" 2>/dev/null)" ]; then
    echo "== imagem de build ($IMG, so na primeira vez)"
    $CT build -t "$IMG" -f tools/container/Containerfile tools/container
fi
# the dump (the first argument that is not an option) is mounted at /dump; a --receitas file is copied to out/
DUMP_DIR=""
n=$#
prev=""
for arg in "$@"; do
    if [ "$prev" = "--receitas" ]; then
        [ -f "$arg" ] || { echo "gerar.sh: $arg nao existe" >&2; exit 1; }
        mkdir -p out && cp "$arg" out/receitas.bin && arg=out/receitas.bin
    elif [ "$prev" = "--de" ] || [ "$prev" = "--ate" ] || [ "$prev" = "--jobs" ]; then
        :
    elif [ -z "$DUMP_DIR" ] && [ "${arg#-}" = "$arg" ]; then
        [ -d "$arg" ] || { echo "gerar.sh: $arg nao e uma pasta" >&2; exit 1; }
        DUMP_DIR=$(cd "$arg" && pwd)
        arg=/dump
    fi
    prev=$arg
    set -- "$@" "$arg"
done
shift "$n"
# shellcheck disable=SC2086
if [ -n "$DUMP_DIR" ]; then
    exec $CT run --rm --security-opt label=disable $USER_OPT -e HOME=/tmp -e PYTHONUNBUFFERED=1 -v "$PWD:/w" -v "$DUMP_DIR:/dump:ro" -w /w \
        "$IMG" python3 scripts/pacote.py "$@"
fi
exec $CT run --rm --security-opt label=disable $USER_OPT -e HOME=/tmp -e PYTHONUNBUFFERED=1 -v "$PWD:/w" -w /w "$IMG" python3 scripts/pacote.py "$@"
