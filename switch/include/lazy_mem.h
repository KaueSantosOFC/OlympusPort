/* Direct memory on demand (source/lazy_mem.c) */
#ifndef LAZY_MEM_H
#define LAZY_MEM_H

#include <stddef.h>
#include <stdbool.h>
#include <stdint.h>

/* Size of the game's GPU pool, before lazy_mem_init */
void lazy_mem_set_pool_size(size_t size);
/* Large reservations always in the ASLR region (true, the default) or wherever they fit first */
void lazy_mem_set_force_code(bool on);
/* The near region next to the engine's arena (lazy_mem.c); off: everything as before */
void lazy_mem_set_near(bool on);
bool lazy_mem_near_region(uintptr_t *base, size_t *size);
/* Takes `size` bytes of the stack region at start-up, before threads exist */
void lazy_mem_init(size_t size);
/* A367: a 2 MB chunk of free heap that malloc does not own (codigo_2m.c), for when the heap runs out */
void lazy_mem_donate(void *chunk);
void lazy_mem_report_init(void);
/* Whether the layout can start the game: a slice holds the GPU pool or the engine arena (false:
 * the main stack split the region badly) */
bool lazy_mem_pool_fits(void);
/* Address space for `size` bytes, backed 2 MB at a time when first touched; NULL if unavailable */
void *lazy_mem_reserve(size_t size);
/* Backs a range before the kernel accesses it (IPC buffers do not fault into user code) */
void lazy_mem_commit_range(const void *ptr, size_t size);
/* Whether ptr lies in a reservation made on demand */
bool lazy_mem_contains(const void *ptr);
/* 1: committed on-demand memory, 2: heap memory, 0: neither (no data the game wrote) */
int gow3_guest_data_at(uint64_t addr, uint64_t size);
uint64_t lazy_mem_committed_mb(void);
uint64_t lazy_mem_reserved_mb(void);
uint64_t lazy_mem_faults(void);
/* Per reservation: MB mapped, growth since the last call and MB that read all zero (A275; the watchdog, every 30 s) */
#include <stdio.h>
void lazy_mem_report_regions(FILE *out);
/* A276: unmaps the mapped chunks wholly inside [start, end) (memory the game no longer uses), at most max; returns how many */
int lazy_mem_give_back(uint64_t start, uint64_t end, int max);
uint32_t lazy_mem_mapped_in(uint64_t start, uint64_t end); /* mapped chunks wholly inside [start, end) */
/* called when a chunk given back maps again (from the fault handler: no locks, no I/O) */
void lazy_mem_on_came_back(void (*cb)(uint64_t addr, uint64_t pc));
int lazy_mem_crash_note(char *buf, size_t size); /* the last chunk that failed to map, for the crash report */
/* Finds a pattern in the mapped chunks (captured frames only: slow) */
int lazy_mem_search(const void *pattern, size_t len, uint64_t *hits, int max);
/* Writes to a chunk reserved on demand, logging whether the fault was handled */
void lazy_mem_selftest(void);

#endif
