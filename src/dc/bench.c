/* Machine costs the recompiler's design rests on. The code under test is
 * generated at run time, so linking can't move it. */
#include <arch/cache.h>
#include <malloc.h>
#include <stdio.h>
#include "bench.h"
#include "prof.h"

#define KB    1024u
#define BUF   (64 * KB)
#define REPS  64

typedef void (*code_t)(void);

static uint16_t *buf;	/* 16 KB aligned: offset = cache index */

/* size bytes of "add #1,r1" ending in rts; nop. 16 instructions a line. */
static code_t straight(uint32_t offset, uint32_t size)
{
	uint16_t *p = buf + offset / 2;
	uint32_t n = size / 2;

	for (uint32_t i = 0; i < n - 2; i++)
		p[i] = 0x7101;
	p[n - 2] = 0x000b;
	p[n - 1] = 0x0009;
	icache_sync_range((uintptr_t)p, size);
	return (code_t)p;
}

static void call(void *arg)
{
	for (int i = 0; i < REPS; i++)
		((code_t)arg)();
}

static void call_two(void *arg)
{
	code_t *f = arg;

	for (int i = 0; i < REPS; i++) {
		f[0]();
		f[1]();
	}
}

static void walk(void *arg)
{
	uint32_t size = (uint32_t)arg;

	for (int r = 0; r < REPS; r++)
		for (uint32_t i = 0; i < size; i += 32)
			(void)*(volatile uint32_t *)((uint8_t *)buf + i);
}

static void spin(void *arg)
{
	uint32_t n = (uint32_t)arg;

	__asm__ volatile("1: dt %0\n\tbf 1b" : "+r"(n) : : "t");
}

static void report(const char *name, void (*fn)(void *), void *arg,
		   uint32_t lines, perf_cntr_event_t miss, perf_cntr_event_t stall)
{
	struct sample m = prof_measure(fn, arg, miss);
	struct sample s = prof_measure(fn, arg, stall);
	float n = lines * REPS;

	printf("bench: %-22s %7.2f cycles/line %6.3f misses/line %7.2f stall/line\n",
	       name, (double)(m.cycles / n), (double)(m.events / n), (double)(s.events / n));
}

void bench_run(void)
{
	static const uint32_t code_kb[] = { 1, 4, 8, 10, 12, 16, 32 };
	static const uint32_t data_kb[] = { 4, 8, 16, 20, 24, 32, 64 };
	char name[32];
	code_t two[2];
	uint64_t t;
	uint32_t off, on;

	buf = memalign(16 * KB, BUF);
	if (!buf) {
		printf("bench: out of memory\n");
		return;
	}

	for (unsigned i = 0; i < sizeof(code_kb) / sizeof(*code_kb); i++) {
		snprintf(name, sizeof(name), "code %lu KB", (unsigned long)code_kb[i]);
		report(name, call, (void *)straight(0, code_kb[i] * KB),
		       code_kb[i] * KB / 32, PMCR_INSTRUCTION_CACHE_MISS_MODE,
		       PMCR_PIPELINE_FREEZE_BY_ICACHE_MISS_MODE);
	}

	/* Two 1 KB routines taking turns: side by side, then 8 KB apart */
	two[0] = straight(0, KB);
	two[1] = straight(KB, KB);
	report("2 x 1 KB, adjacent", call_two, two, 64, PMCR_INSTRUCTION_CACHE_MISS_MODE,
	       PMCR_PIPELINE_FREEZE_BY_ICACHE_MISS_MODE);
	two[1] = straight(8 * KB, KB);
	report("2 x 1 KB, 8 KB apart", call_two, two, 64, PMCR_INSTRUCTION_CACHE_MISS_MODE,
	       PMCR_PIPELINE_FREEZE_BY_ICACHE_MISS_MODE);

	for (unsigned i = 0; i < sizeof(data_kb) / sizeof(*data_kb); i++) {
		snprintf(name, sizeof(name), "data %lu KB", (unsigned long)data_kb[i]);
		report(name, walk, (void *)(data_kb[i] * KB), data_kb[i] * KB / 32,
		       PMCR_OPERAND_CACHE_READ_MISS_MODE,
		       PMCR_PIPELINE_FREEZE_BY_DCACHE_MISS_MODE);
	}

	/* What KOS's own interrupts take from us */
	off = prof_measure(spin, (void *)20000000, PMCR_INTERRUPT_COUNTER_MODE).cycles;
	t = cycles();
	spin((void *)20000000);
	on = cycles() - t;
	printf("bench: spin %lu cycles irq off, %lu irq on (KOS takes %.3f%%)\n",
	       (unsigned long)off, (unsigned long)on, (double)(100.0f * ((float)on - off) / on));

	free(buf);
}
