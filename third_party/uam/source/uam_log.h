#pragma once

#include <stdio.h>

#ifdef __cplusplus
extern "C" {
#endif

/* gow3 (A352): where the compiler reports: the calling thread's file if one was set (gow3_uam_compile, in memory),
 * else stderr. gow3_uam_compile used to point the global stderr at its buffer, which only works with one compile at
 * a time. */
FILE *uam_log_file(void);
void uam_set_log_file(FILE *file);

#ifdef __cplusplus
}
#endif
