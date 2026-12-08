/* Host benchmark of LibAtrac9 on a RIFF .at9 file (any, e.g. a game's sce_sys/snd0.at9; nothing
 * of it is kept): decodes every frame, prints the time per frame and a hash of the PCM, so an
 * optimization can be checked bit for bit against the version before it.
 *   gcc -O2 -I third_party/LibAtrac9/C/src tools/at9_bench.c \
 *       $(ls third_party/LibAtrac9/C/src/[a-z]*.c) -lm -o at9b && ./at9b file.at9 [passes] */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include "libatrac9.h"

static double now_s(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return t.tv_sec + t.tv_nsec / 1e9;
}

int main(int argc, char **argv)
{
    if (argc < 2) { fprintf(stderr, "uso: %s arquivo.at9 [passadas]\n", argv[0]); return 2; }
    const int passes = argc > 2 ? atoi(argv[2]) : 3;
    FILE *f = fopen(argv[1], "rb");
    if (!f) { perror(argv[1]); return 1; }
    fseek(f, 0, SEEK_END);
    const long size = ftell(f);
    fseek(f, 0, SEEK_SET);
    unsigned char *file = malloc(size);
    if (fread(file, 1, size, f) != (size_t)size) return 1;
    fclose(f);
    /* RIFF chunks: fmt (the config data at 0x40 of the file's WAVEFORMATEXTENSIBLE + 0x10) and data */
    unsigned char config[4] = {0};
    const unsigned char *data = NULL;
    uint32_t data_size = 0;
    for (long p = 12; p + 8 <= size;) {
        uint32_t len;
        memcpy(&len, file + p + 4, 4);
        if (!memcmp(file + p, "fmt ", 4)) memcpy(config, file + p + 8 + 0x2c, 4);
        if (!memcmp(file + p, "data", 4)) { data = file + p + 8; data_size = len; }
        p += 8 + len + (len & 1);
    }
    if (!data) { fprintf(stderr, "sem chunk data\n"); return 1; }
    void *h = Atrac9GetHandle();
    if (Atrac9InitDecoder(h, config)) { fprintf(stderr, "config invalida\n"); return 1; }
    Atrac9CodecInfo info;
    Atrac9GetCodecInfo(h, &info);
    printf("%d canais, %d Hz, %d amostras por quadro, %d quadros por superquadro de %d bytes\n", info.channels, info.samplingRate,
           info.frameSamples, info.framesInSuperframe, info.superframeSize);
    short *pcm = malloc(sizeof(short) * info.frameSamples * info.channels);
    double best = 1e9;
    uint64_t hash = 0;
    long frames = 0;
    for (int pass = 0; pass < passes; pass++) {
        Atrac9ReleaseHandle(h);
        h = Atrac9GetHandle();
        Atrac9InitDecoder(h, config);
        hash = 0xcbf29ce484222325ull;
        frames = 0;
        const double t0 = now_s();
        for (uint32_t at = 0; at + info.superframeSize <= data_size; at += info.superframeSize) {
            const unsigned char *in = data + at;
            for (int i = 0; i < info.framesInSuperframe; i++) {
                int used = 0;
                if (Atrac9Decode(h, in, pcm, &used)) { fprintf(stderr, "erro no quadro %ld\n", frames); return 1; }
                in += used;
                frames++;
                const unsigned char *b = (const unsigned char *)pcm;
                for (size_t k = 0; k < sizeof(short) * info.frameSamples * info.channels; k++) hash = (hash ^ b[k]) * 0x100000001b3ull;
            }
        }
        const double t = now_s() - t0;
        if (t < best) best = t;
    }
    printf("%ld quadros, melhor passada %.3f s = %.2f us por quadro; hash do PCM %016llx\n", frames, best, best / frames * 1e6,
           (unsigned long long)hash);
    return 0;
}
