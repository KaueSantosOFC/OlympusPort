// PC test of Gow3LightCull::FastLoops (A277) against dumped GLSL (not shipped): writes <out dir>/<name>.fast.vert next
// to a copy of the original <name>.orig.vert for every shader CheckShader accepts, for out/uam_host/uam to compile.
#include "../switch/gpulib/shim/gow3_lightcull.h"
#include <cstdio>
#include <fstream>
#include <sstream>
int main(int argc, char** argv) {
    if (argc < 3) return 2;
    const std::string dir = argv[1];
    for (int i = 2; i < argc; i++) {
        std::ifstream f(argv[i]);
        std::stringstream ss;
        ss << f.rdbuf();
        const std::string g = ss.str();
        const auto r = Gow3LightCull::CheckShader(g);
        std::string why;
        const std::string fast = r.ok ? Gow3LightCull::FastLoops(g, &why) : std::string();
        std::string name = argv[i];
        name = name.substr(name.rfind('/') + 1);
        std::printf("%s: check %d (%s) rapido %s\n", name.c_str(), r.ok, r.why.c_str(), fast.empty() ? why.c_str() : "ok");
        if (fast.empty()) continue;
        std::ofstream(dir + "/" + name + ".orig.vert") << g;
        std::ofstream(dir + "/" + name + ".fast.vert") << fast;
    }
}
