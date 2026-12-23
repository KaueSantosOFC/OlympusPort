/*
 * som_emissor.c - music voices a sound emitter leaves playing (A359, after GOW3rehooked 0f352fd, its issues #154 and
 * #161: two music tracks at once, the old one under the new one, in the Tomb of Ares and elsewhere).
 *
 * A sound emitter keeps its entries in a circular list at +0x98 (the list head is the sentinel): an entry has the
 * Scream handle of its voice at +0x10 (0: none) and its sound definition at +0x18; a cleared definition asks for the
 * voice to be stopped, and bit 0 of the definition's byte +0x3d marks a repeating sound (music, loops).
 *   - A script's music change (f_0x1028a0) clears the old repeating entry; the emitter's next update (f_0x1d8230, the
 *     sound job) stops its voice. But that update returns at once while the emitter's owner part is inactive
 *     (f_0x17a4e0), so a change made in that window leaves the old track playing with the new one. At the update's
 *     entry, with the part inactive, the voices whose stop was already asked for are stopped here (mode 0, as the
 *     update itself would).
 *   - Destroying an emitter (f_0x1dbff0 through f_0x1d7620) frees its entries without stopping them: a repeating
 *     voice left there has no owner left to stop it. Before it, the voices asked to stop and the repeating ones are
 *     stopped (mode 1); one-shot sounds keep playing to their end, as before.
 * The stop is the game's own (f_0x245dc0, handle and mode), called on the thread and at the point the game would.
 * This is the other path to the same symptom as A322 (som_contador.c), which fixed a read of the count of live
 * instances. live_cmd "emissor 0|1" turns it off and on; the first stops of each kind go to the log.
 */
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "x64ctx.h"

extern FILE *g_gow3_log_file;
void f_0x17a4e0(X64Ctx *ctx);
void f_0x245dc0(X64Ctx *ctx);

volatile int g_gow3_emissor = 1;
volatile uint32_t g_gow3_emissor_parados[2];

/* The guest registers a hook may not change: the function it sits in goes on with them */
typedef struct {
    uint64_t gpr[16];
    X64Vec vec[16];
    uint8_t cf, pf, af, zf, sf, of, df;
} Saved;

static void save(const X64Ctx *ctx, Saved *s) {
    memcpy(s->gpr, ctx->gpr, sizeof(s->gpr));
    memcpy(s->vec, ctx->vec, sizeof(s->vec));
    s->cf = ctx->cf, s->pf = ctx->pf, s->af = ctx->af, s->zf = ctx->zf, s->sf = ctx->sf, s->of = ctx->of, s->df = ctx->df;
}

static void restore(X64Ctx *ctx, const Saved *s) {
    memcpy(ctx->gpr, s->gpr, sizeof(s->gpr));
    memcpy(ctx->vec, s->vec, sizeof(s->vec));
    ctx->cf = s->cf, ctx->pf = s->pf, ctx->af = s->af, ctx->zf = s->zf, ctx->sf = s->sf, ctx->of = s->of, ctx->df = s->df;
}

/* A call to the guest function `fn` (at `rva`) with two arguments, on the stack below `rsp` (past its red zone,
 * aligned as at a call): rax holds its result */
static void call2(X64Ctx *ctx, uint64_t rsp, uint64_t rva, void (*fn)(X64Ctx *), uint64_t a0, uint64_t a1) {
    ctx->rdi = a0;
    ctx->rsi = a1;
    ctx->rsp = ((rsp - 128) & ~15ULL) - 8;
    *(uint64_t *)(uintptr_t)ctx->rsp = ctx->image_base + rva; /* a return address: the translated ret only pops it */
    X64_CALL_DIRECT(ctx, rva, fn);
}

/* Stops the voices of the emitter's entries whose stop was asked for (cleared definition) or, with `repeating`, that
 * repeat; returns how many */
static uint32_t stop_voices(X64Ctx *ctx, uint64_t rsp, uint64_t emitter, uint32_t mode, int repeating) {
    uint32_t stopped = 0;
    const uint64_t head = emitter + 0x98;
    uint64_t node = *(const uint64_t *)(uintptr_t)head;
    for (int guard = 0; node && node != head && guard < 4096; guard++) {
        uint32_t *const handle = (uint32_t *)(uintptr_t)(node + 0x10);
        const uint8_t *const sound = *(const uint8_t *const *)(uintptr_t)(node + 0x18);
        if (*handle && (!sound || (repeating && (sound[0x3d] & 1)))) {
            const uint32_t h = *handle;
            *handle = 0;
            call2(ctx, rsp, 0x245dc0ULL, f_0x245dc0, h, mode);
            stopped++;
            const uint32_t n = __atomic_fetch_add(&g_gow3_emissor_parados[repeating], 1, __ATOMIC_RELAXED);
            if (n < 8 && g_gow3_log_file)
                fprintf(g_gow3_log_file, "[SOM] A359: voz %08x parada (emissor 0x%llx, %s)\n", h, (unsigned long long)emitter,
                        repeating ? "emissor destruido" : "parte do dono inativa");
        }
        node = *(const uint64_t *)(uintptr_t)node;
    }
    return stopped;
}

/* f_0x1d8230's entry (the emitter's update, rdi): with the owner part inactive the update returns before it stops the
 * voices of cleared entries; they are stopped here */
void gow3_emissor_atualiza(X64Ctx *ctx, uint64_t emitter, uint64_t rsp) {
    if (!g_gow3_emissor || !emitter) return;
    Saved s;
    save(ctx, &s);
    call2(ctx, rsp, 0x17a4e0ULL, f_0x17a4e0, emitter, 0);
    if (!(uint8_t)ctx->rax) stop_voices(ctx, rsp, emitter, 0, 0);
    restore(ctx, &s);
}

/* f_0x1dbff0's entry (manager rdi, emitter rsi): the entries are freed without stopping their voices; the ones asked
 * to stop and the repeating ones are stopped first */
void gow3_emissor_destroi(X64Ctx *ctx, uint64_t emitter, uint64_t rsp) {
    if (!g_gow3_emissor || !emitter) return;
    Saved s;
    save(ctx, &s);
    stop_voices(ctx, rsp, emitter, 1, 1);
    restore(ctx, &s);
}
