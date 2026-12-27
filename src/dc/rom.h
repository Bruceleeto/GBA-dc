#pragma once
#include "core/gba.h"

int rom_memory(u32 most);	/* takes the RAM for games, once: at most that many 32 KB pages, 0 for all there is */
u32 rom_room(void);		/* how much that is, in bytes */
/* Loads a game in place of the last. progress is called now and then, 0 to 1. 0, or -1 with the reason printed */
int rom_load(const char *path, void (*progress)(float done));

struct rom_times { u32 reads, longest; u64 all; };	/* microseconds */
extern struct rom_times rom_times;
