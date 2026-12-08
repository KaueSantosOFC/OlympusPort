/* Four-core mode (A181): core 3 for the runtime's background threads when the process has it (four_core.c) */
#pragma once
#include <stdint.h>
#ifdef __cplusplus
extern "C" {
#endif
void four_core_init(void);          /* main, before any thread: the core mask, the forwarder's NPDM */
uint64_t four_core_mask(void);      /* the process's core mask (0x7, or 0xF with the forwarder's NPDM) */
int four_core_background(int core); /* core 3 when the process has it (and sem_nucleo3 is absent), else `core` */
const char *four_core_status(void); /* one line for the log */
int four_core_is_forwarder(void);   /* A302: started by Sphaira's forwarder of this NRO (not a title takeover) */
#ifdef __cplusplus
}
#endif
