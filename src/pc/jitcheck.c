/* The recompiler beside the interpreter: two processes play the same game, and at every block
 * the registers and the cycle count must be the same; at every frame, the memory. */
#ifdef JITCHECK
#include <sched.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <unistd.h>
#include <zlib.h>
#include "jit/jit.h"
#include "sh4run.h"

#define RING 4096
struct rec { u32 now, key, r[15]; };	/* key 0: a frame, r holds the sums */
static struct shared {
	struct rec ring[RING];
	volatile u32 put, got;
	u8 flags[RING];		/* N, Z, C, V when copied, for the side that doesn't keep them */
	volatile u32 flags_put, flags_want;
	volatile bool bad;
	u32 bad_key;
	u64 insns, thumb;	/* what the game ran */
	struct gba state;	/* the recompiler's, once a frame has gone wrong */
	volatile bool want_state, have_state;
} *sh;
static bool reference;
static u32 flags_got, last[8], nlast;

/* The reference found a difference: leave the code of the last block it saw for tools/jitcheck.sh */
static void give_up(void)
{
	const char *path = getenv("JITDUMP");
	FILE *f = path ? fopen(path, "wb") : NULL;

	for (u32 i = 0; f && i < ARENA / 4; i++)
		if (jit_keys[i] == sh->bad_key) {
			u32 n = 1;

			while (n < 512 && i + n < ARENA / 4 && !jit_keys[i + n])
				n++;
			fwrite(jit_arena + i * 4, 4, n, f);
			break;
		}
	exit(1);
}

static void push(const struct rec *e)
{
	while (sh->put - sh->got >= RING) {
		if (sh->bad)
			give_up();
		sched_yield();
	}
	if (sh->bad)
		give_up();
	sh->ring[sh->put % RING] = *e;
	__sync_synchronize();
	sh->put++;
	while (getenv("JITDUMP") && sh->put != sh->got)		/* in step, so the block is still there */
		if (sh->bad)
			give_up();
		else
			sched_yield();
}

void sh4_block(u32 key, const u32 *r)
{
	struct rec e = { g.deadline - r[13] - (g.check ? 0x40000000 : 0), key, { 0 } };

	for (int i = 0; i < 8; i++)
		e.r[i] = r[4 + i];
	memcpy(e.r + 8, g.r + 8, 5 * 4);
	e.r[13] = r[12];
	e.r[14] = g.r[14];
	push(&e);
}

static void report(const struct rec *e, const char *why)
{
	printf("%s: frame %u\n  game code %08x at %u, reference %08x at %u, flags %d%d%d%d\n", why, (unsigned)g.frames,
	       (unsigned)e->key, (unsigned)e->now, (unsigned)(g.pc | g.thumb), (unsigned)now(), g.n, g.z, g.c, g.v);
	for (int i = 0; i < 15; i++)
		if (e->r[i] != g.r[i])
			printf("  r%d is %08x, should be %08x\n", i, (unsigned)e->r[i], (unsigned)g.r[i]);
	printf("  blocks before:");
	for (u32 i = nlast > 8 ? nlast - 8 : 0; i < nlast; i++)
		printf(" %08x", (unsigned)last[i % 8]);
	printf("\n  the last one:");
	for (u32 i = 0, a = last[(nlast - 1) % 8] & ~1u; i < 24; i++)
		printf(" %04x", (unsigned)fetch16(a + i * 2));
	puts("");
	fflush(stdout);
	sh->bad_key = last[(nlast - 1) % 8];
	__sync_synchronize();
	sh->bad = true;
	exit(1);
}

static pid_t parent;

static const struct rec *next(bool may_go_on)
{
	while (sh->put == sh->got) {
		if (may_go_on && sh->flags_want > sh->flags_put) {
			__sync_synchronize();
			if (sh->put == sh->got)		/* still: it may have sent one before asking */
				return NULL;
			break;
		}
		if (getppid() != parent)
			exit(1);
		sched_yield();
	}
	__sync_synchronize();
	return &sh->ring[sh->got % RING];
}

void step_hook(void)
{
	const struct rec *e;
	s32 d;

	if (!reference)
		return;
	sh->insns++;
	sh->thumb += g.thumb;
	e = next(true);
	if (!e || !e->key)
		return;
	d = now() - e->now;
	if (d < 0)
		return;
	if (d || e->key != (g.pc | g.thumb))
		report(e, "went another way");
	if (memcmp(e->r, g.r, sizeof(e->r)))
		report(e, "registers differ");
	last[nlast++ % 8] = e->key;
	sh->got++;
}

/* Compiled code doesn't keep flags nobody reads, but an interrupt or MRS
 * copies them all to where they can be seen */
void flags_hook(void)
{
	if (reference) {
		sh->flags[sh->flags_put % RING] = g.n << 3 | g.z << 2 | g.c << 1 | g.v;
		__sync_synchronize();
		sh->flags_put++;
		return;
	}
	sh->flags_want = flags_got + 1;
	while (sh->flags_put <= flags_got) {
		if (sh->bad)
			give_up();
		sched_yield();
	}
	u8 f = sh->flags[flags_got++ % RING];

	g.n = f >> 3;
	g.z = f >> 2 & 1;
	g.c = f >> 1 & 1;
	g.v = f & 1;
}

static const struct { const char *name; u32 at, size, base; } areas[] = {
#define AREA(name, f, base) { name, offsetof(struct gba, f), sizeof(g.f), base }
	AREA("IWRAM", iwram, 0x3000000), AREA("EWRAM", ewram, 0x2000000), AREA("VRAM", vram, 0x6000000),
	AREA("I/O", io, 0x4000000), AREA("palette", pal, 0x5000000), AREA("OAM", oam, 0x7000000), AREA("save", save, 0xe000000),
	AREA("VRAM stamps", vram_stamp, 0), AREA("VRAM block stamps", vram_block, 0),
};

static void show_area(int i)
{
	int left = 12;

	printf("%s differs after frame %u\n", areas[i].name, (unsigned)g.frames);
	sh->want_state = true;
	while (!sh->have_state)
		sched_yield();
	for (u32 k = 0; k < areas[i].size && left; k += 2) {
		u16 a = *(u16 *)((u8 *)&sh->state + areas[i].at + k), b = *(u16 *)((u8 *)&g + areas[i].at + k);

		if (a != b && left--)
			printf("  %08x is %04x, should be %04x\n", (unsigned)(areas[i].base + k), a, b);
	}
	printf("  recent blocks:");
	for (u32 k = nlast > 8 ? nlast - 8 : 0; k < nlast; k++)
		printf(" %08x", (unsigned)last[k % 8]);
	puts("");
	fflush(stdout);
	sh->bad = true;
	exit(1);
}

static void sums(u32 *s)
{
	s[0] = crc32(0, g.iwram, sizeof(g.iwram));
	s[1] = crc32(0, g.ewram, sizeof(g.ewram));
	s[2] = crc32(0, g.vram, sizeof(g.vram));
	s[3] = crc32(0, (u8 *)g.io, sizeof(g.io));
	s[4] = crc32(0, (u8 *)g.pal, sizeof(g.pal));
	s[5] = crc32(0, (u8 *)g.oam, sizeof(g.oam));
	s[6] = crc32(0, g.save, sizeof(g.save));
	s[7] = crc32(0, (u8 *)g.vram_stamp, sizeof(g.vram_stamp));
	s[8] = crc32(0, (u8 *)g.vram_block, sizeof(g.vram_block));
	video_time++;		/* as a renderer would */
}

void jitcheck_frame(void)
{
	struct rec mine = { now(), 0, { 0 } };
	const struct rec *e;

	sums(mine.r);
	if (!reference) {
		push(&mine);
		while (sh->put != sh->got)	/* frames end together */
			if (sh->bad) {
				give_up();
			} else if (sh->want_state && !sh->have_state) {
				sh->state = g;
				__sync_synchronize();
				sh->have_state = true;
			} else {
				sched_yield();
			}
		return;
	}
	e = next(false);
	if (e->key)
		report(e, "a block too many");
	for (int i = 0; i < 9; i++)
		if (e->r[i] != mine.r[i])
			show_area(i);
	if (e->now != mine.now)
		report(e, "time differs");
	sh->got++;
}

/* Call after gba_reset */
void jitcheck_start(void)
{
	if (sh) {	/* another game: both sides carry on */
		if (!reference)
			jit_start();
		return;
	}
	sh = mmap(NULL, sizeof(*sh), PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
	fflush(stdout);
	parent = getpid();
	if (!fork()) {
		reference = true;
		return;
	}
	jit_start();
	sh4_counts.runtime_end = (uintptr_t)jit_arena + jit_counts.bytes;
}

int jitcheck_end(u32 frames)
{
	int st = 1;

	if (reference)
		exit(0);
	wait(&st);
	if (sh->bad)
		give_up();
	if (st)
		return 1;
	printf("%u frames the same. A frame: %.0f GBA instructions (%.0f Thumb), %.0f SH-4 (%.0f in the runtime), "
	       "%.0f I-cache misses\n", (unsigned)frames, (double)sh->insns / frames, (double)sh->thumb / frames,
	       (double)sh4_counts.insns / frames, (double)sh4_counts.runtime / frames, (double)sh4_counts.misses / frames);
	printf("SH-4 per compiled instruction: %.2f, %.2f without the runtime; %u a frame interpreted. %u blocks now, %u instructions in %u bytes "
	       "compiled, %u links, %u resets, %u purges, %u woken\n", (double)sh4_counts.insns / (sh->insns - jit_counts.stepped),
	       (double)(sh4_counts.insns - sh4_counts.runtime) / (sh->insns - jit_counts.stepped), (unsigned)jit_counts.stepped / frames, (unsigned)jit_counts.blocks, (unsigned)jit_counts.insns,
	       (unsigned)jit_counts.bytes, (unsigned)jit_counts.links, (unsigned)jit_counts.resets, (unsigned)jit_counts.purges, (unsigned)jit_counts.wakes);
	return 0;
}
#endif
