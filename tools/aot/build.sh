#!/bin/bash
# Host (x86-64 Linux) build of the shader translator for the pre-loading tool (session 218). Run from the repo root:
#   podman run --rm --security-opt label=disable -v $PWD:/w -w /w docker.io/library/gcc:15 tools/aot/build.sh
# Same sources and defines as switch/gpulib (devkitA64 GCC 15.2 there, GCC 15 here) so the GLSL comes out the same;
# the Switch-only files are left out and tools/aot/host_stubs.cpp stands in for deko3d, libnx and the runtime.
# ARM64 (same code generation as the console: GCC evaluates call arguments in a target dependent order), from the
# host with the Arm GNU toolchain 15.2 and run under qemu-aarch64 user mode (both in $ARM64, a directory of your choice):
#   CXX=<toolchain>/bin/aarch64-none-linux-gnu-g++ AOT_OUT=out/aot_build_arm64 AOT_LDFLAGS=-static \
#     AOT_UAM_OBJ=out/uam_arm64/gow3_uam.o tools/aot/build.sh
#   qemu-aarch64-static out/aot_build_arm64/gow3_aot validar ...   (x86-64 build: same operations, other order in 215/229)
set -e
ROOT=$PWD
OUT=$ROOT/${AOT_OUT:-out/aot_build}
CXX=${CXX:-g++}
mkdir -p $OUT/obj
SHADPS4=$ROOT/gpu/shadps4
TP=$ROOT/gpu/third_party
SC=$ROOT/third_party/SPIRV-Cross
mkdir -p $OUT/gen
cmake_hash() { :; }
# the translator hash header, as switch/gpulib/translator_hash.cmake writes it (copied from the Switch build)
cp $ROOT/switch/gpulib/build/gow3_translator_hash.h $OUT/gen/ 2>/dev/null || echo '#define GOW3_TRANSLATOR_HASH 0ull' > $OUT/gen/gow3_translator_hash.h
SRCS=$( (find $SHADPS4/shader_recompiler -name '*.cpp'; find $TP/sirit/src -name '*.cpp';
  echo $SC/spirv_cross.cpp $SC/spirv_parser.cpp $SC/spirv_cross_parsed_ir.cpp $SC/spirv_cfg.cpp $SC/spirv_glsl.cpp;
  ls $ROOT/switch/gpulib/shim/*.cpp | grep -v -E 'gow3_dk_sys|gow3_render\.cpp|switch_boost_throw|switch_new|gow3_dk_ext|gow3_texture';
  echo $SHADPS4/video_core/amdgpu/pixel_format.cpp $SHADPS4/video_core/amdgpu/tiling.cpp;
  ls $ROOT/tools/aot/*.cpp | grep -v uam_stub) | tr ' ' '\n' | grep -v '^$')
INC="-I$OUT/gen -I$ROOT/tools/aot/include -I$ROOT/switch/gpulib/shim -I$ROOT/gpu/shim -I$SHADPS4 -I$TP/gcn/include -I$TP/sirit/include -I$TP/sirit/src \
 -I$TP/sirit/externals/SPIRV-Headers/include -I$ROOT/third_party/magic_enum/include -I$TP/half/include -I$ROOT/third_party/boost \
 -I$ROOT/third_party/fmt/include -I$SC -I$ROOT/third_party/deko3d/include"
DEFS="-DFMT_HEADER_ONLY -DNDEBUG -D__SWITCH__ -DBOOST_CONTAINER_USER_DEFINED_THROW_CALLBACKS -DGOW3_AOT_HOST ${AOT_DEFS:-}"
FLAGS="-std=c++23 -O2 -fno-strict-aliasing -ffunction-sections -Wno-deprecated-declarations -Wno-missing-field-initializers -w"
export INC DEFS FLAGS OUT ROOT CXX
echo "$SRCS" | xargs -P $(nproc) -I{} sh -c 'o=$OUT/obj/$(echo {} | sed "s#$ROOT/##; s#/#_#g").o; if [ ! -f $o ] || [ {} -nt $o ]; then $CXX $FLAGS $DEFS $INC -c {} -o $o 2>>$OUT/errors.txt || echo "FALHOU {}"; fi'
rm -f $OUT/obj/tools_aot_uam_stub.cpp.o; [ -n "$AOT_UAM_OBJ" ] || $CXX $FLAGS -c $ROOT/tools/aot/uam_stub.cpp -o $OUT/obj/tools_aot_uam_stub.cpp.o
$CXX -o $OUT/gow3_aot $OUT/obj/*.o $AOT_UAM_OBJ -lpthread ${AOT_LDFLAGS:-} 2> $OUT/link.txt && echo "ligado: $OUT/gow3_aot" || { echo "ligacao falhou"; grep -o "undefined reference to \`[^']*'" $OUT/link.txt | sort -u | head -80; }
