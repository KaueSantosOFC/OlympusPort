// Shader hash map (session 218, pre-loading): for every PS4 shader binary in the game's WADs, the renderer's code hash
// (FNV-1a 64 over the dwords up to the first s_endpgm, gow3_render_dk.cpp ShaderCode) next to GOW3rehooked's
// (PieceHash::ShaderCode with AES-NI over the bytes from the 0xBEEB03FF header to the OrbShdr footer; the Aes function
// below is GOW3rehooked's src/gpu/piece_hash.cpp, GPL-2.0-or-later, cuesta4). Local tool: its output is derived from
// the game and stays on the PC.  hashmap <WAD dir> <out.tsv>
#include <immintrin.h>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <dirent.h>
#include <fcntl.h>
#include <string>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>
#include <unordered_set>
#include <vector>
#include <algorithm>
using u64 = uint64_t;
static u64 Mix64(u64 x) {
    x ^= x >> 33; x *= 0xff51afd7ed558ccdull; x ^= x >> 33; x *= 0xc4ceb9fe1a85ec53ull; return x ^ (x >> 33);
}
__attribute__((target("aes,sse4.1"))) static void Block(const unsigned char* p, __m128i& a, __m128i& b, __m128i& c, __m128i& d) {
    const auto w = _mm_loadu_si128((const __m128i*)p), x = _mm_loadu_si128((const __m128i*)(p + 16));
    const auto y = _mm_loadu_si128((const __m128i*)(p + 32)), z = _mm_loadu_si128((const __m128i*)(p + 48));
    a = _mm_aesenc_si128(a, w); b = _mm_aesenc_si128(b, x); c = _mm_aesenc_si128(c, y); d = _mm_aesenc_si128(d, z);
}
__attribute__((target("aes,sse4.1"))) static u64 AesHash(const void* data, size_t size) {
    const auto* src = (const unsigned char*)data;
    __m128i a = _mm_set_epi64x(0x123456789abcdef0ull, 0xfedcba9876543210ull);
    __m128i b = _mm_set_epi64x(0x243f6a8885a308d3ull, 0x13198a2e03707344ull);
    __m128i c = _mm_set_epi64x(0xa4093822299f31d0ull, 0x082efa98ec4e6c89ull);
    __m128i d = _mm_set_epi64x(0x452821e638d01377ull, 0xbe5466cf34e90c6cull);
    size_t i = 0;
    for (; size - i >= 64; i += 64) Block(src + i, a, b, c, d);
    if (i != size) {
        alignas(16) unsigned char tail[64]{};
        memcpy(tail, src + i, size - i);
        Block(tail, a, b, c, d);
    }
    a = _mm_aesenc_si128(a, b); c = _mm_aesenc_si128(c, d); a = _mm_aesenc_si128(a, c);
    const u64 x = (u64)_mm_cvtsi128_si64(a) ^ (u64)_mm_extract_epi64(a, 1) ^ size;
    return Mix64(x) | 1;
}
static uint32_t R32(const uint8_t* p) { uint32_t v; memcpy(&v, p, 4); return v; }
int main(int argc, char** argv) {
    if (argc < 3) return 1;
    std::vector<std::string> files;
    if (DIR* d = opendir(argv[1])) {
        while (dirent* e = readdir(d)) { std::string n = e->d_name; if (n.size() > 4 && n.substr(n.size() - 4) == ".WAD") files.push_back(n); }
        closedir(d);
    }
    std::sort(files.begin(), files.end());
    FILE* out = fopen(argv[2], "w");
    std::unordered_set<u64> seen;
    size_t total = 0;
    for (const auto& n : files) {
        const std::string path = std::string(argv[1]) + "/" + n;
        const int fd = open(path.c_str(), O_RDONLY);
        struct stat st{};
        if (fd < 0 || fstat(fd, &st) || st.st_size < 64) { if (fd >= 0) close(fd); continue; }
        const size_t size = size_t(st.st_size);
        const auto* data = (const uint8_t*)mmap(nullptr, size, PROT_READ, MAP_PRIVATE, fd, 0);
        for (size_t cur = 0; cur + 28 <= size;) {
            const auto* f = (const uint8_t*)memmem(data + cur, size - cur, "OrbShdr\x07", 8);
            if (!f) break;
            const size_t footer = size_t(f - data);
            cur = footer + 1;
            const uint32_t flags = R32(f + 8), length = flags >> 8, type = (flags >> 2) & 15;
            if (!length || length % 4 || length > footer) continue;
            const size_t latest = footer - length, earliest = latest > 4096 ? latest - 4096 : 0;
            size_t start = latest; bool ok = false;
            for (;;) {
                if (start + 8 <= footer && R32(data + start) == 0xbeeb03ffu && start + (u64(R32(data + start + 4)) + 1) * 8 == footer) { ok = true; break; }
                if (start == earliest) break;
                --start;
            }
            if (!ok) continue;
            u64 fnv = 1469598103934665603ull;
            for (size_t w = 0; w < 16384 && start + w * 4 + 4 <= size; w++) {
                const uint32_t x = R32(data + start + w * 4);
                fnv = (fnv ^ x) * 1099511628211ull;
                if (x == 0xbf810000u) break;
            }
            const u64 aes = AesHash(data + start, footer - start);
            u64 fetch = 0;
            if (type == 1) {
                const size_t at = footer + 28;
                for (size_t i = 0; i < 0x100 && at + (i + 1) * 4 <= size; ++i)
                    if ((R32(data + at + i * 4) & 0xFF80FF00u) == 0xBE802000u) { fetch = AesHash(data + at, (i + 1) * 4); break; }
            }
            total++;
            if (seen.insert(fnv * 0x9E3779B97F4A7C15ull ^ aes).second)
                fprintf(out, "%016llx\t%016llx\t%u\t%016llx\t%s\t%zu\n", (unsigned long long)fnv, (unsigned long long)aes, type,
                        (unsigned long long)fetch, n.c_str(), start);
        }
        munmap((void*)data, size);
        close(fd);
    }
    fclose(out);
    printf("%zu rodapes, %zu pares de hash unicos\n", total, seen.size());
}
