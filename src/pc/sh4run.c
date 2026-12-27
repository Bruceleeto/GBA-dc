/* Runs the recompiler's output on a PC: just the SH-4 instructions it uses. 32-bit builds
 * only, so that an SH-4 address is a PC address. A call out of the arena is a C function;
 * afterwards every register C may change holds rubbish. */
#ifdef JITCHECK
#include <stdio.h>
#include <stdlib.h>
#include "jit/jit.h"
#include "sh4run.h"

struct sh4_counts sh4_counts;
static u32 r[16], pr, gbr = 0x1234, macl, mach, t;
u32 jit_keys[ARENA / 4];
static u32 lines[256];		/* the I-cache: 8 KB, direct-mapped */

#define DONE 0xdead0000u
#define L(a) (*(u32 *)(uintptr_t)aligned(a, 4))
#define W(a) (*(u16 *)(uintptr_t)aligned(a, 2))
#define B8(a) (*(u8 *)(uintptr_t)(a))

static void die(const char *why, u32 pc, u32 op)
{
	printf("sh4: %s at arena+%x, op %04x\n", why, (unsigned)(pc - (uintptr_t)jit_arena), (unsigned)op);
	for (int i = 0; i < 16; i++)
		printf("r%-2d %08x%c", i, (unsigned)r[i], i % 8 == 7 ? '\n' : ' ');
	sh4_dump(pc);
	exit(2);
}

static u32 now_pc, now_op;
static u32 aligned(u32 a, u32 n)
{
	if (a & (n - 1))
		die("unaligned address", now_pc, now_op);
	return a;
}

void sh4_dump(u32 pc)
{
	u32 from = pc - 32;

	for (u32 a = from; a < pc + 16; a += 2)
		printf("%s%04x", a == pc ? " >" : " ", *(u16 *)(uintptr_t)a);
	puts("");
}

/* One instruction that isn't a jump */
static void plain(u32 op, u32 pc, bool in_slot)
{
	u32 n = op >> 8 & 15, m = op >> 4 & 15, d = op & 15, i = op & 0xff, x, y;
	u64 w;

	now_pc = pc;
	now_op = op;
	switch (op >> 12) {
	case 0x0:
		switch (d) {
		case 0x2: if (m != 1) break; r[n] = gbr; return;
		case 0x4: B8(r[0] + r[n]) = r[m]; return;
		case 0x5: W(r[0] + r[n]) = r[m]; return;
		case 0x6: L(r[0] + r[n]) = r[m]; return;
		case 0x7: macl = r[n] * r[m]; return;
		case 0x8: if (op == 0x0008) t = 0; else if (op == 0x0018) t = 1; else break; return;
		case 0x9: if (op == 0x0009) return; if (m != 2) break; r[n] = t; return;
		case 0xa: if (m == 0) r[n] = mach; else if (m == 1) r[n] = macl; else if (m == 2) r[n] = pr; else break; return;
		case 0xc: r[n] = (s8)B8(r[0] + r[m]); return;
		case 0xd: r[n] = (s16)W(r[0] + r[m]); return;
		case 0xe: r[n] = L(r[0] + r[m]); return;
		}
		break;
	case 0x1: L(r[n] + d * 4) = r[m]; return;
	case 0x2:
		switch (d) {
		case 0x0: B8(r[n]) = r[m]; return;
		case 0x1: W(r[n]) = r[m]; return;
		case 0x2: L(r[n]) = r[m]; return;
		case 0x6: x = r[m]; r[n] -= 4; L(r[n]) = x; return;
		case 0x8: t = !(r[n] & r[m]); return;
		case 0x9: r[n] &= r[m]; return;
		case 0xa: r[n] ^= r[m]; return;
		case 0xb: r[n] |= r[m]; return;
		}
		break;
	case 0x3:
		x = r[n];
		y = r[m];
		switch (d) {
		case 0x0: t = x == y; return;
		case 0x2: t = x >= y; return;
		case 0x3: t = (s32)x >= (s32)y; return;
		case 0x5: w = (u64)x * y; macl = w; mach = w >> 32; return;
		case 0xd: w = (u64)((s64)(s32)x * (s32)y); macl = w; mach = w >> 32; return;
		case 0x6: t = x > y; return;
		case 0x7: t = (s32)x > (s32)y; return;
		case 0x8: r[n] = x - y; return;
		case 0xa: w = (u64)x - y - t; r[n] = w; t = w >> 63; return;
		case 0xb: r[n] = x - y; t = ((x ^ y) & (x ^ r[n])) >> 31; return;
		case 0xc: r[n] = x + y; return;
		case 0xe: w = (u64)x + y + t; r[n] = w; t = w >> 32 & 1; return;
		case 0xf: r[n] = x + y; t = (~(x ^ y) & (x ^ r[n])) >> 31; return;
		}
		break;
	case 0x4:
		if (d == 0xc || d == 0xd) {
			s32 c = r[m];

			if (c >= 0)
				r[n] <<= c & 31;
			else if (d == 0xd)
				r[n] = c & 31 ? r[n] >> (-c & 31) : 0;
			else
				r[n] = (s32)r[n] >> (c & 31 ? -c & 31 : 31);
			return;
		}
		switch (i) {
		case 0x00: t = r[n] >> 31; r[n] <<= 1; return;
		case 0x01: t = r[n] & 1; r[n] >>= 1; return;
		case 0x04: t = r[n] >> 31; r[n] = r[n] << 1 | t; return;
		case 0x05: t = r[n] & 1; r[n] = r[n] >> 1 | t << 31; return;
		case 0x24: x = r[n] >> 31; r[n] = r[n] << 1 | t; t = x; return;
		case 0x25: x = r[n] & 1; r[n] = r[n] >> 1 | t << 31; t = x; return;
		case 0x08: r[n] <<= 2; return;
		case 0x18: r[n] <<= 8; return;
		case 0x28: r[n] <<= 16; return;
		case 0x09: r[n] >>= 2; return;
		case 0x19: r[n] >>= 8; return;
		case 0x29: r[n] >>= 16; return;
		case 0x11: t = (s32)r[n] >= 0; return;
		case 0x15: t = (s32)r[n] > 0; return;
		case 0x21: t = r[n] & 1; r[n] = (s32)r[n] >> 1; return;
		case 0x13: r[n] -= 4; L(r[n]) = gbr; return;
		case 0x17: gbr = L(r[n]); r[n] += 4; return;
		case 0x1e: gbr = r[n]; return;
		case 0x22: r[n] -= 4; L(r[n]) = pr; return;
		case 0x26: pr = L(r[n]); r[n] += 4; return;
		}
		break;
	case 0x5: r[n] = L(r[m] + d * 4); return;
	case 0x6:
		x = r[m];
		switch (d) {
		case 0x0: r[n] = (s8)B8(x); return;
		case 0x1: r[n] = (s16)W(x); return;
		case 0x2: r[n] = L(x); return;
		case 0x3: r[n] = x; return;
		case 0x6: y = L(x); r[m] += 4; r[n] = y; return;
		case 0x7: r[n] = ~x; return;
		case 0x8: r[n] = (x & 0xffff0000) | (x >> 8 & 0xff) | (x & 0xff) << 8; return;
		case 0x9: r[n] = x >> 16 | x << 16; return;
		case 0xb: r[n] = -x; return;
		case 0xc: r[n] = x & 0xff; return;
		case 0xd: r[n] = x & 0xffff; return;
		case 0xe: r[n] = (s8)x; return;
		case 0xf: r[n] = (s16)x; return;
		}
		break;
	case 0x7: r[n] += (s8)i; return;
	case 0x8: if (n != 8) break; t = r[0] == (u32)(s8)i; return;
	case 0x9: if (in_slot) break; r[n] = (s16)W(pc + 4 + i * 2); return;
	case 0xc:
		switch (n) {
		case 0x2: L(gbr + i * 4) = r[0]; return;
		case 0x6: r[0] = L(gbr + i * 4); return;
		case 0x8: t = !(r[0] & i); return;
		case 0x9: r[0] &= i; return;
		case 0xa: r[0] ^= i; return;
		case 0xb: r[0] |= i; return;
		}
		break;
	case 0xd: if (in_slot) break; r[n] = L((pc & ~3u) + 4 + i * 4); return;
	case 0xe: r[n] = (s8)i; return;
	}
	die(in_slot ? "can't go in a delay slot" : "unknown instruction", pc, op);
}

static inline u32 fetch(u32 pc)
{
	u32 *line = &lines[pc >> 5 & 255];

	sh4_counts.insns++;
	sh4_counts.runtime += pc < sh4_counts.runtime_end;
	if (*line != pc >> 5) {
		*line = pc >> 5;
		sh4_counts.misses++;
	}
	return W(pc);
}

static u32 rubbish(void)
{
	static u32 v = 0x9e3779b9;

	return v = v * 1664525 + 1013904223;
}

u32 sh4_call(const void *entry, u32 arg)
{
	static u32 stack[1024];
	u32 pc = (uintptr_t)entry, base = (uintptr_t)jit_arena, to, op, n;

	for (int i = 0; i < 15; i++)
		r[i] = rubbish();
	r[4] = arg;
	r[15] = (uintptr_t)(stack + 1024);
	pr = DONE;
	while (pc != DONE) {
		if (pc - base >= ARENA) {	/* C */
			u32 (*fn)(u32, u32, u32) = (u32 (*)(u32, u32, u32))(uintptr_t)pc;

			if (gbr != 0x1234)
				die("C called with our GBR", pr, 0);
			r[0] = fn(r[4], r[5], r[6]);
			for (int i = 1; i < 8; i++)
				r[i] = rubbish();
			macl = rubbish();
			mach = rubbish();
			t = rubbish() >> 31;
			for (int i = 0; i < 256; i++)	/* and takes the cache */
				lines[i] = 0;
			pc = pr;
			continue;
		}
		if (jit_keys[(pc - base) / 4] && !(pc & 3))
			sh4_block(jit_keys[(pc - base) / 4], r);
		op = fetch(pc);
		n = op >> 8 & 15;
		switch (op & 0xf0ff) {
		case 0x000b: to = pr; goto slot;
		case 0x402b: to = r[n]; goto slot;
		case 0x400b: to = r[n]; pr = pc + 4; goto slot;
		}
		switch (op >> 12) {
		case 0xa: to = pc + 4 + ((s32)(op << 20) >> 19); goto slot;
		case 0xb: to = pc + 4 + ((s32)(op << 20) >> 19); pr = pc + 4; goto slot;
		case 0x8:
			if (n == 9 || n == 11) {
				pc = (n == 9) == t ? pc + 4 + (s8)op * 2 : pc + 2;
				continue;
			}
		}
		plain(op, pc, false);
		pc += 2;
		continue;
	slot:
		plain(fetch(pc + 2), pc + 2, true);
		pc = to;
	}
	if (r[15] != (uintptr_t)(stack + 1024))
		die("stack not put back", pc, 0);
	return r[0];
}
#endif
