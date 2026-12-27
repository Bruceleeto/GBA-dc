#pragma once
#include <dc/perfctr.h>
#include <stdint.h>

/* PRFC0 is KOS's clock and always counts CPU cycles; PRFC1 is ours.
 * Neither means anything in Flycast. */
static inline uint64_t cycles(void) { return perf_cntr_count(PRFC0); }

struct sample {
	uint32_t cycles, events;
};

/* Best of a few runs of fn(arg), interrupts off, counting event as well. */
struct sample prof_measure(void (*fn)(void *), void *arg, perf_cntr_event_t event);

/* Where time goes: the PC, 2000 times a second, and what the CPU was held up by. Costs nothing until started.
 * Call prof_frame every frame; it runs for PROF_FRAMES from prof_start, then prints. tools/prof.py puts names to it. */
enum { PROF_FRAMES = 600 };
void prof_start(void);
void prof_frame(void);
