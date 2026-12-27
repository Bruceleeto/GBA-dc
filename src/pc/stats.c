/* What a game executes in a frame: how much, from where, and how concentrated. */
#ifdef STATS
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "core/gba.h"

#define EVERY 60	/* frames to a line: every one is counted */

/* by halfword: ROM (32 MB), then EWRAM, IWRAM and the BIOS stubs */
#define N (0x1000000 + 0x20000 + 0x4000 + 0x2000)
static u32 hits[N];
static u32 used[N], nused, last = ~0u;
static u64 total, thumb, ram, jumps, polled;
static u32 ring[8], ringn;

static u32 slot(u32 pc)
{
	switch (pc >> 24) {
	case 0: return N - 0x2000 + (pc & 0x3fff) / 2;
	case 2: return 0x1000000 + (pc & 0x3ffff) / 2;
	case 3: return 0x1020000 + (pc & 0x7fff) / 2;
	}
	return (pc & 0x1ffffff) / 2;
}

void flags_hook(void) {}
void step_hook(void)
{
	u32 s = slot(g.pc);

	if (!hits[s]++)
		used[nused++] = s;
	total++;
	thumb += g.thumb;
	ram += g.pc >> 24 == 3 || g.pc >> 24 == 2;
	if (g.pc != last + (g.thumb ? 2 : 4)) {
		jumps++;
		/* the same short loop as last time round? */
		ring[ringn++ & 7] = g.pc;
		if (ring[(ringn - 1) & 7] == ring[(ringn - 2) & 7] && last - g.pc < 24)
			polled += (last - g.pc) / 2 + 1;
	}
	last = g.pc;
}

static int by_hits(const void *a, const void *b)
{
	u32 x = hits[*(const u32 *)a], y = hits[*(const u32 *)b];

	return x < y ? 1 : x > y ? -1 : 0;
}

/* Per frame: how many instructions, and how many different ones made up 80% of them */
void stats_frame(u32 frame)
{
	static u64 sum, most, least = ~0ull, sthumb, sram, sjumps, spolled;
	static u32 distinct, hot;
	u64 part = 0;
	u32 i;

	qsort(used, nused, sizeof(*used), by_hits);
	for (i = 0; i < nused && part * 100 < total * 80; i++)
		part += hits[used[i]];
	hot += i;
	distinct += nused;
	sum += total;
	most = total > most ? total : most;
	least = total < least ? total : least;
	sthumb += thumb;
	sram += ram;
	sjumps += jumps;
	spolled += polled;
	for (i = 0; i < nused; i++)
		hits[used[i]] = 0;
	nused = 0;
	total = thumb = ram = jumps = polled = 0;

	if (frame % EVERY == 0 && sum) {
		printf("frame %5u: mean %6u insns, least %6u, most %6u; %2u%% Thumb, %2u%% from RAM, %4.1f per jump, "
		       "%2u%% in 1-block loops; distinct %5u, 80%% in %4u\n", frame, (u32)(sum / EVERY), (u32)least,
		       (u32)most, (u32)(sthumb * 100 / sum), (u32)(sram * 100 / sum), (double)sum / sjumps,
		       (u32)(spolled * 100 / sum), distinct / EVERY, hot / EVERY);
		sum = most = sthumb = sram = sjumps = spolled = 0;
		least = ~0ull;
		distinct = hot = 0;
	}
}
#endif
