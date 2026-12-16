/*
 * som_contador.c - the sound contexts' count of live instances, read without the sound job's recount gap.
 *
 * Each sound::Context keeps at +0x11d a byte count of its instances whose sound is alive. The sound job
 * (f_0x1d8230, once per context per pass, on a worker thread under Scream's lock) zeroes it at 0x1d8434 and then
 * counts the instances again one by one (0x1d9451). The game thread reads it with no lock:
 *   - 0xc8cf6, the music controller (f_0xc8ac0), every frame: on 0 it forgets its piece (state 0), and then the
 *     cinematic's stop (f_0xca220) and the next piece's stop (0xc917f) skip it, so the old music keeps playing
 *     under the new one;
 *   - 0xc917f, the next piece: stops the old piece only if the count is above 0;
 *   - 0xde033, a looping emitter: starts its sound on 0, stops it above 0.
 * A read between the zero and the recount sees a 0 that was never true. On the PS4 that gap is a few microseconds;
 * here the recount is slower and the worker can be preempted inside it, so the music controller now and then forgets
 * a piece that is still playing (issue: two music tracks at once, A322).
 *
 * The fix keeps the count as it was before the zero in the context's padding byte +0x11f (no code of the game
 * touches it) until the recount ends, and the readers take the larger of the two: outside a recount both are the
 * same (the game's own value); inside one the readers see the count from before it instead of the false 0.
 */
#include <stdint.h>

/* The context between its zero and the end of its pass (the pass runs on one job thread at a time). */
static volatile uint64_t s_contando;

/* 0x1d8434, just before the zero. */
void gow3_contador_zera(uint64_t ctx) {
    volatile uint8_t *const p = (volatile uint8_t *)ctx;
    p[0x11f] = p[0x11d];
    __atomic_thread_fence(__ATOMIC_RELEASE);
    s_contando = ctx;
}

/* 0x1d94d6, the pass's end (every path after the zero reaches it; rbx is the context again there). */
void gow3_contador_fim(uint64_t ctx) {
    if (!ctx || ctx != s_contando) return;
    s_contando = 0;
    volatile uint8_t *const p = (volatile uint8_t *)ctx;
    __atomic_thread_fence(__ATOMIC_RELEASE);
    p[0x11f] = p[0x11d];
}

/* The readers (0xc8cf6, 0xc917f, 0xde033): they only compare it with 0. */
uint8_t gow3_contador(uint64_t ctx) {
    volatile const uint8_t *const p = (volatile const uint8_t *)ctx;
    const int8_t vivo = (int8_t)p[0x11d];
    __atomic_thread_fence(__ATOMIC_ACQUIRE);
    const int8_t antes = (int8_t)p[0x11f];
    return (uint8_t)(antes > vivo ? antes : vivo);
}
