#pragma once
#include "core/gba.h"

struct sh4_counts { u64 insns, runtime, misses; u32 runtime_end; };
extern struct sh4_counts sh4_counts;
void sh4_dump(u32 pc);
void sh4_block(u32 key, const u32 *r);	/* jitcheck.c: a block is about to run */
