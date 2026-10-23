/* PC runtime libSceAjm (ATRAC9 through LibAtrac9) built unchanged, but for where a batch is decoded (A194): the
 * audio decoder's thread on core 3 (hle_thread.c), the game's audio thread waiting switched out meanwhile */
#include "pcrt_compat.h"
void pcrt_ajm_offload(void (*fn)(void *), void *arg, unsigned jobs);
#define AJM_RUN_BATCH(fn, arg, jobs) pcrt_ajm_offload(fn, arg, jobs)
#include "../../../src/runtime_ajm.c"
/* ATRAC9 frames and frames x channels decoded since the start (the [AUDIO] ajm line, A288) */
void pcrt_ajm_frames(uint64_t *frames, uint64_t *channel) { *frames = frames_decoded; *channel = channel_frames; }
