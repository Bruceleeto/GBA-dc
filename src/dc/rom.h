#pragma once
#include "core/gba.h"

/* Loads the first .gba in dir, using at most that many 32 KB pages of RAM (0: what there is).
 * 0, or -1 with the reason printed. */
int rom_load(const char *dir, u32 most);

struct rom_times { u32 reads, longest; u64 all; };	/* microseconds */
extern struct rom_times rom_times;
