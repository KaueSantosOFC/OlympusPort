/* A323 (2026-12-17, issue #4): the crash at Pandora in Kratos' psyche (and the allocator crashes with a float in a
 * heap pointer around it).
 *
 * The game's cloth (component SCR_cloth) runs its simulation as a job of the "Anim" group: every frame its update
 * (f_0x148840) kicks f_0x2c46b0 on a worker thread, fire-and-forget, with the cloth in a slot of a 64-entry ring; the
 * job writes the cloth's joints into its model's matrices (model +0x20 + joint * 64). The main thread waits for the
 * group (its counter at 0x4661fc) only at 0x1ea80b, later in the frame. Destroying an object (f_0x17fb60), its cloth
 * (f_0x148ca0: frees the cloth and its simulation) or resetting a cloth (f_0x148c90) does not wait.
 *
 * On the PS4 a job starts microseconds after it is kicked, on one of six free cores, and is done long before the
 * game logic destroys anything. Here the workers share three cores and a job waits 100-430 us on average, up to
 * 1.5 ms, before it starts: logged on the console, a cloth destroyed 160 us after its job was kicked, with the job
 * still queued, and at Pandora an object destroyed with 3 cloth jobs still pending. The job then reads the freed
 * cloth and writes its matrices wherever that memory now points: the Pandora crash (a write at 0x114, always the
 * same) or, when the pointer is still mapped, floats over the heap's own pointers and a crash later in the allocator
 * (0x7fc000007fc00000, two NaN, as a pointer).
 *
 * Fix: those three wait for the group first, as the frame does at 0x1ea80b (the game's own wait, f_0x1a5e30: spin
 * until the counter is 0, yielding like it). With no job pending it is one read. Only the cloth uses the group
 * (its counter is read only at 0x148810, 0x148c07 and 0x148e88). */
#include <stdio.h>
#include <switch.h>
#include "../include/x64ctx.h"

#define GRUPO_ANIM 0x4661fcULL

static volatile uint32_t s_avisos;

void gow3_anim_espera(X64Ctx *ctx, int onde) {
    volatile const uint32_t *const grupo = (volatile const uint32_t *)(ctx->image_base + GRUPO_ANIM);
    if (!*grupo) return;
    const uint64_t t0 = armGetSystemTick();
    const uint32_t havia = *grupo;
    uint32_t n = 0x1000;
    while (*grupo) {
        if (--n == 0) {
            n = 0x1000;
            x64_spin_yield(ctx);
        }
    }
    __atomic_thread_fence(__ATOMIC_ACQUIRE);
    if (g_gow3_log_file && s_avisos < 20) {
        s_avisos++;
        static const char *const nome[] = {"?", "destruir um objeto", "destruir um tecido", "reiniciar um tecido"};
        fprintf(g_gow3_log_file, "[ANIM] %u job(s) de tecido pendente(s) ao %s: esperou %llu us%s\n", havia,
                nome[onde >= 1 && onde <= 3 ? onde : 0], (unsigned long long)(armTicksToNs(armGetSystemTick() - t0) / 1000),
                s_avisos == 20 ? " (ultimo aviso)" : "");
        gow3_log_flush();
    }
}
