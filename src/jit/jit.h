#pragma once
/* Compiles the game's code to SH-4. Thumb and ARM; the BIOS stubs go to the interpreter. */
#include "core/gba.h"

void jit_start(void);		/* after gba_reset; takes over cpu_exec */

/* What the PC's SH-4 needs to know */
enum { ARENA = 2 * 1024 * 1024 };
extern u8 jit_arena[ARENA];
extern u32 jit_keys[ARENA / 4];	/* PC only: which block starts here */
u32 sh4_call(const void *entry, u32 arg);

struct jit_counts { u32 blocks, insns, bytes, resets, purges, links, stepped, wakes; };	/* stepped: by the interpreter */
extern struct jit_counts jit_counts;

/* For the profiler: the runtime's entry points ("" is none, NULL ends it), and where blocks start */
extern const char *const jit_entry_names[];
u32 jit_entry(int i);
u32 jit_blocks(void);
