#include <arch/timer.h>
#include <kos/irq.h>
#include <stdio.h>
#include <string.h>
#include "prof.h"
#include "sound.h"
#include "jit/jit.h"

#define SAMPLE_HZ 2000
#define SLOTS     4096	/* power of 2 */
#define RUNS      5

static struct { uint32_t line, n; } slots[SLOTS];
static uint32_t total, lost, blocks, blocks_end;

struct sample prof_measure(void (*fn)(void *), void *arg, perf_cntr_event_t event)
{
	struct sample best = { UINT32_MAX, 0 };

	for (int i = 0; i < RUNS; i++) {
		irq_mask_t irq = irq_disable();
		uint64_t c, e;

		perf_cntr_stop(PRFC1);
		perf_cntr_clear(PRFC1);
		perf_cntr_start(PRFC1, event, PMCR_COUNT_CPU_CYCLES);
		c = cycles();
		fn(arg);
		c = cycles() - c;
		perf_cntr_stop(PRFC1);
		e = perf_cntr_count(PRFC1);
		irq_restore(irq);
		if (c < best.cycles)
			best = (struct sample){ c, e };
	}
	return best;
}

static void tick(irq_t code, irq_context_t *ctx, void *data)
{
	uint32_t line = (uint32_t)CONTEXT_PC(*ctx) >> 5, i = line, tries;

	if (line >= blocks && line < blocks_end)	/* compiled game code is one thing */
		line = i = blocks;
	(void)code;
	(void)data;
	timer_clear(TMU1);
	total++;
	for (tries = 0; tries < 8; tries++, i++) {
		i &= SLOTS - 1;
		if (!slots[i].n || slots[i].line == line) {
			slots[i].line = line;
			slots[i].n++;
			return;
		}
	}
	lost++;
}

/* One counter to go round: each gets an equal share of the frames */
static const struct { const char *name; perf_cntr_event_t event; } held[] = {
	{ "instructions", PMCR_INSTRUCTION_ISSUED_MODE },
	{ "stalled on code", PMCR_PIPELINE_FREEZE_BY_ICACHE_MISS_MODE },
	{ "stalled on data", PMCR_PIPELINE_FREEZE_BY_DCACHE_MISS_MODE },
	{ "stalled on branches", PMCR_PIPELINE_FREEZE_BY_BRANCH_MODE },
	{ "stalled on registers", PMCR_PIPELINE_FREEZE_BY_CPU_REGISTER_MODE },
};
enum { HELD = sizeof(held) / sizeof(*held), SHARE = PROF_FRAMES / HELD };
static struct { uint64_t events, cycles; } got[HELD];
static unsigned frame;		/* 1 up while running */
static uint64_t from;

static void next_event(unsigned i)
{
	perf_cntr_stop(PRFC1);
	perf_cntr_clear(PRFC1);
	perf_cntr_start(PRFC1, held[i].event, PMCR_COUNT_CPU_CYCLES);
	from = cycles();
}

static void print(void)
{
	unsigned n = 0, rare = 0;

	sound_settle();
	printf("prof: total %lu lost %lu\n", (unsigned long)total, (unsigned long)lost);
	for (unsigned i = 0; i < HELD; i++)
		printf("prof: %s: %lu a frame, of %lu cycles\n", held[i].name, (unsigned long)(got[i].events / SHARE),
		       (unsigned long)(got[i].cycles / SHARE));
	for (unsigned i = 0; jit_entry_names[i]; i++)
		if (*jit_entry_names[i])
			printf("prof: entry %s %08lx\n", jit_entry_names[i], (unsigned long)jit_entry(i));
	printf("prof: entry compiled_game_code %08lx\n", (unsigned long)blocks << 5);
	for (int i = 0; i < SLOTS; i++) {
		if (!slots[i].n)
			continue;
		if (slots[i].n < 3) {
			rare += slots[i].n;
			continue;
		}
		printf("%s%lx %lu", n % 8 ? " " : "prof: ", (unsigned long)slots[i].line << 5, (unsigned long)slots[i].n);
		if (++n % 8 == 0)
			printf("\n");
	}
	printf("%sprof: rare %u\nprof: end\n", n % 8 ? "\n" : "", rare);
}

void prof_start(void)
{
	if (frame)
		return;
	memset(slots, 0, sizeof(slots));
	total = lost = 0;
	blocks = jit_blocks() >> 5;
	blocks_end = (uint32_t)(jit_arena + ARENA) >> 5;
	printf("prof: started\n");
	irq_set_handler(EXC_TMU1_TUNI1, tick, NULL);
	timer_prime(TMU1, SAMPLE_HZ, 1);
	timer_start(TMU1);
	next_event(0);
	frame = 1;
}

void prof_frame(void)
{
	unsigned i = (frame - 1) / SHARE;

	if (!frame || frame++ % SHARE)
		return;
	perf_cntr_stop(PRFC1);
	got[i].events = perf_cntr_count(PRFC1);
	got[i].cycles = cycles() - from;
	if (i + 1 < HELD) {
		next_event(i + 1);
		return;
	}
	timer_stop(TMU1);
	timer_disable_ints(TMU1);
	print();
	frame = 0;
}
