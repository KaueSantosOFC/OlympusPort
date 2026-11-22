// PC test of switch/gpulib/shim/gow3_lightcull.h against dumped GLSL (not shipped)
#include "../switch/gpulib/shim/gow3_lightcull.h"
#include <cstdio>
#include <fstream>
#include <sstream>
int main(int argc, char** argv) {
    for (int i = 1; i < argc; i++) {
        std::ifstream f(argv[i]);
        std::stringstream ss;
        ss << f.rdbuf();
        const auto r = Gow3LightCull::CheckShader(ss.str(), true);
        std::printf("%s: ok=%d bloco=%d luzes=%d flag=%d why=%s\n", argv[i], r.ok, r.block_binding, r.lights_binding, r.flag_word, r.why.c_str());
        std::printf("%s", r.trace.c_str());
        for (int k = 0; k < 5; k++) std::printf("  laco %d 0x%016llxull\n", k + 1, (unsigned long long)r.loop_hash[k]);
    }
}
