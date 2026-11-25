#!/bin/bash
# The whole pre-loading cache on the PC (A176): the program lines split by pair over N processes of the ARM64 tool
# (qemu-aarch64: the console's code generation), then joined. Run from the repo root:
#   tools/aot/gerar_tudo.sh <linhas.tsv> <saida> [processos]
# Lines: tools/aot/receitas.py. Needs out/aot_build_arm64/gow3_aot (tools/aot/build.sh with the Arm toolchain and
# AOT_UAM_OBJ) and the kit in $ARM64 (a directory of your choice). Output: tcache_aot.bin/.idx and
# dksh_pack.bin/.idx for sdmc:/switch/gow3/.
set -e
LINES=$1
OUT=$2
N=${3:-$(nproc)}
ARM64=${ARM64:?set ARM64 to the directory with the Arm toolchain and qemu-aarch64}
WADS=${WADS:?set WADS to <your dump>/EXEC/WAD/PS4_LE}
Q=$ARM64/qemu/usr/bin/qemu-aarch64-static
[ -n "$LINES" ] && [ -n "$OUT" ] || { echo "uso: $0 <linhas.tsv> <saida> [processos]"; exit 1; }
mkdir -p $OUT/partes
# a pair's lines stay together (its variants share modules)
awk -F'\t' -v n=$N -v d=$OUT/partes '{ h = 0; s = $2 $3; for (i = 1; i <= length(s); i++) h = (h * 31 + index("0123456789abcdef", substr(s, i, 1))) % 1000003; print > (d "/linhas_" (h % n) ".tsv") }' $LINES
start=$(date +%s)
for i in $(seq 0 $((N - 1))); do
    [ -s $OUT/partes/linhas_$i.tsv ] || continue
    mkdir -p $OUT/partes/$i
    $Q out/aot_build_arm64/gow3_aot gerar $WADS out/shader_scan/hashmap.tsv $OUT/partes/linhas_$i.tsv /dev/null \
        third_party/_ext/GOW3rehooked/assets/shader_cache/recipes-hash2-aes.bin $OUT/partes/$i > $OUT/partes/log_$i.txt 2>&1 &
done
wait
echo "geracao: $(( $(date +%s) - start )) s"
grep -h "^gerado\|^receitas" $OUT/partes/log_*.txt | head -$((2 * N))
python3 tools/aot/juntar.py $OUT $(ls -d $OUT/partes/*/)
