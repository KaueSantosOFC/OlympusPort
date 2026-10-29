/* Host check of switch/uam/gow3_uam.cpp: compiles every file given (.vert/.frag) in one process
 * and compares each module with <file>.dksh written by the uam command line tool. */
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>
#include "../../switch/uam/gow3_uam.h"

static std::vector<char> ReadFile(const std::string& path) {
    std::vector<char> data;
    if (FILE* f = std::fopen(path.c_str(), "rb")) {
        std::fseek(f, 0, SEEK_END);
        data.resize(std::ftell(f));
        std::fseek(f, 0, SEEK_SET);
        if (std::fread(data.data(), 1, data.size(), f) != data.size()) data.clear();
        std::fclose(f);
    }
    return data;
}

int main(int argc, char** argv) {
    int same = 0, differ = 0, failed = 0, missing = 0;
    for (int i = 1; i < argc; i++) {
        const std::string path = argv[i];
        const int stage = path.size() > 5 && path.compare(path.size() - 5, 5, ".frag") == 0 ? Gow3UamFragment : Gow3UamVertex;
        std::vector<char> glsl = ReadFile(path);
        glsl.push_back(0);
        char log[4096];
        size_t size = 0;
        void* module = gow3_uam_compile(stage, glsl.data(), &size, log, sizeof(log));
        const std::vector<char> expected = ReadFile(path + ".dksh");
        if (!module) {
            failed++;
            if (!expected.empty()) std::printf("FALHA mas o uam compilou: %s\n%s\n", path.c_str(), log);
            continue;
        }
        if (expected.empty()) missing++;
        else if (expected.size() == size && !std::memcmp(expected.data(), module, size)) same++;
        else {
            differ++;
            std::printf("DIFERENTE: %s (%zu vs %zu bytes)\n", path.c_str(), size, expected.size());
        }
        std::free(module);
    }
    std::printf("iguais %d, diferentes %d, falhas %d, sem referencia %d\n", same, differ, failed, missing);
    return differ ? 1 : 0;
}
