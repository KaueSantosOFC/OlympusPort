/* Four-core mode (A181; the layout of renut-nx docs/four-core-mode.md, after NetherSX2_nx's 4-core support).
 *
 * A Switch application gets cores 0-2 (svcGetInfo(InfoType_CoreMask) = 0x7); core 3 belongs to the system. A process
 * whose NPDM grants CPU ids 0-3 gets all four. The game is launched through a title takeover (another game's NPDM) or
 * a forwarder: Sphaira's "Install Forwarder" makes one whose program id comes from the NRO's path (sphaira
 * source/owo.cpp: the first 8 bytes of the SHA-256 of the path written twice, as 05xxxxxxxxxxx000, or 01xxxxxxxxxxx000
 * with bit 12 clear in its native-game mode). Running as that forwarder, the game writes its own NPDM (CPU ids 0-3,
 * address space 39-bit as retail games) to sdmc:/atmosphere/contents/<id>/exefs/main.npdm, which Atmosphere's loader
 * takes instead of the forwarder's from the next launch on. Under a title takeover nothing is written (the file would
 * replace that game's NPDM).
 *
 * With core 3 the runtime's background threads go there (shader translation and compiles, the SD and log writers,
 * the I/O, watchdog, profiler and pad threads) and the game's own threads keep cores 0-2 to themselves.
 * sdmc:/switch/gow3/sem_nucleo3: core 3 left unused (the mask is still logged). */
#include <switch.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include "four_core.h"
#include "forwarder_npdm.h"

extern int __system_argc;
extern char **__system_argv;

static uint64_t s_mask = 0x7;
static int s_use_core3 = 0;
static int s_forwarder = 0; /* A302: started by Sphaira's forwarder of this NRO */
static char s_status[256] = "nao iniciado";

static uint32_t read32(const unsigned char *p) {
    uint32_t v;
    memcpy(&v, p, 4);
    return v;
}

/* whether `program` is the id Sphaira gives a forwarder of this NRO (its path with "sdmc:" and without) */
static int sphaira_forwarder_of_this_nro(uint64_t program) {
    if (__system_argc <= 0 || !__system_argv || !__system_argv[0] || !__system_argv[0][0]) return 0;
    const char *path = __system_argv[0];
    const char *rooted = strncmp(path, "sdmc:", 5) == 0 ? path + 5 : path;
    char form[2][300];
    snprintf(form[0], sizeof(form[0]), "sdmc:%s", rooted);
    snprintf(form[1], sizeof(form[1]), "%s", rooted);
    for (int i = 0; i < 2; i++) {
        char twice[600];
        const int n = snprintf(twice, sizeof(twice), "%s%s", form[i], form[i]);
        if (n <= 0 || n >= (int)sizeof(twice)) continue;
        uint64_t digest[4] = {0};
        sha256CalculateHash(digest, twice, (size_t)n);
        const uint64_t h = digest[0];
        if (program == (0x0500000000000000ull | (h & 0x00FFFFFFFFFFF000ull)) || program == (0x0100000000000000ull | (h & 0x00FFFFFFFFFFE000ull)))
            return 1;
    }
    return 0;
}

/* the NPDM with `program` in ACI0 and in ACID's range, at the forwarder's ExeFS replacement path */
static void ensure_npdm(uint64_t program) {
    unsigned char npdm[sizeof(g_forwarder_npdm)];
    memcpy(npdm, g_forwarder_npdm, sizeof(npdm));
    const uint32_t aci0 = read32(npdm + 0x70), acid = read32(npdm + 0x78);
    if (aci0 + 0x18 > sizeof(npdm) || acid + 0x220 > sizeof(npdm)) {
        snprintf(s_status, sizeof(s_status), "NPDM embutido invalido");
        return;
    }
    memcpy(npdm + aci0 + 0x10, &program, 8);
    memcpy(npdm + acid + 0x210, &program, 8);
    memcpy(npdm + acid + 0x218, &program, 8);
    char dir[96], path[128];
    snprintf(dir, sizeof(dir), "sdmc:/atmosphere/contents/%016llX/exefs", (unsigned long long)program);
    snprintf(path, sizeof(path), "%s/main.npdm", dir);
    FILE *f = fopen(path, "rb");
    if (f) {
        unsigned char have[sizeof(npdm) + 1];
        const size_t n = fread(have, 1, sizeof(have), f);
        fclose(f);
        if (n == sizeof(npdm) && memcmp(have, npdm, sizeof(npdm)) == 0) {
            snprintf(s_status, sizeof(s_status), "NPDM de 4 nucleos no lugar (%s)", path);
            return;
        }
    }
    char part[96];
    mkdir("sdmc:/atmosphere", 0777);
    mkdir("sdmc:/atmosphere/contents", 0777);
    snprintf(part, sizeof(part), "sdmc:/atmosphere/contents/%016llX", (unsigned long long)program);
    mkdir(part, 0777);
    mkdir(dir, 0777);
    f = fopen(path, "wb");
    const int ok = f && fwrite(npdm, 1, sizeof(npdm), f) == sizeof(npdm);
    if (f) fclose(f);
    snprintf(s_status, sizeof(s_status), ok ? "NPDM de 4 nucleos gravado (%s): abra o forwarder de novo" : "NPDM NAO gravado (%s)", path);
}

void four_core_init(void) {
    u64 mask = 0;
    if (R_SUCCEEDED(svcGetInfo(&mask, InfoType_CoreMask, CUR_PROCESS_HANDLE, 0)) && mask) s_mask = mask;
    FILE *off = fopen("sdmc:/switch/gow3/sem_nucleo3", "r");
    if (off) fclose(off);
    s_use_core3 = (s_mask & 8) && !off;
    u64 program = 0;
    svcGetInfo(&program, InfoType_ProgramId, CUR_PROCESS_HANDLE, 0);
    s_forwarder = sphaira_forwarder_of_this_nro(program);
    if (s_forwarder) ensure_npdm(program);
    else
        snprintf(s_status, sizeof(s_status), "programa %016llX nao e um forwarder desta NRO (takeover ou outro lancador): sem NPDM",
                 (unsigned long long)program);
}

uint64_t four_core_mask(void) { return s_mask; }

int four_core_background(int core) { return s_use_core3 ? 3 : core; }

const char *four_core_status(void) { return s_status; }

int four_core_is_forwarder(void) { return s_forwarder; }
