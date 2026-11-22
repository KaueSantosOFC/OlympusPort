#ifndef HLE_AUDIO_H
#define HLE_AUDIO_H

#include <stdint.h>

/* underruns: the audout queue found empty (a gap, heard as a pop); drops: a period thrown away
 * with every buffer queued; resyncs: the pace restarted after falling 8 periods behind;
 * late_max_ns: the audio thread's worst lateness against its period since the watchdog last read
 * it (log 214: pops in fights) */
typedef struct { uint64_t ports_opened, buffers_out, underruns, drops, resyncs; volatile uint64_t late_max_ns;
                 /* since the watchdog last read them: the longest time between two periods handed to audout,
                  * the fewest buffers queued at a hand-over (before it), and how many found 1 or none */
                 volatile uint64_t gap_max_ns; volatile int queued_min; volatile uint64_t low_queue;
                 /* the longest gap of the window taken apart: the audio thread's waits (and its longest one
                  * with the HLE call it was in), Ajm decoding, standing on the HLE lock */
                 volatile uint64_t gap_wait_ns, gap_wait_long_ns, gap_ajm_ns, gap_lock_ns; volatile uint32_t gap_wait_site; } AudioStats;

const AudioStats *audio_stats(void);
void audio_reset_late_max(void);
uint64_t audio_late_max_ns(void); /* the output pace's and the sleeps' worst lateness */
/* live_cmd "apace 0|1": 1 paces the main port by the audout queue (it returns while fewer than
 * `target` periods are queued, as the hardware does); 0 by the system clock as before */
void audio_set_sink_pace(int on, int target);
void audio_set_fade(int on); /* live_cmd "afade 0|1" */
int32_t audio_out_init(void);
int32_t audio_out_open(int32_t user, int32_t type, int32_t index, uint32_t length, uint32_t freq, uint32_t param);
int32_t audio_out_close(int32_t handle);
int32_t audio_out_output(int32_t handle, const void *data);
int32_t audio_out_outputs(const void *params, uint32_t count);
int32_t audio_out_set_volume(int32_t handle, int32_t flags, const int32_t *volume);
int32_t audio_out_get_port_state(int32_t handle, void *state);

#endif
