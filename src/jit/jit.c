/* Thumb and ARM to SH-4.
 *
 * r4-r11 are the game's r0-r7, r12 its sp, r13 the cycles left, r14 points at g.r[8]. r0-r3 are
 * scratch, GBR points at rt[]. They stay there from block to block: nothing is loaded or saved
 * at the edges.
 *
 * Flags are worked out only if something reads them, and where the reader is a branch it
 * compares for itself. Flags are taken to be dead across calls and returns, as they are for
 * anything a C compiler made. Those that must be kept go to jit_nz (N is its top bit, Z is it
 * being 0), jit_c and jit_v.
 *
 * A key is a guest address, plus 1 for Thumb. */
#include <string.h>
#include "jit.h"
#include "sh4.h"

#ifdef __DREAMCAST__
#include <kos/cache.h>
#include <kos/irq.h>
#define code_sync(p, n) icache_sync_range((uintptr_t)(p), n)
#define sh4_call(fn, arg) (((u32 (*)(u32))(uintptr_t)(fn))(arg))
#else
#define code_sync(p, n) ((void)(n))
#endif

/* rt[]: what generated code reaches through GBR */
enum {
	RT_GBR, RT_FROM,	/* C's GBR; who asked to be linked */
	RT_LINK, RT_EXIT, RT_DISPATCH, RT_STEP, RT_STEPX,
	RT_R32, RT_R16, RT_R8, RT_R16S, RT_W32, RT_W16, RT_W8, RT_RANGER, RT_RANGEW, RT_STALE, RT_MODE, RT_PSR, RT_SWI,
	RT_NEAR, RT_NEAR_END = RT_NEAR + 28,	/* 7 kinds of access, as from RT_R32 to RT_W8, by AREAS */
	RT_HASH = RT_NEAR_END, RT_RTAB, RT_WTAB, RT_RAM, RT_SMC, RT_N
};
enum { EWRAM, IWRAM, ROM, VRAM, AREAS };
enum { LEAVE_EXIT, LEAVE_LINK, LEAVE_DISPATCH, LEAVE_STEP, LEAVE_STALE };
enum { R_LEFT = 13, R_G = 14, R_HOST = 15 };
enum { AT_SP = 5, AT_LR = 6, AT_PC = 8, AT_LEFT = 9, AT_NZ = 10, AT_C = 11, AT_V = 12 };	/* off r14 */
enum { FN = 8, FZ = 4, FC = 2, FV = 1, NZ = FN | FZ, ALL = 15 };
#define BIAS 0x40000000		/* taken off the count when C wants the next edge to stop */

struct region { u32 base, mask; };	/* base 0: ask C; or, if there is a mask, it is rom_map, or for writes video memory */
struct hash { u32 key, code; s32 cost; u32 pad; };
#define HASH 1024
#define TAB 32768

u8 jit_arena[ARENA] __attribute__((aligned(8192)));
struct jit_counts jit_counts;
static u32 rt[RT_N] __attribute__((aligned(32)));
static struct region rtab[256], wtab[256];
static struct hash hash[HASH] __attribute__((aligned(32)));
static struct { u32 key, code; } tab[TAB];
static u32 code_bits[(0x8000 + 0x40000) / 4 / 32];

/* Blocks from RAM. Games swap code in and out of it, Quake dozens of times a frame, and it is the
 * same few pieces each time: a block whose source was written over sleeps until it comes back.
 * Before its code are a way out for whoever still jumps there, and before that a copy of its source. */
enum { RAMS = 8192, WAY_OUT = 12 };
static struct ram_block {
	u32 key, code, first;	/* first: the instructions the jump to the way out replaces */
	u32 word;		/* where, from the start of IWRAM */
	u16 next;		/* + 1. Awake: starting in the same 128 bytes */
	u8 words, awake;
} rams[RAMS];
static unsigned nrams;
static u16 chain[sizeof(code_bits) / 4];	/* those awake */
static u16 sleepers[256];			/* and not, by key */
#define BED(key) (((key) >> 2 ^ (key) >> 10) & 255)
static bool rewrites[sizeof(code_bits) / 4];	/* code here has been written over before */
static u8 costs[sizeof(g.cost_s) + sizeof(g.cost_n)];
static u16 *out, *first_block;
/* Every load that may need C, in order: where it returns to in the arena, in halfwords, << 8,
 * and how many halfwords into its block it was. For the odd one that reads what isn't there
 * and gets the last instruction fetched. */
static u32 loads[ARENA / 32];
static unsigned nloads;
static u32 load_from;
static const void *enter;

static u32 ror(u32 v, u32 n) { return n ? v >> n | v << (32 - n) : v; }
static u32 at(const void *p) { return (uintptr_t)p; }
static void E(u32 op) { *out++ = op; }

static s32 jump_cost(u32 key)
{
	return g.cost_n[key & 1][key >> 24 & 15] + g.cost_s[key & 1][key >> 24 & 15];
}

/* ---- blocks we have ---- */

static u32 slot_of(u32 key)
{
	u32 i = (key * 0x9e3779b1u) >> 17;	/* 15 bits: TAB */

	while (tab[i].key && tab[i].key != key)
		i = (i + 1) & (TAB - 1);
	return i;
}

static u32 find(u32 key) { return tab[slot_of(key)].code; }

/* Compiled code's marks only: the others are for lines not drawn yet */
static void unmark_all(void)
{
	for (u32 i = 0; i < sizeof(g.code_map); i++)
		g.code_map[i] &= ~1;
}

static void reset(void)
{
	memset(tab, 0, sizeof(tab));
	memset(hash, 0, sizeof(hash));
	unmark_all();
	memset(code_bits, 0, sizeof(code_bits));
	memset(chain, 0, sizeof(chain));
	memset(sleepers, 0, sizeof(sleepers));
	nrams = 0;
	memcpy(costs, g.cost_s, sizeof(costs));
#ifndef __DREAMCAST__
	memset(jit_keys, 0, sizeof(jit_keys));
#endif
	out = first_block;
	nloads = 0;
	jit_counts.blocks = 0;
	jit_counts.resets++;
}

static u8 *ram_at(u32 a)
{
	return a >> 24 == 3 ? g.iwram + (a & 0x7fff) : a >> 24 == 2 ? g.ewram + (a & 0x3ffff) : NULL;
}

static u32 word_of(u32 a) { return (ram_at(a) - g.iwram) >> 2; }

static void mark(u32 word)
{
	code_bits[word >> 5] |= 1u << (word & 31);
	g.code_map[word >> 5] |= 1;
}

static void mark_run(u32 word, u32 n)
{
	while (n) {
		u32 bit = word & 31, some = 32 - bit < n ? 32 - bit : n;

		code_bits[word >> 5] |= (some == 32 ? ~0u : (1u << some) - 1) << bit;
		g.code_map[word >> 5] |= 1;
		word += some;
		n -= some;
	}
}

static const u32 *source(const struct ram_block *b) { return (u32 *)(uintptr_t)(b->code - WAY_OUT) - b->words; }

/* First instructions of blocks, changed. Leaving the cache to look after them costs more than
 * the change does, so it is done for many at once */
static u32 changed[32];
static unsigned nchanged;
static const void *forget;

static void sync_changed(void)
{
#ifdef __DREAMCAST__
	if (nchanged) {
		irq_mask_t old = irq_disable();

		((void (*)(u32 *, u32))((uintptr_t)forget | 0x20000000))(changed, nchanged);
		irq_restore(old);
	}
#endif
	nchanged = 0;
}

static void change(u32 code, u32 v)
{
	*(u32 *)(uintptr_t)code = v;
#ifdef __DREAMCAST__
	__asm__ volatile("ocbwb @%0" : : "r" (code) : "memory");
#endif
	changed[nchanged++] = 0xf0000000 | (code & 0x1fe0);	/* its line, in the instruction cache's address array */
	if (nchanged == sizeof(changed) / sizeof(*changed))
		sync_changed();
}

/* The code itself stays: it may be running right now. sync_changed() must follow */
static void put_to_sleep(struct ram_block *b)
{
	struct hash *h = &hash[b->key >> 1 & (HASH - 1)];

	b->awake = 0;
	change(b->code, (BRA | (-(WAY_OUT + 4) / 2 & 0xfff)) | (u32)NOP << 16);
	tab[slot_of(b->key)].code = 0;
	if (h->key == b->key)
		h->key = 0;
#ifndef __DREAMCAST__
	jit_keys[(b->code - at(jit_arena)) / 4] = 0;
#endif
}

static void wake(struct ram_block *b)
{
	u32 s = slot_of(b->key);

	b->awake = 1;
	change(b->code, b->first);
	sync_changed();
	tab[s].key = b->key;
	tab[s].code = b->code;
	mark_run(b->word, b->words);
#ifndef __DREAMCAST__
	jit_keys[(b->code - at(jit_arena)) / 4] = b->key;
#endif
}

static bool as_compiled(const struct ram_block *b, const u32 *now)
{
	const u32 *was = source(b);

	for (unsigned n = b->words; n; n--)
		if (*was++ != *now++)
			return false;
	return true;
}

/* Have we compiled what is at key now? */
static u32 wake_up(u32 key)
{
	u32 word = word_of(key);

	for (u16 *at = &sleepers[BED(key)]; *at; at = &rams[*at - 1].next) {
		struct ram_block *b = &rams[*at - 1];

		if (b->key == key && as_compiled(b, (const u32 *)g.iwram + word)) {
			unsigned n = *at;

			*at = b->next;
			b->next = chain[word >> 5];
			chain[word >> 5] = n;
			wake(b);
			jit_counts.wakes++;
			return b->code;
		}
	}
	return 0;
}

static unsigned times;

/* The game wrote n words, 32 at most, where there may be compiled code. The marks can say there is
 * code where there no longer is any; finding that out here clears them. */
static void rewritten_run(u32 word, u32 n)
{
	u32 c = word >> 5, last = (word + n - 1) >> 5, shift = word & 31, all = n == 32 ? ~0u : (1u << n) - 1;
	u32 here = code_bits[c] & all << shift, after = last > c ? code_bits[last] & all >> (32 - shift) : 0, kept = 0;
	const u32 *now = (u32 *)g.iwram + word;

	if ((g.code_map[c] | g.code_map[last]) & 2)
		hdma_wrote(word, n);
	if (!(here | after))
		return;
	jit_counts.purges++;
	if ((here && !rewrites[c]) || (after && !rewrites[last])) {
		/* others may have looked at the flags it wants: start again, warned */
		rewrites[c] |= here != 0;
		rewrites[last] |= after != 0;
		if (++times == 8)	/* it makes a habit of it */
			memset(rewrites, true, sizeof(rewrites));
		for (unsigned i = 0; i < nrams; i++)
			if (rams[i].awake)
				put_to_sleep(&rams[i]);
		sync_changed();
		nrams = 0;
		memset(chain, 0, sizeof(chain));
		memset(sleepers, 0, sizeof(sleepers));
		unmark_all();
		memset(code_bits, 0, sizeof(code_bits));
		return;
	}
	for (u32 k = c < 2 ? 0 : c - 2; k <= last; k++)	/* MAX instructions reach no further */
		for (u16 *at = &chain[k]; *at; ) {
			unsigned i = *at;
			struct ram_block *b = &rams[i - 1];
			u32 from = b->word > word ? b->word - word : 0, to = b->word + b->words - word, w;
			const u32 *was = source(b) - b->word + word;

			if ((s32)to <= 0 || from >= n) {
				at = &b->next;
				continue;
			}
			to = to < n ? to : n;
			for (w = from; w < to && was[w] == now[w]; w++)
				;
			if (w == to) {
				kept |= (to - from == 32 ? ~0u : (1u << (to - from)) - 1) << from;
				at = &b->next;
				continue;
			}
			put_to_sleep(b);
			*at = b->next;
			b->next = sleepers[BED(b->key)];
			sleepers[BED(b->key)] = i;
		}
	sync_changed();
	code_bits[c] &= ~(here & ~(kept << shift));
	if (!code_bits[c])
		g.code_map[c] &= ~1;
	if (after) {
		code_bits[last] &= ~(after & ~(kept >> (32 - shift)));
		if (!code_bits[last])
			g.code_map[last] &= ~1;
	}
}

static void rewritten(u32 off) { rewritten_run(off >> 2, 1); }

/* ---- decoding ---- */

enum { OP, BCC, B, BL, INDIRECT, STEPX };	/* the last three, and B, end a block */
enum { F_NZ, F_SUB, F_ADD, F_TST, F_T };	/* how flags came about */
struct insn {
	u32 pc, op, target;
	u16 reads, writes;	/* registers */
	u8 kind, size, extra;	/* extra: cycles beyond fetching it */
	u8 uses, sets, cc;	/* flags */
	u8 kills;		/* those it sets whatever happens */
	bool cond, cond_only;	/* happens only if cc; reads flags for nothing else */
	bool follows;		/* same condition as the one before: tested once */
	u8 how;			/* it sets flags */
	bool plain;		/* from registers we hold, or a constant */
	u16 breg;		/* the second of them */
	u8 live, target_live;	/* wanted after it, and where it branches to */
	u8 memory;		/* 1 loads, 2 stores or worse */
	u8 fuse;		/* a setter: its branches compare for themselves; a branch: does so */
};

static const u8 cc_uses[16] = {
	FZ, FZ, FC, FC, FN, FN, FV, FV, FC | FZ, FC | FZ, FN | FV, FN | FV, ALL & ~FC, ALL & ~FC,
};

static void decode_thumb(struct insn *i, u32 pc)
{
	u32 op = fetch16(pc), rd = op & 7, rs = op >> 3 & 7, r8 = op >> 8 & 7, h;

	*i = (struct insn){ .pc = pc, .op = op, .size = 2 };
	switch (op >> 11) {
	case 0x00: case 0x01: case 0x02:
		i->reads = 1 << rs;
		i->writes = 1 << rd;
		i->sets = op >> 6 & 0x7f ? NZ | FC : NZ;
		break;
	case 0x03:
		i->reads = 1 << rs | (op >> 10 & 1 ? 0 : 1 << (op >> 6 & 7));
		i->writes = 1 << rd;
		i->sets = ALL;
		break;
	case 0x04: i->writes = 1 << r8; i->sets = NZ; break;
	case 0x05: i->reads = 1 << r8; i->sets = ALL; break;
	case 0x06: case 0x07: i->reads = i->writes = 1 << r8; i->sets = ALL; break;
	case 0x08:
		if (op >> 10 & 1) {
			rd |= op >> 4 & 8;
			rs = op >> 3 & 15;
			i->reads = 1 << rs | ((op >> 8 & 3) < 2 ? 1 << rd : 0);
			if ((op >> 8 & 3) == 1) {
				i->sets = ALL;
			} else if ((op >> 8 & 3) == 3) {
				i->kind = INDIRECT;
			} else {
				i->writes = 1 << rd;
				if (rd == 15)
					i->kind = INDIRECT;
			}
			break;
		}
		h = op >> 6 & 15;
		i->reads = 1 << rs | (h == 9 || h == 15 ? 0 : 1 << rd);
		i->writes = h == 8 || h == 10 || h == 11 ? 0 : 1 << rd;
		i->sets = h == 5 || h == 6 || (h >= 9 && h <= 11) ? ALL : NZ;
		i->uses = h == 5 || h == 6 ? FC : 0;
		i->extra = h == 13 ? 2 : h == 2 || h == 3 || h == 4 || h == 7;
		break;
	case 0x09: i->writes = 1 << r8; i->extra = 2; i->memory = 1; break;
	case 0x0a: case 0x0b:
		h = op >> 9 & 7;
		i->reads = 1 << rs | 1 << (op >> 6 & 7);
		goto transfer;
	case 0x0c: case 0x0d: case 0x0e: case 0x0f: case 0x10: case 0x11:
		h = op >> 11 & 1 ? 4 : 0;
		i->reads = 1 << rs;
	transfer:
		if (h < 3)
			i->reads |= 1 << rd;
		else
			i->writes = 1 << rd;
		i->extra = h < 3 ? 1 : 2;
		i->memory = h < 3 ? 2 : 1;
		break;
	case 0x12: i->reads = 1 << r8 | 1 << 13; i->extra = 1; i->memory = 2; break;
	case 0x13: i->reads = 1 << 13; i->writes = 1 << r8; i->extra = 2; i->memory = 1; break;
	case 0x14: i->writes = 1 << r8; break;
	case 0x15: i->reads = 1 << 13; i->writes = 1 << r8; break;
	case 0x16: case 0x17:
		i->reads = i->writes = 1 << 13;
		if ((op & 0xff00) == 0xb000)
			break;
		i->memory = 2;
		h = (op & 0xff) | (op >> 8 & 1) << (op >> 11 & 1 ? 15 : 14);
		i->extra = __builtin_popcount(h ? h : 1) + 1;
		if ((op & 0xfe00) == 0xb400) {
			i->reads |= h;
		} else if ((op & 0xfe00) == 0xbc00) {
			i->writes |= h;
			if (h >> 15 || !h)
				i->kind = INDIRECT;
		} else {
			i->extra = 0;
			i->kind = STEPX;
		}
		break;
	case 0x18: case 0x19:
		h = op & 0xff;
		i->reads = 1 << r8 | (op >> 11 & 1 ? 0 : h);
		i->writes = 1 << r8 | (op >> 11 & 1 ? h : 0);
		i->memory = 2;
		i->extra = __builtin_popcount(h ? h : 1) + 1;
		if (!h)
			i->kind = STEPX;
		break;
	case 0x1a: case 0x1b:
		i->cc = op >> 8 & 15;
		if (i->cc >= 14) {
			i->kind = STEPX;
			break;
		}
		i->kind = BCC;
		i->uses = cc_uses[i->cc];
		i->target = pc + 4 + (s8)op * 2;
		break;
	case 0x1c: i->kind = B; i->target = pc + 4 + ((s32)(op << 21) >> 20); break;
	case 0x1e:
		h = fetch16(pc + 2);
		i->writes = 1 << 14;
		if (h >> 11 == 0x1f) {
			i->kind = BL;
			i->size = 4;
			i->target = (pc + 4 + ((s32)(op << 21) >> 9) + (h & 0x7ff) * 2) & ~1u;
		}
		break;
	default: i->kind = STEPX;
	}
	i->kills = i->sets;
	i->cond_only = i->kind == BCC;
	h = op >> 6 & 15;
	i->plain = !(i->reads & 0xdf00);
	switch (op >> 11) {
	case 0x03: i->how = op >> 9 & 1 ? F_SUB : F_ADD; i->breg = op >> 10 & 1 ? 0 : 1 << (op >> 6 & 7); break;
	case 0x05: case 0x07: i->how = F_SUB; break;
	case 0x06: i->how = F_ADD; break;
	case 0x08:
		if (op >> 10 & 1 || h == 10)
			i->how = F_SUB;
		else if (h == 8)
			i->how = F_TST;
		else if (h == 11)
			i->how = F_ADD;
	}
}

static bool in_host(unsigned r) { return r < 8 || r == 13; }

#define CONTROL(op) (((op) & 0xffffff00) == 0xe321f000)	/* msr cpsr_c, #n: Quake gets more registers that way */

static void decode_arm(struct insn *i, u32 pc)
{
	u32 op = fetch32(pc), rd = op >> 12 & 15, rn = op >> 16 & 15, rm = op & 15, code = op >> 21 & 15;
	bool s = op >> 20 & 1, load = s, wback, logical;

	*i = (struct insn){ .pc = pc, .op = op, .size = 4, .cc = op >> 28 };
	i->cond = i->cc < 14;
	i->cond_only = true;
	if (i->cc == 15)
		goto odd;
	if (i->cond)
		i->uses = cc_uses[i->cc];
	wback = !(op >> 24 & 1) || (op >> 21 & 1);
	switch (op >> 25 & 7) {
	case 0:
		if ((op & 0x0ffffff0) == 0x012fff10) {
			i->reads = 1 << rm;
			i->kind = INDIRECT;
			return;
		}
		if ((op & 0x90) == 0x90) {
			if (op & 0x60) {
				i->reads = 1 << rn | (op >> 22 & 1 ? 0 : 1 << rm);
				goto transfer;
			}
			if (op >> 24 & 1) {	/* swap */
				i->reads = 1 << rn | 1 << rm;
				i->writes = 1 << rd;
				i->extra = 3;
				i->memory = 2;
				return;
			}
			/* rd and rn change places */
			i->reads = 1 << rm | 1 << (op >> 8 & 15) | (op >> 21 & 1 ? 1 << rd : 0);
			i->writes = 1 << rn;
			i->extra = 2;
			if (op >> 23 & 1) {
				if (op >> 21 & 1)
					i->reads |= 1 << rn;
				i->writes |= 1 << rd;
				i->extra = 3;
			}
			i->sets = s ? NZ : 0;
			break;
		}
		/* fallthrough */
	case 1:
		if ((op & 0x01900000) == 0x01000000) {	/* status registers */
			if (CONTROL(op)) {
				i->kind = STEPX;
				return;
			}
			i->uses = ALL;
			i->cond_only = false;
			if (!(op >> 21 & 1))
				i->writes = 1 << rd;
			else if (!(op >> 22 & 1))
				i->kind = STEPX;	/* the mode, and with it the registers */
			return;
		}
		logical = 0xf303 >> code & 1;
		if (code != 13 && code != 15)
			i->reads = 1 << rn;
		i->plain = in_host(rn);
		if (!(op >> 25 & 1)) {
			i->reads |= 1 << rm;
			i->breg = 1 << rm;
			i->plain = i->plain && in_host(rm) && !(op & 0xff0);
			if (op >> 4 & 1) {
				i->reads |= 1 << (op >> 8 & 15);
				i->extra = 1;
			}
		} else if (logical) {
			i->plain = false;
		}
		if (code < 8 || code > 11) {
			i->writes = 1 << rd;
			if (rd == 15) {
				if (s)
					goto odd;
				i->kind = INDIRECT;
			}
		}
		if (code >= 5 && code <= 7) {
			i->uses |= FC;
			i->cond_only = false;
		}
		if (!(op >> 25 & 1) && (op & 0xff0) == 0x060) {	/* RRX */
			i->uses |= FC;
			i->cond_only = false;
		}
		if (!s)
			return;
		i->how = code == 2 || code == 10 || code == 3 ? F_SUB : code == 4 || code == 11 ? F_ADD :
			 code == 8 ? F_TST : F_NZ;
		if (code == 3)
			i->plain = false;
		i->sets = !logical ? ALL : op >> 25 & 1 ? (op & 0xf00 ? NZ | FC : NZ) :
			  op >> 4 & 1 || !(op & 0xff0) ? NZ : NZ | FC;
		break;
	case 3:
		if (op & 0x10)
			goto odd;
		i->reads = 1 << rm;
		if ((op & 0xff0) == 0x060) {
			i->uses |= FC;
			i->cond_only = false;
		}
		/* fallthrough */
	case 2:
		if (g.booting && (op & 0x0ff00fff) == 0x05c00301)	/* HALTCNT: sleep right there */
			goto odd;
		i->reads |= 1 << rn;
	transfer:
		if (load)
			i->writes = 1 << rd;
		else
			i->reads |= 1 << rd;
		if (wback)
			i->writes |= 1 << rn;
		i->extra = load ? 2 : 1;
		i->memory = load ? 1 : 2;
		if (load && rd == 15)
			i->kind = INDIRECT;
		return;
	case 4:
		if (!(op & 0xffff) || (op >> 22 & 1))
			goto odd;
		i->reads = 1 << rn | (load ? 0 : op & 0xffff);
		i->writes = (op >> 21 & 1) << rn | (load ? op & 0xffff : 0);
		i->memory = 2;
		i->extra = __builtin_popcount(op & 0xffff) + 1;
		if (load && (op >> 15 & 1))
			i->kind = INDIRECT;
		return;
	case 5:
		i->kind = i->cond ? BCC : op >> 24 & 1 ? BL : B;
		i->target = pc + 8 + ((s32)(op << 8) >> 6);
		if (op >> 24 & 1)
			i->writes = 1 << 14;
		return;
	default:
	odd:
		i->uses = ALL;
		i->cond_only = false;
		i->kind = STEPX;
		if ((op >> 25 & 7) == 4)
			i->extra = __builtin_popcount(op & 0xffff ? op & 0xffff : 1) + 1;
		return;
	}
	i->kills = i->cond ? 0 : i->sets;
}

static void decode(struct insn *i, u32 pc, bool thumb)
{
	if (thumb)
		decode_thumb(i, pc);
	else
		decode_arm(i, pc);
}

/* Do calls and returns here carry no flags? True of what compilers make: Thumb code in ROM. ARM code, and
 * anything in RAM, may be written by hand: Quake's functions answer in flags, Golden Sun's BX to ARM. */
static bool tidy(u32 pc, bool thumb) { return thumb && !ram_at(pc); }
enum { BX_PC = 0x4778 };	/* on into ARM code: not a return */

/* And calls to target, unless it is only a BX to anywhere, perhaps after loading an address: Golden Sun 2 */
static bool tidy_call(u32 target)
{
	target &= ~1u;
	if ((fetch16(target) & 0xf800) == 0x4800)
		target += 2;
	return (fetch16(target) & 0xff80) != 0x4700;
}

/* Which flags does the code at pc read before setting them? */
static u32 own, own_end;	/* the block being compiled */

static u8 wanted_at(u32 pc, bool thumb, int depth)
{
	u8 undecided = ALL, wanted = 0;

	for (int n = 0; n < 10 && undecided; n++) {
		struct insn i;

		if (ram_at(pc) && pc - own >= own_end - own) {
			if (rewrites[word_of(pc) >> 5])
				return wanted | undecided;
			mark(word_of(pc));
			mark(word_of(pc + 3));
		}
		decode(&i, pc, thumb);
		wanted |= undecided & i.uses;
		undecided &= ~i.kills;
		pc += i.size;
		if (i.cond && i.kind != BCC) {
			if (i.kind == INDIRECT)
				return wanted | undecided;
			continue;
		}
		switch (i.kind) {
		case INDIRECT: return tidy(i.pc, thumb) && i.op != BX_PC ? wanted : wanted | undecided;
		case BL:
			if (tidy(i.pc, thumb))
				return tidy_call(i.target) ? wanted : wanted | undecided;
			/* fallthrough */
		case B: pc = i.target; break;
		case STEPX: return wanted | undecided;
		case BCC:
			if (!depth)
				return wanted | undecided;
			wanted |= undecided & wanted_at(i.target, thumb, depth - 1);
		}
	}
	return wanted | undecided;
}

/* ---- emitting ---- */

#define MAX 48
static struct insn ins[MAX];
static unsigned count;
static bool thumb;		/* the block being compiled */
static s32 pend;		/* cycles used but not yet taken off r13 */
static u32 known, value[16];	/* registers holding a constant */
static u8 area[16];		/* the top byte of the address a register probably holds, or 0 */
static u32 learned;		/* those since it was last cleared */
static struct { u32 v; u16 *at; } lits[256];
static struct { u8 what; bool shrt; u32 key; u16 *from, *back; } stubs[128];
static unsigned nlits, nstubs;
static bool far, too_far;
enum { S_LINK, S_EXIT, S_STEP, S_LEAVE };

static int hr(unsigned r) { return r < 8 ? 4 + r : 12; }	/* r0-r7 and sp */

static void lit(u32 v, int n)
{
	lits[nlits].v = v;
	lits[nlits++].at = out;
	E(MOVL_PC(0, n));
}

static void imm(u32 v, int n)
{
	s32 s = v;

	if (s == (s8)s) {
		E(MOVI(s, n));
	} else if (v < 256) {
		E(MOVI(v, n));
		E(EXTUB(n, n));
	} else if (s == (s32)((u32)(s8)(s >> 8) << 8)) {
		E(MOVI(s >> 8, n));
		E(SHLL8(n));
	} else if (s == (s32)((u32)(s8)(s >> 16) << 16)) {
		E(MOVI(s >> 16, n));
		E(SHLL16(n));
	} else if (s == (s32)((u32)(s8)(s >> 2) << 2)) {
		E(MOVI(s >> 2, n));
		E(SHLL2(n));
	} else {
		lit(v, n);
	}
}

static void add_imm(s32 v, int n)	/* may use r2 */
{
	if (v >= -256 && v <= 254) {
		for (; v; ) {
			s32 s = v > 127 ? 127 : v < -128 ? -128 : v;

			E(ADDI(s, n));
			v -= s;
		}
		return;
	}
	imm(v, 2);
	E(ADD(2, n));
}

static void flush(void)
{
	add_imm(-pend, R_LEFT);
	pend = 0;
}

/* The slot after a jump: takes the cycles off if one instruction can */
static void slot(void)
{
	E(pend ? ADDI(-pend, R_LEFT) : NOP);
	pend = 0;
}

static void call(int fn)	/* leaves with jmp if fn doesn't return: see leave */
{
	if (pend > 128)
		flush();
	E(LDGBR(fn));
	E(fn == RT_DISPATCH || fn == RT_STEPX ? JMP(0) : JSR(0));
	slot();
}

static void stub(int what, bool shrt, u32 key, u16 *from)
{
	stubs[nstubs].what = what;
	stubs[nstubs].shrt = shrt;
	stubs[nstubs].key = key;
	stubs[nstubs++].from = from;
}

static int reach(const u16 *from, u32 to) { return ((s32)(to - at(from)) - 4) / 2; }

static void point(u16 *from, const u16 *to, bool shrt)
{
	int d = reach(from, at(to));

	if (shrt && d != (s8)d)
		too_far = true;
	*from = shrt ? (*from & 0xff00) | I8(d) : BRA | (d & 0xfff);
}

/* Branch to a stub if T is not as wanted */
static void unless(bool t, int what, u32 key)
{
	if (far) {
		E((t ? BT : BF) | 1);
		stub(what, false, key, out);
		E(BRA);
		E(NOP);
	} else {
		stub(what, true, key, out);
		E(t ? BF : BT);
	}
}

/* Go to a fixed address. Backward ones are edges, where events get their chance. */
static void go(u32 key, bool edge, s32 cost, s32 idle)
{
	u32 code = find(key);

	pend += cost;
	if (edge || pend > 128)
		flush();
	if (idle) {	/* nothing can change until the next event: let the time pass */
		u16 *top = out;

		E(CMPPL(R_LEFT));
		unless(true, S_EXIT, key);
		if (idle > 128)
			add_imm(-idle, R_LEFT);
		E(BRA);
		point(out - 1, top, false);
		E(idle > 128 ? NOP : ADDI(-idle, R_LEFT));
		return;
	}
	if (edge) {
		E(CMPPL(R_LEFT));
		if (code && reach(out, code) >= -128) {
			E(BT);
			point(out - 1, (u16 *)(uintptr_t)code, true);
			stub(S_EXIT, false, key, out);
			E(BRA);
			E(NOP);
			return;
		}
		unless(true, S_EXIT, key);
	}
	if (code && reach(out, code) >= -2048 && reach(out, code) < 2048) {
		E(BRA);
		point(out - 1, (u16 *)(uintptr_t)code, false);
	} else {
		stub(S_LINK, false, key, out);
		E(BRA);
	}
	slot();
}

/* ---- flags ---- */

/* How the last instruction that set flags did it, for the branches that will ask */
static struct { u8 how; int a, b, d; u32 k; } fl;	/* host registers; b < 0: the constant k */

/* T = the condition; returns what T is when it holds */
static bool test(unsigned cc)
{
	bool yes = !(cc & 1);
	int b = fl.b;

	if (fl.how == F_T)
		return fl.k;
	if ((cc < 2 || (cc & ~1u) == 4) && (fl.d >= 0 || fl.how == F_TST)) {
		int d = fl.d;

		if (fl.how == F_TST) {
			if (cc < 2) {
				E(TST(fl.a, fl.b));
				return yes;
			}
			E(MOV(fl.a, d = 0));
			E(AND(fl.b, 0));
		}
		E(cc < 2 ? TST(d, d) : CMPPZ(d));
		return cc < 2 ? yes : !yes;
	}
	if (b < 0) {
		if (!fl.k && fl.how == F_SUB)
			switch (cc & ~1u) {
			case 0x0: E(TST(fl.a, fl.a)); return yes;
			case 0x2: E(SETT); return yes;
			case 0x4: E(CMPPZ(fl.a)); return !yes;
			case 0x6: E(CLRT); return yes;
			case 0x8: E(TST(fl.a, fl.a)); return !yes;
			case 0xa: E(CMPPZ(fl.a)); return yes;
			case 0xc: E(CMPPL(fl.a)); return yes;
			}
		imm(fl.k, b = 1);
	}
	if (fl.how == F_ADD) {	/* carry only: the sum came out below what was added */
		E(CMPHI(fl.d, b));
		return yes;
	}
	switch (cc & ~1u) {
	case 0x0: E(CMPEQ(b, fl.a)); return yes;
	case 0x2: E(CMPHS(b, fl.a)); return yes;
	case 0x4: E(MOV(fl.a, 0)); E(SUB(b, 0)); E(CMPPZ(0)); return !yes;
	case 0x6: E(MOV(fl.a, 0)); E(SUBV(b, 0)); return yes;
	case 0x8: E(CMPHI(b, fl.a)); return yes;
	case 0xa: E(CMPGE(b, fl.a)); return yes;
	default: E(CMPGT(b, fl.a)); return yes;
	}
}

/* The same from the kept flags */
static bool test_kept(unsigned cc)
{
	bool yes = !(cc & 1);

	switch (cc & ~1u) {
	case 0x0: E(LDLD(AT_NZ, R_G, 0)); E(TST(0, 0)); return yes;
	case 0x2: E(LDLD(AT_C, R_G, 0)); E(TST(0, 0)); return !yes;
	case 0x4: E(LDLD(AT_NZ, R_G, 0)); E(CMPPZ(0)); return !yes;
	case 0x6: E(LDLD(AT_V, R_G, 0)); E(TST(0, 0)); return !yes;
	case 0x8:
		E(LDLD(AT_C, R_G, 0));
		E(LDLD(AT_NZ, R_G, 1));
		E(XORI(1));
		break;
	default:
		E(LDLD(AT_NZ, R_G, 1));
		E(LDLD(AT_V, R_G, 2));
		E(MOV(1, 0));
		E(ROTL(0));
		E(XOR(2, 0));
		E(ANDI(1));
		if ((cc & ~1u) == 0xa) {
			E(TST(0, 0));
			return yes;
		}
	}
	E(TST(1, 1));	/* and not equal */
	E(MOVT(1));
	E(OR(1, 0));
	E(TST(0, 0));
	return yes;
}

/* Can whoever reads these flags work them out? next: it comes straight after, so T will do */
static bool can_test(const struct insn *i, unsigned cc, u32 changed, bool next)
{
	bool simple = cc < 2 || cc == 4 || cc == 5;
	bool d_ok = i->writes && !(i->writes & (changed | 0xdf00));
	bool in_ok = i->plain && !(i->reads & (changed | i->writes));

	switch (i->how) {
	case F_SUB: return (simple && i->writes ? d_ok : in_ok) || next;
	case F_ADD: return d_ok && (simple || ((cc == 2 || cc == 3) && i->plain && !(i->breg & (changed | i->writes))));
	case F_TST: return simple && (in_ok || next);
	}
	return simple && (d_ok || next);
}

/* ARM that leaves its flags nowhere they can be tested: long multiplies, and what is stepped */
static bool arm_loose(const struct insn *i)
{
	u32 op = i->op;

	if ((op >> 25 & 7) == 0 && (op & 0x90) == 0x90)
		return (op >> 23 & 1) || ((i->reads | i->writes) >> 15 & 1);
	return !(op >> 25 & 1) && (op >> 4 & 1) && ((i->reads >> 15 & 1) || (i->live & FC));
}

static void plan(unsigned n)
{
	struct insn *i = &ins[n];
	u8 need = i->live & i->sets;
	u32 changed = 0;
	u64 branches = 0;

	if (!i->sets || i->cond || (!thumb && arm_loose(i)))
		return;
	for (unsigned j = n + 1; need && j < count; j++) {
		const struct insn *u = &ins[j];

		if (u->target_live & need)
			return;
		if (u->uses & need) {
			if (!u->cond_only || (u->uses & need) != u->uses)
				return;
			if (!can_test(i, u->cc, changed, j == n + 1 && !(u->live & need)))
				return;
			branches |= 1ull << j;
		}
		need &= ~u->kills & u->live;
		if (need && u->sets)
			return;		/* it would take fl over */
		changed |= u->writes;
	}
	if (need || !branches)
		return;
	i->fuse = 1;
	for (unsigned j = n + 1; j < count; j++)
		if (branches >> j & 1)
			ins[j].fuse = 1;
}

/* Flags fused but their makings won't last: have T ready for the next instruction */
static void settle(const struct insn *i, bool fuse)
{
	const struct insn *next = i + 1;

	if (fuse && next < ins + count && next->cond_only && (next->uses & i->sets) && !can_test(i, next->cc, 0, false)) {
		fl.k = test(next->cc);
		fl.how = F_T;
	}
}

static void keep_t(int where, bool flip)
{
	E(MOVT(0));
	if (flip)
		E(XORI(1));
	E(STLD(0, where, R_G));
}

/* Before an add or subtract: what of C, V (and N, Z if there is no result) must be kept */
static void keep_sum(int a, int b, bool sub, u8 need, bool result)
{
	if (need & FC) {
		if (sub) {
			E(CMPHS(b, a));
		} else {
			E(MOV(a, 0));
			E(CLRT);
			E(ADDC(b, 0));
		}
		keep_t(AT_C, false);
	}
	if (need & FV) {
		E(MOV(a, 0));
		E(sub ? SUBV(b, 0) : ADDV(b, 0));
		keep_t(AT_V, false);
	}
	if (!result && (need & NZ)) {
		E(MOV(a, 0));
		E(sub ? SUB(b, 0) : ADD(b, 0));
		E(STLD(0, AT_NZ, R_G));
	}
}

/* ---- instructions ---- */

static int get(unsigned r, int spare, u32 pc)	/* a register's value, in spare if it lives in memory */
{
	if (r < 8 || r == 13)
		return hr(r);
	if (r == 15)
		imm(pc + 4, spare);
	else
		E(LDLD(r - 8, R_G, spare));
	return spare;
}

static void put(int from, unsigned r)
{
	if (r < 8 || r == 13) {
		if (from != hr(r))
			E(MOV(from, hr(r)));
	} else {
		E(STLD(from, r - 8, R_G));
	}
}

static void set_known(unsigned r, u32 v)
{
	known |= 1u << r;
	learned |= 1u << r;
	value[r] = v;
}

/* A BIOS call, unless it goes somewhere else afterwards or waits there: SoftReset, IntrWait */
static bool stays(unsigned n) { return !g.booting && n && n != 4 && n != 5; }
static void swi(u32 pc, u32 next)
{
	if (pend > 128)
		flush();
	lit(pc, 1);
	call(RT_SWI);
	go(next, true, 0, 0);
}

/* Let the interpreter do this one, then carry on */
static void step(const struct insn *i)
{
	if (pend > 128)
		flush();
	lit(i->pc | thumb, 1);
	call(RT_STEP);
}

static void shift(unsigned type, u32 n, int r)	/* 1 to 31 */
{
	static const u8 by[4] = { 16, 8, 2, 1 };
	static const u16 ops[2][4] = { { 0x4028, 0x4018, 0x4008, 0x4000 }, { 0x4029, 0x4019, 0x4009, 0x4001 } };
	u32 left = n, steps = 0;

	if (type < 2) {
		for (int k = 0; k < 4; k++)
			for (; left >= by[k]; left -= by[k])
				steps++;
		if (steps <= 2) {
			for (int k = 0; k < 4; k++)
				for (; n >= by[k]; n -= by[k])
					E(ops[type][k] | r << 8);
			return;
		}
	} else if (n <= 2) {
		while (n--)
			E(SHAR(r));
		return;
	}
	E(MOVI(type ? -n : n, 0));
	E(type == 2 ? SHAD(0, r) : SHLD(0, r));
}

static void shift_imm(const struct insn *i, u8 keep)
{
	unsigned type = i->op >> 11, n = i->op >> 6 & 31;
	int d = hr(i->op & 7), s = hr(i->op >> 3 & 7);

	if (!n && type)
		n = 32;
	if ((keep & FC) && n) {
		u32 bit = type ? n - 1 : 32 - n;

		E(MOV(s, 1));
		if (bit)
			shift(1, bit, 1);
		E(MOV(1, 0));
		E(ANDI(1));
		E(STLD(0, AT_C, R_G));
	}
	if (n == 32 && type == 1) {
		E(MOVI(0, d));
	} else {
		if (d != s)
			E(MOV(s, d));
		if (n)
			shift(type, n == 32 ? 31 : n, d);
	}
	fl.d = d;
}

static bool alu(const struct insn *i, u8 keep, bool fuse)
{
	unsigned h = i->op >> 6 & 15;
	int d = hr(i->op & 7), s = hr(i->op >> 3 & 7);
	u16 *skip;

	fl.how = F_NZ;
	fl.d = d;
	switch (h) {
	case 0x0: E(AND(s, d)); break;
	case 0x1: E(XOR(s, d)); break;
	case 0x2: case 0x3: case 0x4: case 0x7:
		if (i->live & FC)
			return false;	/* by 0 it stays as it was */
		if (h == 7) {
			/* right by n, or'd with left by 32 - n */
			E(EXTUB(s, 0));
			E(ANDI(31));
			E(MOV(d, 1));
			E(MOV(0, 2));
			E(NEG(0, 0));
			E(ADDI(32, 0));
			E(TST(2, 2));
			skip = out;
			E(BT);
			E(SHLD(0, 1));
			E(NEG(2, 2));
			E(SHLD(2, d));
			E(OR(1, d));
			point(skip, out, true);
			break;
		}
		E(EXTUB(s, 0));
		E(MOVI(32, 1));
		E(CMPHS(1, 0));
		if (h == 4) {
			skip = out;
			E(BF);
			E(MOVI(31, 0));
			point(skip, out, true);
			E(NEG(0, 0));
			E(SHAD(0, d));
			break;
		}
		if (h == 3)
			E(NEG(0, 0));
		E(SHLD(0, d));
		skip = out;
		E(BF);
		E(MOVI(0, d));
		point(skip, out, true);
		break;
	case 0x5:
		if (keep & FV)
			return false;
		E(LDLD(AT_C, R_G, 0));
		E(SHLR(0));
		E(ADDC(s, d));
		if (keep & FC)
			keep_t(AT_C, false);
		break;
	case 0x6:
		if (keep & FV)
			return false;
		E(LDLD(AT_C, R_G, 0));
		E(TST(0, 0));
		E(SUBC(s, d));
		if (keep & FC)
			keep_t(AT_C, true);
		break;
	case 0x8:
		fl.how = F_TST;
		fl.a = d;
		fl.b = s;
		fl.d = -1;
		if (keep & NZ) {
			E(MOV(d, 0));
			E(AND(s, 0));
			E(STLD(0, AT_NZ, R_G));
		}
		return true;
	case 0x9:
		if (keep & (FC | FV)) {
			E(MOVI(0, 1));
			keep_sum(1, s, true, keep, true);
		}
		E(NEG(s, d));
		fl.how = F_SUB;
		break;
	case 0xa: case 0xb:
		fl.how = h == 10 ? F_SUB : F_ADD;
		fl.a = d;
		fl.b = s;
		fl.d = -1;
		if (!fuse)
			keep_sum(d, s, h == 10, keep, false);
		return true;
	case 0xc: E(OR(s, d)); break;
	case 0xd: E(MULL(s, d)); E(STSMACL(d)); break;
	case 0xe: E(NOT(s, 0)); E(AND(0, d)); break;
	case 0xf: E(NOT(s, d)); break;
	}
	if (keep & NZ)
		E(STLD(d, AT_NZ, R_G));
	return true;
}

/* d = a + or - b, b being a register or (b < 0) the constant k */
static void sum(const struct insn *i, int d, int a, int b, u32 k, bool sub, u8 keep, bool fuse)
{
	fl.how = sub ? F_SUB : F_ADD;
	fl.a = a;
	fl.b = b;
	fl.k = k;
	fl.d = d;
	if (fuse) {
		if (i->sets && !can_test(i, i[1].cc, 0, false)) {
			fl.d = -1;
			settle(i, true);
			fl.d = d;
		}
	} else if (keep & (FC | FV)) {
		if (b < 0)
			imm(k, 1);
		keep_sum(a, b < 0 ? 1 : b, sub, keep, true);
	}
	if (b < 0) {
		if (d != a)
			E(MOV(a, d));
		add_imm(sub ? -k : k, d);
	} else if (!sub) {
		if (d == a) {
			E(ADD(b, d));
		} else if (d == b) {
			E(ADD(a, d));
		} else {
			E(MOV(a, d));
			E(ADD(b, d));
		}
	} else if (d == a) {
		E(SUB(b, d));
	} else if (d == b) {
		E(NEG(b, d));
		E(ADD(a, d));
	} else {
		E(MOV(a, d));
		E(SUB(b, d));
	}
	if (keep & NZ)
		E(STLD(d, AT_NZ, R_G));
}

/* Same instruction, same memory, nearly always: guess which it is from what the registers held when this was
 * compiled, for a shorter way there. If it is wrong that way leads on to the full one. */
static void track(const struct insn *i)
{
	u8 from = 0;

	for (unsigned r = 0; r < 15; r++)
		if (i->reads >> r & 1 && area[r] > from)
			from = area[r];
	for (unsigned r = 0; r < 15; r++) {
		if (known >> r & 1)
			area[r] = value[r] >> 24;
		else if (i->writes >> r & 1 && !i->memory)
			area[r] = from;
		else if (i->writes >> r & 1 && i->memory == 1 && !(i->reads >> r & 1 && i->writes & (i->writes - 1)))
			area[r] = 0;		/* loaded, and not the pointer moving on */
		if (area[r] > 9)
			area[r] = 0;
	}
}

static int near(int fn, unsigned rb, int rx)
{
	static const u8 which[10] = { [2] = EWRAM + 1, [3] = IWRAM + 1, [6] = VRAM + 1, [8] = ROM + 1, [9] = ROM + 1 };
	unsigned a = rb < 15 ? which[area[rb]] : 0;
	int n;

	if (!a && rx >= 0 && rx < 15)
		a = which[area[rx]];
	n = RT_NEAR + (fn - RT_R32) * AREAS + a - 1;
	return a && rt[n] ? n : fn;
}

/* how: as in Thumb's register-offset forms. rb and rx make the address */
static void access(unsigned how, u32 pc, unsigned rb, int rx)
{
	static const u8 fn[8] = { RT_W32, RT_W16, RT_W8, RT_R8, RT_R32, RT_R16, RT_R8, RT_R16S };

	call(near(fn[how], rb, rx));
	if (how >= 3)
		loads[nloads++] = (at(out) - at(jit_arena)) / 2 << 8 | (pc - ins[0].pc) / 2;
}

/* A load whose address we know: ROM gives a constant, RAM a plain load */
static bool load_fixed(unsigned how, unsigned rd, u32 a)
{
	static const u8 size[8] = { 4, 2, 1, 1, 4, 2, 1, 2 };
	int d = in_host(rd) ? hr(rd) : 0;
	u32 v;

	if (a & (size[how] - 1))
		return false;
	known &= ~(1u << rd);
	if ((a >> 24 >= 8 && a >> 24 < (rom.save_type == SAVE_EEPROM ? 13 : 14) && (a & 0x1ffffff) < rom.size) ||
	    (g.booting && a < 0x4000)) {
		v = size[how] == 4 ? rd32(a) : size[how] == 2 ? rd16(a) : rd8(a);
		if (how == 3)
			v = (s8)v;
		if (how == 7)
			v = (s16)v;
		imm(v, d);
		set_known(rd, v);
	} else if (ram_at(a)) {
		lit(at(ram_at(a)), 1);
		E(size[how] == 4 ? LDL(1, d) : size[how] == 2 ? LDW(1, d) : LDB(1, d));
		if (how == 5)
			E(EXTUW(d, d));
		if (how == 6)
			E(EXTUB(d, d));
	} else {
		return false;
	}
	if (!d)
		put(0, rd);
	return true;
}

/* rx < 0: the offset is a constant */
static void transfer(unsigned how, unsigned rd, unsigned rb, int rx, u32 off, u32 pc)
{
	bool fixed = (rb == 15 || (known >> rb & 1)) && (rx < 0 || (known >> rx & 1));
	u32 a = (rb == 15 ? (pc + 4) & ~3u : value[rb]) + (rx < 0 ? off : value[rx & 15]);
	int d = hr(rd);

	if (how >= 3 && fixed && load_fixed(how, rd, a))
		return;
	if (pend > 128)
		flush();
	if (fixed) {
		imm(a, 1);
	} else {
		E(MOV(hr(rb), 1));
		if (rx >= 0)
			E(ADD(hr(rx), 1));
		else
			add_imm(off, 1);
	}
	if (how < 3)
		E(MOV(d, 3));
	access(how, pc, rb, rx);
	if (how == 3)
		E(EXTSB(0, d));
	else if (how == 7)
		E(EXTSW(0, d));
	else if (how > 3)
		E(MOV(0, d));
	if (how >= 3)
		known &= ~(1u << rd);
}

/* Several at once. The address is checked once; then one instruction each. */
static bool multiple(const struct insn *i, unsigned rb, u32 list, bool load, bool down)
{
	unsigned n = __builtin_popcount(list), k = 0, slow;

	bool late = !load && !down && (list >> rb & 1) && !(list & ((1u << rb) - 1));	/* stored first: its old value */

	if (!list)
		return false;
	if (pend > 128)
		flush();
	E(MOV(hr(rb), 1));
	if (down)
		E(ADDI(-4 * n, 1));
	E(MOVI(4 * n, 3));
	call(load ? RT_RANGER : RT_RANGEW);
	slow = nstubs;
	unless(true, list >> 15 ? S_LEAVE : S_STEP, i->pc | thumb);
	if (load) {
		for (unsigned r = 0; r < 8; r++)
			if (list >> r & 1)
				E(LDLD(k++, 1, hr(r)));
		if (!(list >> rb & 1))
			E(ADDI(4 * n, hr(rb)));
		if (list >> 15) {
			E(LDLD(k, 1, 0));
			E(ORI(1));
			E(MOV(0, 1));
			call(RT_DISPATCH);
		}
	} else {
		if (!late)
			E(ADDI(down ? -4 * n : 4 * n, hr(rb)));
		for (unsigned r = 0; r < 8; r++)
			if (list >> r & 1)
				E(STLD(hr(r), k++, 1));
		if (list >> 14) {
			E(LDLD(AT_LR, R_G, 0));
			E(STLD(0, k, 1));
		}
		if (late)
			E(ADDI(4 * n, hr(rb)));
	}
	stubs[slow].back = out;
	return true;
}

/* Does going round again from the block's start do anything but wait? */
static s32 waits(unsigned n)
{
	u32 written = 0, wrote = 0, needs = 0;
	s32 cost = jump_cost(ins[0].pc | 1);

	if (!thumb || ins[n].target != ins[0].pc || n > 8 || ins[n].target_live)
		return 0;
	for (unsigned k = 0; k < n; k++)
		written |= ins[k].writes;
	for (unsigned k = 0; k <= n; k++) {
		const struct insn *i = &ins[k];
		unsigned kind = i->op >> 11;

		if (i->memory > 1 || (k < n && i->kind != OP))
			return 0;
		needs |= i->reads & ~wrote;
		wrote |= i->writes;
		cost += g.cost_s[1][i->pc >> 24 & 15] + i->extra;
		if (i->memory && kind != 9) {	/* a timer moves by itself */
			unsigned r = kind == 0x13 ? 13 : i->op >> 3 & 7;
			u32 a = known >> r & 1 ? value[r] : g.r[r];

			if (a >> 24 == 4 && (a & 0xffff) + 0x40 >= 0x100 && (a & 0xffff) < 0x110)
				return 0;
		}
	}
	return needs & written ? 0 : cost;
}

static void one(unsigned n)
{
	const struct insn *i = &ins[n];
	u32 op = i->op, pc = i->pc, k;
	unsigned rd = op & 7, rs = op >> 3 & 7, r8 = op >> 8 & 7;
	u8 keep = i->fuse ? 0 : i->live & i->sets;
	bool taken_if;
	u16 *over;
	int s;

	pend += i->extra;
	switch (op >> 11) {
	case 0x00: case 0x01: case 0x02:
		fl.how = F_NZ;
		shift_imm(i, keep);
		if (keep & NZ)
			E(STLD(hr(rd), AT_NZ, R_G));
		break;
	case 0x03:
		k = op >> 6 & 7;
		sum(i, hr(rd), hr(rs), op >> 10 & 1 ? -1 : hr(k), k, op >> 9 & 1, keep, i->fuse);
		break;
	case 0x04:
		imm(op & 0xff, hr(r8));
		if (keep & NZ)
			E(STLD(hr(r8), AT_NZ, R_G));
		fl.how = F_NZ;
		fl.d = hr(r8);
		known &= ~i->writes;
		set_known(r8, op & 0xff);
		return;
	case 0x05:
		fl.how = F_SUB;
		fl.a = hr(r8);
		fl.b = fl.d = -1;
		fl.k = op & 0xff;
		if (keep) {
			imm(op & 0xff, 1);
			keep_sum(hr(r8), 1, true, keep, false);
		}
		break;
	case 0x06: case 0x07:
		sum(i, hr(r8), hr(r8), -1, op & 0xff, op >> 11 & 1, keep, i->fuse);
		break;
	case 0x08:
		if (!(op >> 10 & 1)) {
			if (!alu(i, keep, i->fuse))
				step(i);
			break;
		}
		rd |= op >> 4 & 8;
		rs = op >> 3 & 15;
		s = get(rs, 1, pc);
		switch (op >> 8 & 3) {
		case 0:
			if (rd == 15) {
				if (s != 1)
					E(MOV(s, 1));
				imm(pc + 4, 0);
				E(ADD(1, 0));
				E(ORI(1));
				E(MOV(0, 1));
				call(RT_DISPATCH);
			} else if (rd < 8 || rd == 13) {
				E(ADD(s, hr(rd)));
			} else {
				E(LDLD(rd - 8, R_G, 0));
				E(ADD(s, 0));
				put(0, rd);
			}
			break;
		case 1:
			fl.how = F_SUB;
			fl.a = get(rd, 2, pc);
			fl.b = s;
			fl.d = -1;
			settle(i, i->fuse);
			if (keep)
				keep_sum(fl.a, s, true, keep, false);
			break;
		case 2:
			if (rd == 15) {
				E(MOV(s, 0));
				E(ORI(1));
				E(MOV(0, 1));
				call(RT_DISPATCH);
			} else {
				put(s, rd);
				if (known >> rs & 1) {
					set_known(rd, value[rs]);
					return;
				}
			}
			break;
		case 3:
			if (s != 1)
				E(MOV(s, 1));
			call(RT_DISPATCH);
			break;
		}
		break;
	case 0x09: transfer(4, r8, 15, -1, (op & 0xff) * 4, pc); return;
	case 0x0a: case 0x0b:
		transfer(op >> 9 & 7, rd, rs, op >> 6 & 7, 0, pc);
		return;
	case 0x0c: transfer(0, rd, rs, -1, (op >> 6 & 31) * 4, pc); return;
	case 0x0d: transfer(4, rd, rs, -1, (op >> 6 & 31) * 4, pc); return;
	case 0x0e: transfer(2, rd, rs, -1, op >> 6 & 31, pc); return;
	case 0x0f: transfer(6, rd, rs, -1, op >> 6 & 31, pc); return;
	case 0x10: transfer(1, rd, rs, -1, (op >> 6 & 31) * 2, pc); return;
	case 0x11: transfer(5, rd, rs, -1, (op >> 6 & 31) * 2, pc); return;
	case 0x12: transfer(0, r8, 13, -1, (op & 0xff) * 4, pc); return;
	case 0x13: transfer(4, r8, 13, -1, (op & 0xff) * 4, pc); return;
	case 0x14:
		k = ((pc + 4) & ~3u) + (op & 0xff) * 4;
		imm(k, hr(r8));
		set_known(r8, k);
		return;
	case 0x15:
		E(MOV(hr(13), hr(r8)));
		add_imm((op & 0xff) * 4, hr(r8));
		break;
	case 0x16: case 0x17:
		if ((op & 0xff00) == 0xb000) {
			add_imm(op & 0x80 ? -(op & 0x7f) * 4 : (op & 0x7f) * 4, hr(13));
			break;
		}
		if (i->kind == STEPX)
			goto leave;
		k = (op & 0xff) | (op >> 8 & 1) << (op >> 11 & 1 ? 15 : 14);
		if (!multiple(i, 13, k, op >> 11 & 1, !(op >> 11 & 1)))
			goto leave;
		break;
	case 0x18: case 0x19:
		if (i->kind == STEPX)
			goto leave;
		if (!multiple(i, r8, op & 0xff, op >> 11 & 1, false))
			step(i);
		break;
	case 0x1a: case 0x1b: {
		s32 before, idle;

		if (i->kind == STEPX)
			goto leave;
		taken_if = i->fuse ? test(i->cc) : test_kept(i->cc);
		over = out;
		E(taken_if ? BF : BT);
		before = pend;
		idle = waits(n);
		go(i->target | 1, i->target <= pc, jump_cost(i->target | 1), idle);
		pend = before;
		point(over, out, true);
		return;
	}
	case 0x1c: go(i->target | 1, i->target <= pc, jump_cost(i->target | 1), waits(n)); return;
	case 0x1e:
		if (i->kind != BL) {
			k = pc + 4 + ((s32)(op << 21) >> 9);
			imm(k, 0);
			put(0, 14);
			break;
		}
		pend += g.cost_s[1][(pc + 2) >> 24 & 15];
		lit(pc + 5, 0);
		put(0, 14);
		go(i->target | 1, i->target <= pc + 2, jump_cost(i->target | 1), 0);
		return;
	default:
	leave:
		if (op >> 8 == 0xdf && stays(op & 0xff)) {
			swi(pc | 1, (pc + 2) | 1);
			return;
		}
		if (pend > 128)
			flush();
		lit(pc | 1, 1);
		call(RT_STEPX);
		return;
	}
	known &= ~i->writes;
}

/* ---- ARM ---- */

/* For a conditional one, fuse is about the flags it reads */
static bool fused(const struct insn *i) { return i->fuse && i->sets && !i->cond; }

static void ror_by(u32 n, int s, int d)	/* 1 to 31; uses r0 and r1 */
{
	if (n == 16) {
		E(SWAPW(s, d));
		return;
	}
	E(MOV(s, 1));
	if (d != s)
		E(MOV(s, d));
	shift(0, 32 - n, 1);
	shift(1, n, d);
	E(OR(1, d));
}

/* C of a shift by register rs, unless that is 0; uses r0 to r2 */
static void carry_out(unsigned rs, unsigned type, int x)
{
	u16 *none, *fits;

	E(EXTUB(get(rs, 1, 0), 1));
	E(TST(1, 1));
	none = out;
	E(BT);
	E(MOV(x, 2));
	if (type == 3) {
		E(ADDI(-1, 1));
		E(MOVI(31, 0));
		E(AND(0, 1));
	} else {
		E(MOVI(32, 0));
		E(CMPHI(0, 1));
		fits = out;
		E(BF);
		E(type == 2 ? MOVI(32, 1) : MOVI(0, 2));
		point(fits, out, true);
		E(ADDI(-1, 1));
	}
	if (type)
		E(NEG(1, 1));
	E(type == 2 ? SHAD(1, 2) : SHLD(1, 2));
	E(type ? SHLR(2) : SHLL(2));
	E(MOVT(0));
	E(STLD(0, AT_C, R_G));
	point(none, out, true);
}

/* The flexible second operand: returns its register, x if it had to be made, or -1 and *k.
 * Uses r0 and r1. carry: keep the shifter's. */
static int operand(const struct insn *i, int x, u32 *k, bool carry)
{
	u32 op = i->op, rot = (op >> 8 & 15) * 2, n = op >> 7 & 31, bit;
	unsigned type = op >> 5 & 3, rm = op & 15;
	u16 *skip;
	int s;

	if ((op >> 25 & 7) == 1) {
		*k = ror(op & 0xff, rot);
		if (carry && rot) {
			E(MOVI(*k >> 31, 0));
			E(STLD(0, AT_C, R_G));
		}
		return -1;
	}
	s = get(rm, x, i->pc + 4);
	if ((op >> 25 & 7) == 0 && (op >> 4 & 1)) {	/* by a register */
		if (s != x)
			E(MOV(s, x));
		if (carry)
			carry_out(op >> 8 & 15, type, x);
		s = get(op >> 8 & 15, 1, 0);
		E(EXTUB(s, 0));
		if (type == 3) {
			E(ANDI(31));
			E(NEG(0, 0));
			E(MOV(x, 1));
			E(SHLD(0, x));		/* by 0 leaves it, and or'd with itself */
			E(ADDI(32, 0));
			E(MOVI(31, 2));		/* 32 would shift by 0, which is right too */
			E(AND(2, 0));
			E(SHLD(0, 1));
			E(OR(1, x));
			return x;
		}
		E(MOVI(32, 1));
		E(CMPHS(1, 0));
		skip = out;
		E(BF);
		E(type == 2 ? MOVI(31, 0) : MOVI(0, x));
		point(skip, out, true);
		if (type)
			E(NEG(0, 0));
		E(type == 2 ? SHAD(0, x) : SHLD(0, x));
		return x;
	}
	if (!n && !type)
		return s;
	if (!n && type == 3) {	/* RRX */
		E(LDLD(AT_C, R_G, 0));
		if (s != x)
			E(MOV(s, x));
		E(SHLR(0));
		E(ROTCR(x));
		if (carry) {
			E(MOVT(0));
			E(STLD(0, AT_C, R_G));
		}
		return x;
	}
	if (!n)
		n = 32;
	if (carry) {
		bit = type ? n - 1 : 32 - n;
		E(MOV(s, 1));
		if (bit)
			shift(1, bit, 1);
		E(MOV(1, 0));
		E(ANDI(1));
		E(STLD(0, AT_C, R_G));
	}
	if (type == 3) {
		ror_by(n, s, x);
	} else if (n == 32 && type == 1) {
		E(MOVI(0, x));
	} else {
		if (s != x)
			E(MOV(s, x));
		shift(type, n == 32 ? 31 : n, x);
	}
	return x;
}

/* d = d or a, op, b for the ones where order doesn't matter */
static void either(u32 (*op)(int, int), int d, int a, int b)
{
	if (d == b) {
		E(op(a, d));
		return;
	}
	if (d != a)
		E(MOV(a, d));
	E(op(b, d));
}
static u32 op_and(int m, int n) { return AND(m, n); }
static u32 op_or(int m, int n) { return OR(m, n); }
static u32 op_xor(int m, int n) { return XOR(m, n); }
static u32 op_addc(int m, int n) { return ADDC(m, n); }

/* The game's new pc is in r1 */
static void arm_leave(void)
{
	E(MOVI(-4, 0));
	E(AND(0, 1));
	call(RT_DISPATCH);
}

/* V of an add or subtract with carry, from the signs. N and Z are set after it, so their place is free. */
static void before_v(int a, int b)
{
	E(STLD(a, AT_NZ, R_G));
	E(MOV(a, 0));
	E(XOR(b, 0));
	E(STLD(0, AT_V, R_G));
}
static void after_v(int d, bool sub)	/* uses r0 and r2 */
{
	E(LDLD(AT_NZ, R_G, 0));
	E(LDLD(AT_V, R_G, 2));
	E(XOR(d, 0));
	if (!sub)
		E(NOT(2, 2));
	E(AND(2, 0));
	E(SHLL(0));
	keep_t(AT_V, false);
}

static bool arm_alu(const struct insn *i, u8 keep)
{
	u32 op = i->op, k = 0;
	unsigned code = op >> 21 & 15, rn = op >> 16 & 15, rd = op >> 12 & 15;
	bool logical = 0xf303 >> code & 1, by_reg = !(op >> 25 & 1) && (op >> 4 & 1), result = code < 8 || code > 11;
	int d = in_host(rd) ? hr(rd) : 1, a = -1, b;

	if (by_reg && (i->reads >> 15 & 1))
		return false;
	fl.d = -1;
	/* a shift by a register only may set C, so it isn't in sets */
	b = operand(i, 3, &k, logical && i->sets && (by_reg ? i->live & FC : keep & FC));
	if (code != 13 && code != 15) {
		if (b < 0 && !i->sets && (code == 2 || code == 4) && (rn == 15 || (known >> rn & 1)) && rd != 15) {
			k = (rn == 15 ? i->pc + 8 : value[rn]) + (code == 2 ? -k : k);
			imm(k, d);
			put(d, rd);
			set_known(rd, k);
			return true;
		}
		a = get(rn, 2, i->pc + 4);
	}
	if (b < 0 && code != 2 && code != 4 && code != 10 && code != 11 && code != 13 && code != 15)
		imm(code == 14 ? ~k : k, b = 3);
	else if (b < 0 && code == 11)
		imm(k, b = 3);
	switch (code) {
	case 0x0: either(op_and, d, a, b); break;
	case 0x1: either(op_xor, d, a, b); break;
	case 0x2: sum(i, d, a, b, k, true, keep, fused(i)); break;
	case 0x3: sum(i, d, b, a, 0, true, keep, fused(i)); break;
	case 0x4: sum(i, d, a, b, k, false, keep, fused(i)); break;
	case 0x5:
		if (keep & FV)
			before_v(a, b);
		E(LDLD(AT_C, R_G, 0));
		E(SHLR(0));
		either(op_addc, d, a, b);
		if (keep & FC)
			keep_t(AT_C, false);
		if (keep & FV)
			after_v(d, false);
		break;
	case 0x6: case 0x7:
		if (code == 7) {
			int t = a;

			a = b;
			b = t;
		}
		if (keep & FV)
			before_v(a, b);
		E(LDLD(AT_C, R_G, 0));
		E(TST(0, 0));
		if (d == b && d != a) {
			E(MOV(b, 0));
			b = 0;
		}
		if (d != a)
			E(MOV(a, d));
		E(SUBC(b, d));
		if (keep & FC)
			keep_t(AT_C, true);
		if (keep & FV)
			after_v(d, true);
		break;
	case 0x8:
		fl.how = F_TST;
		fl.a = a;
		fl.b = b;
		settle(i, fused(i));
		if (keep & NZ) {
			E(MOV(a, 0));
			E(AND(b, 0));
			E(STLD(0, AT_NZ, R_G));
		}
		return true;
	case 0x9:
		E(MOV(a, 0));
		E(XOR(b, 0));
		fl.how = F_NZ;
		fl.d = 0;
		settle(i, fused(i));
		if (keep & NZ)
			E(STLD(0, AT_NZ, R_G));
		return true;
	case 0xa: case 0xb:
		fl.how = code == 10 ? F_SUB : F_ADD;
		fl.a = a;
		fl.b = b;
		fl.k = k;
		settle(i, fused(i));
		if (keep) {
			if (b < 0)
				imm(k, b = 1);
			keep_sum(a, b, code == 10, keep, false);
		}
		return true;
	case 0xc: either(op_or, d, a, b); break;
	case 0xd: case 0xf:
		if (b < 0) {
			if (code == 15)
				k = ~k;
			imm(k, d);
		} else if (code == 15) {
			E(NOT(b, d));
		} else if (d != b) {
			E(MOV(b, d));
		}
		break;
	case 0xe:
		if (op >> 25 & 1) {	/* inverted already */
			either(op_and, d, a, b);
		} else {
			E(NOT(b, 0));
			either(op_and, d, a, 0);
		}
		break;
	}
	if (result && rd == 15) {
		arm_leave();
		return true;
	}
	if (rd > 7 && rd != 13)
		put(d, rd);
	if ((code == 13 || code == 15) && b < 0)
		set_known(rd, k);
	if (i->sets && i->how == F_NZ) {
		fl.how = F_NZ;
		fl.d = d;
		settle(i, fused(i));
		if (keep & NZ)
			E(STLD(d, AT_NZ, R_G));
	}
	return true;
}

static bool arm_multiply(const struct insn *i, u8 keep)
{
	u32 op = i->op;
	unsigned rd = op >> 16 & 15, rn = op >> 12 & 15;
	int m, s, d, lo, hi;

	if ((i->reads | i->writes) >> 15 & 1)
		return false;
	m = get(op & 15, 1, 0);
	s = get(op >> 8 & 15, 2, 0);
	if (op >> 23 & 1) {
		E(op >> 22 & 1 ? DMULS(s, m) : DMULU(s, m));
		E(STSMACL(1));
		E(STSMACH(2));
		if (op >> 21 & 1) {
			lo = get(rn, 0, 0);
			E(CLRT);
			E(ADDC(lo, 1));
			hi = get(rd, 0, 0);
			E(ADDC(hi, 2));
		}
		if (keep & NZ) {	/* the top half, but not 0 if the bottom isn't */
			E(TST(1, 1));
			E(MOVT(0));
			E(XORI(1));
			E(OR(2, 0));
			E(STLD(0, AT_NZ, R_G));
		}
		put(1, rn);
		put(2, rd);
		return true;
	}
	d = in_host(rd) ? hr(rd) : 1;
	E(MULL(s, m));
	if (op >> 21 & 1) {
		lo = get(rn, 2, 0);
		if (d == lo) {
			E(STSMACL(0));
			E(ADD(0, d));
		} else {
			E(STSMACL(d));
			E(ADD(lo, d));
		}
	} else {
		E(STSMACL(d));
	}
	if (d == 1)
		put(1, rd);
	fl.how = F_NZ;
	fl.d = d;
	settle(i, fused(i));
	if (keep & NZ)
		E(STLD(d, AT_NZ, R_G));
	return true;
}

static bool arm_transfer(const struct insn *i)
{
	u32 op = i->op, k = 0;
	unsigned rn = op >> 16 & 15, rd = op >> 12 & 15, how;
	bool load = op >> 20 & 1, up = op >> 23 & 1, pre = op >> 24 & 1, wback = !pre || (op >> 21 & 1);
	int off = -1, b;

	if ((op >> 25 & 7) == 0) {
		static const u8 kinds[4] = { 4, 5, 3, 7 };

		if (op >> 22 & 1)
			k = (op >> 4 & 0xf0) | (op & 15);
		else
			off = 0;
		how = load ? kinds[op >> 5 & 3] : 1;
	} else {
		if (op >> 25 & 1)
			off = 0;
		else
			k = op & 0xfff;
		how = op >> 22 & 1 ? (load ? 6 : 2) : (load ? 4 : 0);
	}
	if ((!load && rd == 15) || (rn == 15 && wback))
		return false;
	if (off < 0) {
		if (!up)
			k = -k;
		if (load && !wback && rd != 15 && (rn == 15 || (known >> rn & 1)) &&
		    load_fixed(how, rd, (rn == 15 ? i->pc + 8 : value[rn]) + k))
			return true;
	} else if ((op >> 25 & 7) == 0) {
		off = get(op & 15, 2, i->pc + 4);
	} else {
		off = operand(i, 2, &k, false);
	}
	if (pend > 128) {	/* not in the call: r2 is taken */
		E(MOVI(127, 0));
		while (pend > 128) {
			E(SUB(0, R_LEFT));
			pend -= 127;
		}
	}
	if (!load) {
		b = get(rd, 3, 0);
		if (b != 3)
			E(MOV(b, 3));
	}
	b = get(rn, 1, i->pc + 4);
	if (b != 1)
		E(MOV(b, 1));
	if (pre) {
		if (off < 0)
			add_imm(k, 1);
		else
			E(up ? ADD(off, 1) : SUB(off, 1));
		if (wback)
			put(1, rn);
	} else {
		int n = in_host(rn) ? hr(rn) : 0;

		if (!n)
			E(MOV(1, 0));
		if (off < 0)
			add_imm(k, n);
		else
			E(up ? ADD(off, n) : SUB(off, n));
		if (!n)
			put(0, rn);
	}
	access(how, i->pc, rn, off < 0 ? -1 : (int)(op & 15));
	if (!load)
		return true;
	if (rd == 15) {
		E(MOV(0, 1));
		arm_leave();
		return true;
	}
	b = in_host(rd) ? hr(rd) : 0;
	if (how == 3)
		E(EXTSB(0, b));
	else if (how == 7)
		E(EXTSW(0, b));
	else if (b)
		E(MOV(0, b));
	if (!b)
		put(0, rd);
	return true;
}

static bool arm_swap(const struct insn *i)
{
	u32 op = i->op;
	unsigned rn = op >> 16 & 15, rd = op >> 12 & 15, rm = op & 15;
	int s;

	if (rn == 15 || rd == 15 || rm == 15)
		return false;
	if (pend > 128)
		flush();
	s = get(rn, 1, 0);
	if (s != 1)
		E(MOV(s, 1));
	access(op >> 22 & 1 ? 6 : 4, i->pc, rn, -1);
	E(STLM(0, R_HOST));
	s = get(rn, 1, 0);
	if (s != 1)
		E(MOV(s, 1));
	s = get(rm, 3, 0);
	if (s != 3)
		E(MOV(s, 3));
	access(op >> 22 & 1 ? 2 : 0, i->pc, rn, -1);
	E(LDLP(R_HOST, 0));
	put(0, rd);
	return true;
}

/* Back from an interrupt: SUBS PC, r, #n and MOVS PC, r */
static bool returns(const struct insn *i)
{
	u32 op = i->op;

	return i->cc < 15 && ((op & 0x0ff0f000) == 0x0250f000 || (op & 0x0ff0fff0) == 0x01b0f000);
}

static void arm_return(const struct insn *i)
{
	u32 op = i->op;
	int s = get(op >> 25 & 1 ? op >> 16 & 15 : op & 15, 3, i->pc + 4);

	if (s != 3)
		E(MOV(s, 3));
	if (op >> 25 & 1)
		add_imm(-ror(op & 0xff, (op >> 8 & 15) * 2), 3);
	E(MOVI(0, 1));
	call(RT_PSR);
	E(MOV(0, 1));
	call(RT_DISPATCH);
}

static void step_base(unsigned rn, int by)	/* may use r0 and r2 */
{
	if (in_host(rn)) {
		add_imm(by, hr(rn));
	} else {
		E(LDLD(rn - 8, R_G, 0));
		add_imm(by, 0);
		put(0, rn);
	}
}

/* MRS and MSR. Afterwards, if it was CPSR, events get their chance: see arm_one */
static bool arm_psr(const struct insn *i)
{
	u32 op = i->op;
	unsigned rd = op >> 12 & 15;
	int s;

	if (!(op >> 21 & 1)) {
		if (rd == 15)
			return false;
	} else if (op >> 25 & 1) {
		imm(ror(op & 0xff, (op >> 8 & 15) * 2), 3);
	} else {
		s = get(op & 15, 3, i->pc + 4);
		if (s != 3)
			E(MOV(s, 3));
	}
	if (pend > 128)
		flush();
	lit(op, 1);
	call(RT_PSR);
	if (!(op >> 21 & 1))
		put(0, rd);
	return true;
}

static bool arm_multiple(const struct insn *i)
{
	u32 op = i->op, list = op & 0xffff;
	unsigned rn = op >> 16 & 15, n = __builtin_popcount(list), k = 0, slow;
	bool load = op >> 20 & 1, up = op >> 23 & 1, pre = op >> 24 & 1, wback = op >> 21 & 1;
	bool late = !load && wback && (list >> rn & 1) && !(list & ((1u << rn) - 1));	/* stored first: its old value */
	int b, low = up ? (pre ? 4 : 0) : -4 * (int)n + (pre ? 0 : 4), step_by = up ? 4 * n : -4 * n;

	if (rn == 15)
		return false;
	if (pend > 128)
		flush();
	b = get(rn, 1, 0);
	if (b != 1)
		E(MOV(b, 1));
	if (low)
		add_imm(low, 1);
	E(MOVI(4 * n, 3));
	call(load ? RT_RANGER : RT_RANGEW);
	slow = nstubs;
	unless(true, load && list >> 15 ? S_LEAVE : S_STEP, i->pc);
	if (wback && !late && !(load && (list >> rn & 1)))
		step_base(rn, step_by);
	for (unsigned r = 0; r < 15; r++) {
		if (!(list >> r & 1))
			continue;
		if (load && in_host(r)) {
			E(LDLD(k, 1, hr(r)));
		} else if (load) {
			E(LDLD(k, 1, 0));
			put(0, r);
		} else {
			b = get(r, 0, 0);
			E(STLD(b, k, 1));
		}
		k++;
	}
	if (load && list >> 15) {
		E(LDLD(k, 1, 1));
		arm_leave();
	} else if (list >> 15) {
		imm(i->pc + 12, 0);
		E(STLD(0, k, 1));
	}
	if (late)
		step_base(rn, step_by);
	stubs[slow].back = out;
	return true;
}

static struct { u16 *from; s32 pend; u32 writes; } skip;

static void arm_one(unsigned n)
{
	const struct insn *i = &ins[n];
	u32 op = i->op, pc = i->pc;
	u8 keep = fused(i) ? 0 : i->live & i->sets;
	bool done = true, left = i->kind != OP, yes;
	typeof(fl) before = fl;

	if (i->cond && !i->follows) {
		yes = i->fuse ? test(i->cc) : test_kept(i->cc);
		skip.from = out;
		skip.pend = pend;
		skip.writes = 0;
		E(yes ? BF : BT);
	} else if (i->cond) {
		skip.pend += g.cost_s[0][pc >> 24 & 15];
	}
	pend += i->extra;
	learned = 0;
	if (CONTROL(op)) {
		imm(op & 0xff, 1);
		call(RT_MODE);
		go(pc + 4, true, 0, 0);
	} else if (i->kind == STEPX && (op & 0x0d900000) == 0x01000000 && i->cc < 15 && (op & 0x02000090) != 0x90) {
		arm_psr(i);
		go(pc + 4, true, 0, 0);
	} else if (i->kind == STEPX && returns(i)) {
		arm_return(i);
	} else if (i->kind == STEPX && i->cc < 15 && (op & 0x0f000000) == 0x0f000000 && stays(op >> 16 & 0xff)) {
		swi(pc, pc + 4);
	} else if (i->kind == STEPX) {
		if (pend > 128)
			flush();
		lit(pc, 1);
		call(RT_STEPX);
	} else if ((op >> 25 & 7) == 5) {
		if (op >> 24 & 1) {
			lit(pc + 4, 0);
			put(0, 14);
		}
		go(i->target, i->target <= pc, jump_cost(i->target), 0);
	} else if ((op & 0x0ffffff0) == 0x012fff10) {
		int s = get(op & 15, 1, pc + 4);

		if (s != 1)
			E(MOV(s, 1));
		call(RT_DISPATCH);
	} else if ((op >> 25 & 7) == 4) {
		done = arm_multiple(i);
	} else if ((op >> 25 & 7) >= 2) {
		done = arm_transfer(i);
	} else if (!(op >> 25 & 1) && (op & 0x90) == 0x90) {
		done = op & 0x60 ? arm_transfer(i) : op >> 24 & 1 ? arm_swap(i) : arm_multiply(i, keep);
	} else if ((op & 0x01900000) == 0x01000000) {
		done = arm_psr(i);
	} else {
		done = arm_alu(i, keep);
	}
	if (!done) {
		if (left) {
			if (pend > 128)
				flush();
			lit(pc, 1);
			call(RT_STEPX);
		} else {
			step(i);
		}
	}
	known &= ~(i->writes & ~learned);
	if (!fused(i))
		fl = before;	/* someone may still want the last one's */
	if (!i->cond)
		return;
	skip.writes |= i->writes;
	if (n + 1 < count && ins[n + 1].follows)
		return;
	if (!left && pend != skip.pend)
		add_imm(skip.pend - pend, R_LEFT);
	pend = skip.pend;
	point(skip.from, out, true);
	known &= ~skip.writes;
}

static void finish(void)
{
	u32 s;

	for (unsigned k = 0; k < nstubs; k++) {
		if (stubs[k].what == S_LINK && (at(out) & 2))
			E(NOP);
		point(stubs[k].from, out, stubs[k].shrt);
		switch (stubs[k].what) {
		case S_LINK: {
			u32 code = find(stubs[k].key);

			if (code) {
				E(MOVL_PC(1, 0));
				E(JMP(0));
			} else {
				E(MOVL_PC(1, 1));
				E(LDGBR(RT_LINK));
				E(JSR(0));
			}
			E(NOP);
			if (code)
				E(NOP);
			*(u32 *)out = code ? code : stubs[k].key;
			out += 2;
			break;
		}
		case S_EXIT: case S_LEAVE:
			lit(stubs[k].key, 1);
			E(LDGBR(stubs[k].what == S_EXIT ? RT_EXIT : RT_STEPX));
			E(JMP(0));
			E(NOP);
			break;
		case S_STEP:
			lit(stubs[k].key, 1);
			E(LDGBR(RT_STEP));
			E(JSR(0));
			E(NOP);
			E(BRA);
			point(out - 1, stubs[k].back, false);
			E(NOP);
			break;
		}
	}
	if (nlits && (at(out) & 2))
		E(NOP);
	for (unsigned k = 0; k < nlits; k++) {
		u32 *p = (u32 *)out;
		unsigned j = 0;

		while (j < k && lits[j].v != lits[k].v)
			j++;
		if (j < k) {	/* the same constant again */
			u16 *a = lits[j].at;

			p = (u32 *)((at(a) & ~3u) + 4 + (*a & 0xff) * 4);
		} else {
			*p = lits[k].v;
			out += 2;
		}
		s = (at(p) - (at(lits[k].at) & ~3u) - 4) / 4;
		if (s > 255)
			too_far = true;
		*lits[k].at |= s & 255;
	}
	nlits = 0;
}

/* Hand-written ARM code in RAM likes to write the instructions it is about to run: STR to just ahead of
 * itself (Tony Hawk's Pro Skater 2), or stores through a register got from ADD r, PC, #n (Golden Sun 2).
 * The block has to stop before those. Where does i write, if that is known? */
static struct { u16 known; u32 at[16]; } ahead;

static u32 writes_at(const struct insn *i)
{
	u32 d = i->op >> 12 & 15, n = i->op >> 16 & 15, imm = i->op & 0xff, by = i->op >> 7 & 30;

	ahead.known |= 1 << 15;
	ahead.at[15] = i->pc + 8;
	if (i->memory == 2 && ahead.known >> n & 1)
		return ahead.at[n] + ((i->op & 0x0f800000) == 0x05800000 ? i->op & 0xfff : 0);
	if (!i->memory && (i->op & 0x0fe00000) == 0x02800000 && !i->cond && ahead.known >> n & 1) {
		ahead.at[d] = ahead.at[n] + ror(imm, by);
		ahead.known |= 1 << d;
	} else {
		ahead.known &= ~i->writes;
	}
	return 0;
}

static u32 compile_up_to(u32 key, unsigned limit)
{
	u32 pc = key & ~1u, s, end, had, words = 0;
	unsigned run = 0;
	u16 *start, *base;
	bool closed = false, stores = false;
	u32 stop = ~0u;
	u8 live;

	if (out + 4096 > (u16 *)(jit_arena + ARENA) || jit_counts.blocks > TAB / 2 ||
	    nloads + MAX > sizeof(loads) / sizeof(*loads) || nrams == RAMS)
		reset();
	had = nloads;
	thumb = key & 1;
	ahead.known = 0;
	for (count = 0; count < limit; ) {
		struct insn *i = &ins[count++];

		decode(i, pc, thumb);
		pc += i->size;
		if (i->cond && count > 1 && run < 5 && i[-1].cond && i[-1].cc == i->cc && !i[-1].sets &&
		    (i[-1].kind == OP) && i->cond_only) {
			i->follows = true;
			i->uses = 0;
			run++;
		} else {
			run = 0;
		}
		if (i->kind != OP && i->kind != BCC && !i->cond)
			break;
		if (count > 1 && i->kind == BCC && i[-1].kind == BCC && (i->cc ^ i[-1].cc) == 1) {
			closed = true;	/* bne, beq: what follows may be data */
			break;
		}
		if (ram_at(pc)) {
			u32 w = thumb ? 0 : writes_at(i) & ~3u;

			if (w >= pc && w < stop)
				stop = w;
			stores |= i->memory == 2;
			if (pc >= stop || (stores && i->kind == BCC && i->target >= (key & ~1u) && i->target < pc))
				break;	/* the same after a loop that stores: Golden Sun */
		}
		if (ram_at(pc) && !(pc & 0x7fff))
			break;		/* where IWRAM starts again */
	}
	end = pc;
	own = key & ~1u;
	own_end = end;
	switch (ins[count - 1].cond ? OP : ins[count - 1].kind) {
	case INDIRECT: live = tidy(key, thumb) && ins[count - 1].op != BX_PC ? 0 : ALL; break;
	case BL: live = tidy(key, thumb) ? tidy_call(ins[count - 1].target) ? 0 : ALL : wanted_at(ins[count - 1].target, thumb, 2); break;
	case B: live = wanted_at(ins[count - 1].target, thumb, 2); break;
	case STEPX: live = ALL; break;	/* the interpreter wants them all, and may jump */
	default: live = wanted_at(pc, thumb, 2);
	}
	if (closed)
		live = 0;
	for (int n = count - 1; n >= 0; n--) {
		struct insn *i = &ins[n];

		i->live = live;
		i->target_live = i->kind == BCC ? wanted_at(i->target, thumb, 2) : i->kind == B ? live :
				 i->kind == INDIRECT && i->cond ? ALL : 0;
		live = (live & ~i->kills) | i->uses | i->target_live;
	}
	for (unsigned n = 0; n < count; n++)
		plan(n);

	while (at(out) & 3)
		E(NOP);
	base = out;
	if (ram_at(key)) {
		u32 from = word_of(key);

		words = word_of(end - 1) - from + 1;
		memcpy(out, g.iwram + from * 4, words * 4);
		out += words * 2;
		E(MOVL_PC(1, 1));
		E(LDGBR(RT_STALE));
		E(JMP(0));
		E(NOP);
		*(u32 *)out = key;
		out += 2;
	}
	start = out;
	s = slot_of(key);
	tab[s].key = key;	/* now, as it may jump to itself */
	tab[s].code = at(start);
	for (far = false; ; far = true) {
		out = start;
		nloads = had;
		nlits = nstubs = pend = known = 0;
		too_far = false;
		for (unsigned r = 0; r < 16; r++)
			area[r] = r < 15 && g.r[r] >> 24 < 10 ? g.r[r] >> 24 : 0;
		for (unsigned n = 0; n < count; n++) {
			pend += g.cost_s[thumb][ins[n].pc >> 24 & 15];
			if (thumb)
				one(n);
			else
				arm_one(n);
			track(&ins[n]);
		}
		if (closed)
			;
		else if (ins[count - 1].kind == OP || ins[count - 1].kind == BCC || ins[count - 1].cond)
			go(end | thumb, false, 0, 0);
		finish();
		if (!too_far)
			break;
		if (far) {
			nloads = had;
			out = base;
			return compile_up_to(key, limit / 2);
		}
	}
	code_sync(base, at(out) - at(base));
	jit_counts.blocks++;
	jit_counts.insns += count;
	jit_counts.bytes += at(out) - at(start);
#ifndef __DREAMCAST__
	jit_keys[(at(start) - at(jit_arena)) / 4] = key;
#endif
	if (words) {
		struct ram_block *b = &rams[nrams++];
		u32 from = word_of(key);

		*b = (struct ram_block){ .key = key, .code = at(start), .first = *(u32 *)start, .word = from,
					 .next = chain[from >> 5], .words = words, .awake = 1 };
		chain[from >> 5] = nrams;
		mark_run(from, words);
	}
	return at(start);
}

static u32 compile(u32 key)
{
	u32 code = ram_at(key) ? wake_up(key) : 0;

	return code ? code : compile_up_to(key, MAX);
}

/* ---- the C side of memory ---- */

static void unbias(void)
{
	if (g.left < -BIAS / 2)
		g.left += BIAS;
}

static void rebias(void)
{
	if (g.check)
		g.left -= BIAS;
}


/* For a load that read what isn't there: which was it? */
static void locate(void)
{
	u32 spot = (load_from - at(jit_arena)) / 2, lo = 0, hi = nloads, best = 0, key = 0;

	if (!load_from)
		return;
	while (lo < hi) {
		u32 mid = (lo + hi) / 2;

		if (loads[mid] >> 8 < spot)
			lo = mid + 1;
		else
			hi = mid;
	}
	for (u32 i = 0; i < TAB; i++)
		if (tab[i].key && tab[i].code < load_from && tab[i].code > best) {
			best = tab[i].code;
			key = tab[i].key;
		}
	for (u32 i = 0; i < nrams; i++)		/* asleep, but still running */
		if (rams[i].code < load_from && rams[i].code > best) {
			best = rams[i].code;
			key = rams[i].key;
		}
	g.thumb = key & 1;
	g.r[15] = (key & ~1u) + (loads[lo] & 0xff) * 2 + (g.thumb ? 4 : 8);
}

#define READER(name, expr) static u32 name(u32 a, u32 unused, u32 from) { u32 v; (void)unused; load_from = from; unbias(); v = (expr); load_from = 0; rebias(); return v; }
READER(slow_r32, ror(rd32(a), 8 * (a & 3)))
READER(slow_r16, ror(rd16(a), 8 * (a & 1)))
READER(slow_r8, rd8(a))
READER(slow_r16s, a & 1 ? (u32)(s8)rd8(a) : (u32)(s16)rd16(a))
#define WRITER(name, fn) static u32 name(u32 a, u32 v) { unbias(); fn(a, v); rebias(); return 0; }
WRITER(slow_w32, wr32)
WRITER(slow_w16, wr16)
WRITER(slow_w8, wr8)

static u32 slow_code(u32 a)	/* written already, in RAM */
{
	unbias();
	rewritten(at(ram_at(a)) - at(g.iwram));
	rebias();
	return 0;
}

static void flags_in(void)
{
	g.jit_nz = g.z ? 0 : g.n ? 0x80000000 : 1;
	g.jit_c = g.c;
	g.jit_v = g.v;
}

static void flags_out(void)
{
	g.n = g.jit_nz >> 31;
	g.z = !g.jit_nz;
	g.c = g.jit_c;
	g.v = g.jit_v;
}

static u32 slow_mode(u32 v)
{
	unbias();
	cpu_control(v);
	rebias();
	return 0;
}

/* op writes v if it is an MSR; an MRS answers. 0: SPSR goes back to CPSR, and on to v */
static u32 slow_psr(u32 op, u32 v)
{
	unbias();
	flags_out();
	g.thumb = 0;
	if (!op) {
		cpu_set_cpsr(cpu_mrs(1 << 22));
		v = g.thumb ? v | 1 : v & ~3u;
	} else if (op >> 21 & 1)
		cpu_msr(op, v);
	else
		v = cpu_mrs(op);
	flags_in();
	rebias();
	return v;
}

/* The BIOS call at pc, which has its Thumb bit */
static bool bios_call(u32 pc)
{
	u32 at = pc & ~1u, op = pc & 1 ? fetch16(at) << 16 : fetch32(at);

	if (pc & 1 ? op >> 24 != 0xdf : (op >> 24 & 15) != 15 || op >> 28 == 15)
		return false;
	g.thumb = pc & 1;
	g.pc = at + (g.thumb ? 2 : 4);
	g.r[15] = at + (g.thumb ? 4 : 8);
	bios_swi(op >> 16 & 0xff, at);
	return true;
}

static u32 slow_swi(u32 pc)
{
	unbias();
	bios_call(pc);
	rebias();
	return 0;
}

/* LDM or STM where compiled code can't go by itself: video memory, palette, I/O, next to code.
 * Its cost has been paid */
static bool several(u32 pc)
{
	u32 op, list, rn, n, a, end, off, v[16], k = 0;
	bool up = true, pre = false, wback = true, load, first = true;

	if (pc & 1) {
		op = fetch16(pc & ~1u);
		load = op >> 11 & 1;
		list = op & 0xff;
		rn = op >> 8 & 7;
		if (op >> 12 == 0xb && (op >> 9 & 3) == 2) {
			rn = 13;
			up = load;
			pre = !load;
			list |= (op >> 8 & 1) << (load ? 15 : 14);
		} else if (op >> 12 != 0xc) {
			return false;
		}
	} else {
		op = pc >> 24 == 3 ? *(u32 *)(g.iwram + (pc & 0x7ffc)) : fetch32(pc);
		if ((op & 0x0e400000) != 0x08000000)
			return false;
		load = op >> 20 & 1;
		list = op & 0xffff;
		rn = op >> 16 & 15;
		up = op >> 23 & 1;
		pre = op >> 24 & 1;
		wback = op >> 21 & 1;
	}
	if (rn == 15 || !list || (load && list >> 15))
		return false;
	n = __builtin_popcount(list);
	end = up ? g.r[rn] + 4 * n : g.r[rn] - 4 * n;
	a = (up ? g.r[rn] : end) + (pre == up ? 4 : 0);
	off = a & 0x1fffc;
	g.r[15] = pc & 1 ? pc + 3 : pc + 8;
	if (!load && a >> 24 == 6 && off + 4 * n <= 0x18000 && !(list >> 15) && !(wback && (list >> rn & 1))) {
		for (u32 r = 0; list; r++, list >>= 1)
			if (list & 1)
				v[k++] = g.r[r];
		vram_words(off, v, n);
		if (wback)
			g.r[rn] = end;
		return true;
	}
	off = a >> 24 == 3 ? a & 0x7ffc : a >> 24 == 2 ? 0x8000 + (a & 0x3fffc) : ~0u;
	if (!load && off != ~0u && !(list >> 15) && !(wback && (list >> rn & 1)) &&	/* over code, as overlays are */
	    off + 4 * n <= (off < 0x8000 ? 0x8000 : 0x48000)) {
		u32 *to = (u32 *)(g.iwram + off);

		for (u32 r = 0; list; r++, list >>= 1)
			if (list & 1)
				*to++ = g.r[r];
		unbias();
		rewritten_run(off >> 2, n);
		rebias();
		if (wback)
			g.r[rn] = end;
		return true;
	}
	unbias();
	g.thumb = pc & 1;
	g.pc = (pc & ~1u) + (g.thumb ? 2 : 4);
	if (load && wback)
		g.r[rn] = end;		/* a loaded base wins */
	for (u32 r = 0; list; r++, list >>= 1) {
		if (!(list & 1))
			continue;
		if (load)
			g.r[r] = rd32(a);
		else
			wr32(a, r == 15 ? g.r[15] + 4 : g.r[r]);
		if (first && !load && wback)
			g.r[rn] = end;	/* a stored base is old only if first */
		first = false;
		a += 4;
	}
	rebias();
	return true;
}

/* One instruction, whose fixed cost has been paid already */
static u32 slow_step(u32 pc)
{
	struct insn i;

	if (several(pc))
		return 0;
	jit_counts.stepped++;
	unbias();
	flags_out();
	g.thumb = pc & 1;
	pc &= ~1u;
	decode(&i, pc, g.thumb);
	g.pc = pc;
	g.left += g.cost_s[g.thumb][pc >> 24 & 15] + i.extra;
	cpu_passed = i.cond;	/* tested already, perhaps on flags that were never kept */
	cpu_step();
	cpu_passed = false;
	flags_in();
	rebias();
	return 0;
}

/* ---- the runtime, in SH-4 ---- */

static void rt_entry(int n)
{
	while (at(out) & 3)
		E(NOP);
	rt[n] = at(out);
}

static u16 *hole(u32 op) { E(op); return out - 1; }
static void here(u16 *from) { point(from, out, true); }
static void rt_flush(void)	/* its literals */
{
	nstubs = 0;
	finish();
}

static void load_regs(void)
{
	E(MOV(R_G, 1));
	E(ADDI(-32, 1));
	for (int r = 4; r < 12; r++)
		E(LDLP(1, r));
	E(LDLD(AT_SP, R_G, 12));
	E(LDLD(AT_LEFT, R_G, R_LEFT));
}

static void save_regs(void)
{
	E(STLD(12, AT_SP, R_G));
	E(STLD(R_LEFT, AT_LEFT, R_G));
	E(MOV(R_G, 1));
	for (int r = 11; r >= 4; r--)
		E(STLM(r, 1));
}

/* C function in r2; r1 and r3 become its arguments. Thread-locals live behind C's GBR. */
static void call_c(void)
{
	E(LDGBR(RT_GBR));
	E(MOV(1, 4));
	E(LDCGBR(0));
	E(JSR(2));
	E(MOV(3, 5));
	lit(at(rt), 1);
	E(LDCGBR(1));
}

/* r1 is an address: r2 = its entry in a table by megabyte. Leaves by *bad with T set. */
static void lookup(int table, u16 **bad)
{
	E(SHLR16(0));
	E(MOVI(-8, 2));
	E(SHLR(0));
	E(AND(0, 2));
	E(MOVI(8, 0));
	E(SHLL8(0));
	E(CMPHS(0, 2));
	*bad = hole(BT);
	E(LDGBR(table));
	E(ADD(0, 2));
}

/* For a ROM that doesn't fit. r1 is an address in it, r2 = rom_map: r2 = what to add to r1.
 * Leaves by *bad with T set if the page isn't there. r3 is lost. */
static void lookup_page(u16 **bad)
{
	E(MOV(1, 0));
	E(SHLR8(0));
	E(SHLR2(0));
	E(SHLR2(0));
	E(SHLR(0));
	lit(0x3ffc, 3);
	E(AND(3, 0));
	E(LDLX(2, 2));
	E(TST(2, 2));
	*bad = hole(BT);
}

/* The ROM from its start, as far as it is in one piece and there are no holes to ask C about */
static u32 rom_run(void)
{
	u32 n = 0;

	if (rom.paged || !rom.page[0])
		return 0;
	while (n < rom.size >> 15 && rom.page[n] == rom.page[0] + (n << 15))
		n++;
	return n >> 5 << 20;
}

/* On to the full routine if the address was somewhere else */
static void elsewhere(u16 *odd, u16 *other, int fn)
{
	if (odd)
		here(odd);
	here(other);
	E(BRA);
	point(out - 1, (u16 *)(uintptr_t)rt[fn], false);
	E(NOP);
}

/* Where this frame has changed something already there is nothing more to note: r3 to offset r2, and out.
 * bytes < 0: the last 32 KB, which are there twice. Goes on if it is the first change, with r1 as it was */
static void near_vram(int bytes)
{
	u16 *first;

	E(MOV(2, 0));
	E(SHLR2(0));
	E(SHLR2(0));
	E(SHLR(0));
	E(SHLL2(0));
	lit(at(g.vram_stamp), 1);
	E(LDLX(1, 1));
	lit(at(&video_time), 0);
	E(LDL(0, 0));
	E(CMPEQ(0, 1));
	first = hole(BF);
	lit(at(g.vram), 0);
	if (bytes < 0) {
		E(bytes == -4 ? STLX(3, 2) : STWX(3, 2));
		lit(at(g.vram_again) - 0x10000, 0);
	}
	E(RTS);
	E(bytes == 4 || bytes == -4 ? STLX(3, 2) : STWX(3, 2));
	here(first);
	lit(0x06000000, 1);
	E(ADD(2, 1));
	if (bytes > 0) {
		E(BRA);
		point(out - 1, (u16 *)(uintptr_t)rt[bytes == 4 ? RT_W32 : RT_W16], false);
		E(NOP);
	}
}

/* Memory again, as above, for addresses expected in one place */
static void near_runtime(const u16 *slow)
{
	const struct { u32 base, size, host, map; } areas[AREAS] = {
		[EWRAM] = { 0x02000000, sizeof(g.ewram), at(g.ewram), at(g.code_map) + (sizeof(g.iwram) >> 7) },
		[IWRAM] = { 0x03000000, sizeof(g.iwram), at(g.iwram), at(g.code_map) },
		[ROM] = { 0x08000000, rom_run(), at(rom.page[0]), 0 },
		[VRAM] = { 0x06000000, 0x10000, at(g.vram), 0 },
	};

	memset(rt + RT_NEAR, 0, (RT_NEAR_END - RT_NEAR) * 4);
	for (int k = 0; k < 7; k++) {
		bool store = k >= 4;
		int bytes = store ? 4 >> (k - 4) : k == 0 ? 4 : k == 2 ? 1 : 2;

		for (int w = 0; w < AREAS; w++) {
			u16 *odd = NULL, *other, *code;

			if (!areas[w].size || (store && (w == ROM || (w == VRAM && bytes == 1))))
				continue;
			rt_entry(RT_NEAR + k * AREAS + w);
			if (bytes > 1) {
				E(MOV(1, 0));
				E(TSTI(bytes - 1));
				odd = hole(BF);
			}
			lit(-areas[w].base, 2);
			E(ADD(1, 2));
			lit(w == VRAM && !store ? sizeof(g.vram) : areas[w].size, 0);
			E(CMPHS(0, 2));
			other = hole(BT);
			if (!store) {
				lit(areas[w].host, 0);
				if (bytes == 4) {
					E(RTS);
					E(LDLX(2, 0));
				} else {
					E(bytes == 1 ? LDBX(2, 0) : LDWX(2, 0));
					E(RTS);
					E(k == 2 ? EXTUB(0, 0) : k == 1 ? EXTUW(0, 0) : NOP);
				}
				elsewhere(odd, other, RT_R32 + k);
				continue;
			}
			if (w == VRAM) {
				near_vram(bytes);
				here(other);	/* the second screen of a bitmap game goes on into sprite memory */
				lit(0x18000, 0);
				E(CMPHS(0, 2));
				other = hole(BT);
				near_vram(-bytes);
				elsewhere(odd, other, RT_R32 + k);
				continue;
			}
			lit(areas[w].host, 0);
			E(bytes == 4 ? STLX(3, 2) : bytes == 2 ? STWX(3, 2) : STBX(3, 2));
			E(SHLR2(2));
			E(SHLR2(2));
			E(SHLR2(2));
			E(SHLR(2));
			lit(areas[w].map, 0);
			E(LDBX(2, 0));
			E(TST(0, 0));
			code = hole(BF);
			E(RTS);
			E(NOP);
			here(code);
			lit(at(slow_code), 2);
			E(BRA);
			point(out - 1, slow, false);
			E(NOP);
			elsewhere(odd, other, RT_R32 + k);
		}
		rt_flush();
	}
}

/* Several words to the screen of a bitmap mode, r3 bytes from address r1. They are taken to change
 * it: it is being drawn. Tiles are often sent again as they were, so those are left to C, which
 * looks. *not is where it isn't plain memory, and becomes where it isn't this either */
static void range_vram(u16 **not)
{
	u16 *tiles, *past, *loop;

	here(*not);
	E(TST(0, 0));		/* the region's mask */
	*not = hole(BT);
	lit(at(&IO(DISPCNT)), 2);
	E(LDW(2, 0));
	E(ANDI(7));
	E(MOVI(3, 2));
	E(CMPHS(2, 0));
	tiles = hole(BF);
	lit(-0x06000000, 2);
	E(ADD(2, 1));
	E(ADD(1, 3));
	E(ADDI(-1, 3));
	E(MOV(3, 0));
	E(SHLR16(0));
	E(TST(0, 0));		/* above 64 KB some of it is there twice */
	past = hole(BF);
	E(STLM(1, R_HOST));
	E(STLM(4, R_HOST));
	lit(at(&video_time), 2);
	E(LDL(2, 2));
	for (int n = 1; n < 4; n += 2) {
		E(SHLR2(n));
		E(SHLR2(n));
		E(SHLR(n));
	}
	lit(at(g.vram_block), 4);
	for (int n = 1; n < 4; n += 2) {
		E(MOV(n, 0));
		E(SHLR2(0));
		E(SHLR2(0));
		E(SHLR2(0));
		E(SHLL2(0));
		E(STLX(2, 4));
	}
	lit(at(g.vram_stamp), 4);
	E(SHLL2(1));
	E(SHLL2(3));
	E(ADD(4, 1));
	E(ADD(4, 3));
	loop = out;
	E(STL(2, 1));
	E(ADDI(4, 1));
	E(CMPHI(3, 1));
	E(BF);
	point(out - 1, loop, true);
	E(LDLP(R_HOST, 4));
	E(LDLP(R_HOST, 1));
	lit(at(g.vram), 0);
	E(ADD(0, 1));
	E(RTS);
	E(SETT);
	here(tiles);
	here(past);
}

static void make_runtime(void)
{
	static u32 (*const reads[])(u32, u32, u32) = { slow_r32, slow_r16, slow_r8, slow_r16s };
	static u32 (*const writes[])(u32, u32) = { slow_w32, slow_w16, slow_w8 };
	u16 *a, *b, *c, *leave, *slow, *save, *from[4];

	out = (u16 *)jit_arena;
	nlits = 0;

	/* DISPATCH: to the key in r1 */
	rt_entry(RT_DISPATCH);
	E(MOV(1, 2));
	E(SHLL2(2));
	E(LDGBR(RT_HASH));
	E(SHLL(2));
	lit((HASH - 1) * sizeof(struct hash), 3);
	E(AND(3, 2));
	E(ADD(0, 2));
	E(LDLP(2, 0));
	E(CMPEQ(0, 1));
	a = hole(BF);
	E(LDLD(1, 2, 0));	/* cost */
	E(LDL(2, 3));
	E(SUB(0, R_LEFT));
	E(CMPPL(R_LEFT));
	b = hole(BF);
	E(JMP(3));
	E(NOP);
	here(a);
	c = hole(BRA);
	E(MOVI(LEAVE_DISPATCH, 3));

	/* Out to C, with the key in r1 and the reason in r3 */
	rt_entry(RT_EXIT);
	here(b);
	E(MOVI(LEAVE_EXIT, 3));
	leave = out;
	point(c, leave, false);
	E(STLD(1, AT_PC, R_G));
	E(STSPR(0));
	E(STGBR(RT_FROM));
	save_regs();
	E(LDCGBRP(R_HOST));
	E(LDSPRP(R_HOST));
	for (int r = 14; r >= 8; r--)
		E(LDLP(R_HOST, r));
	E(RTS);
	E(MOV(3, 0));
	rt_entry(RT_LINK);
	E(BRA);
	point(out - 1, leave, false);
	E(MOVI(LEAVE_LINK, 3));
	rt_entry(RT_STEPX);
	E(BRA);
	point(out - 1, leave, false);
	E(MOVI(LEAVE_STEP, 3));

	/* To the key in r1, whose code was written over since someone was told where to jump */
	rt_entry(RT_STALE);
	E(MOV(1, 2));
	E(SHLL2(2));
	E(LDGBR(RT_HASH));
	E(SHLL(2));
	lit((HASH - 1) * sizeof(struct hash), 3);
	E(AND(3, 2));
	E(ADD(0, 2));
	E(LDLP(2, 0));
	E(CMPEQ(0, 1));
	a = hole(BF);
	E(LDL(2, 3));
	E(JMP(3));
	E(NOP);
	here(a);
	E(BRA);
	point(out - 1, leave, false);
	E(MOVI(LEAVE_STALE, 3));

	/* Memory. r1 address, r3 value; the answer in r0. Uses r0-r3 only. */
	for (int k = 0; k < 4; k++) {
		static const u8 entry[] = { RT_R32, RT_R16, RT_R8, RT_R16S };
		u16 *odd = NULL, *none, *off[2];

		rt_entry(entry[k]);
		E(MOV(1, 0));
		if (k != 2) {
			E(TSTI(k ? 1 : 3));
			odd = hole(BF);
		}
		lookup(RT_RTAB, &from[0]);
		E(LDLP(2, 0));
		E(LDL(2, 2));
		E(TST(0, 0));
		none = hole(BT);
		E(AND(1, 2));
		if (!k) {
			E(RTS);
			E(LDLX(2, 0));
		} else {
			E(k == 2 ? LDBX(2, 0) : LDWX(2, 0));
			E(RTS);
			E(k == 2 ? EXTUB(0, 0) : k == 1 ? EXTUW(0, 0) : NOP);
		}
		if (odd)
			here(odd);
		here(from[0]);
		if (!rom.paged) {
			here(none);
		} else {
			u16 *past = hole(BRA);

			E(NOP);
			here(none);
			E(TST(2, 2));
			off[0] = hole(BT);
			lookup_page(&off[1]);
			E(MOV(1, 0));
			E(k == 2 ? LDBX(2, 0) : k ? LDWX(2, 0) : LDLX(2, 0));
			E(RTS);
			E(k == 2 ? EXTUB(0, 0) : k == 1 ? EXTUW(0, 0) : NOP);
			here(off[0]);
			here(off[1]);
			here(past);
		}
		if (k == 0) {
			lit(at(reads[0]), 2);
			slow = out;
			E(STSPRM(R_HOST));
			for (int r = 4; r < 8; r++)
				E(STLM(r, R_HOST));
			E(STLD(R_LEFT, AT_LEFT, R_G));
			E(STSPR(6));
			call_c();
			E(LDLD(AT_LEFT, R_G, R_LEFT));
			for (int r = 7; r >= 4; r--)
				E(LDLP(R_HOST, r));
			E(LDSPRP(R_HOST));
			E(RTS);
			E(NOP);
		} else {
			lit(at(reads[k]), 2);
			E(BRA);
			point(out - 1, slow, false);
			E(NOP);
		}
	}
	rt_flush();
	for (int k = 0; k < 3; k++) {
		u16 *odd = NULL, *none, *code;

		rt_entry(RT_W32 + k);
		E(MOV(1, 0));
		if (k != 2) {
			E(TSTI(k ? 1 : 3));
			odd = hole(BF);
		}
		lookup(RT_WTAB, &from[0]);
		E(LDLP(2, 0));
		E(LDL(2, 2));
		E(TST(0, 0));
		none = hole(BT);
		E(AND(1, 2));
		E(ADD(0, 2));
		E(k == 0 ? STL(3, 2) : k == 1 ? STW(3, 2) : STB(3, 2));
		E(LDGBR(RT_RAM));
		E(SUB(0, 2));
		E(SHLR2(2));
		E(SHLR2(2));
		E(SHLR2(2));
		E(LDGBR(RT_SMC));
		E(SHLR(2));
		E(LDBX(2, 0));
		E(TST(0, 0));
		code = hole(BF);
		E(RTS);
		E(NOP);
		here(code);
		lit(at(slow_code), 2);
		E(BRA);
		point(out - 1, slow, false);
		E(NOP);
		if (odd)
			here(odd);
		here(from[0]);
		if (k == 2) {
			here(none);
		} else {
			u16 *over = hole(BRA), *rest, *past, *same, *low;

			/* Video memory, as vram_words() does it: games that draw in software live here */
			E(NOP);
			here(none);
			E(TST(2, 2));
			rest = hole(BT);
			E(AND(1, 2));
			lit(0x18000, 0);
			E(CMPHS(0, 2));
			past = hole(BT);
			lit(at(g.vram), 0);
			E(k ? LDWX(2, 1) : LDLX(2, 1));
			if (k) {
				E(EXTUW(1, 1));
				E(EXTUW(3, 3));
			}
			E(CMPEQ(1, 3));
			same = hole(BT);
			E(k ? STWX(3, 2) : STLX(3, 2));
			E(MOV(2, 1));
			E(SHLR16(1));
			E(TST(1, 1));
			low = hole(BT);
			E(MOV(2, 1));		/* the last 32 KB are there twice */
			E(ADD(0, 1));
			lit(0x8000, 0);
			E(k ? STWX(3, 1) : STLX(3, 1));
			here(low);
			E(MOV(2, 0));
			E(SHLR2(0));
			E(SHLR2(0));
			E(SHLR(0));
			lit(at(&video_time), 1);
			E(SHLL2(0));
			E(LDL(1, 1));
			lit(at(g.vram_stamp), 3);
			E(STLX(1, 3));
			E(SHLR8(0));
			lit(at(g.vram_block), 3);
			E(SHLL2(0));
			E(RTS);
			E(STLX(1, 3));
			here(same);
			E(RTS);
			E(NOP);
			here(over);
			here(rest);
			here(past);
		}
		lit(at(writes[k]), 2);
		E(BRA);
		point(out - 1, slow, false);
		E(NOP);
	}
	rt_flush();

	near_runtime(slow);

	/* r3 bytes from address r1: T and the real address in r1 if it is all plain memory */
	for (int w = 0; w < 2; w++) {
		rt_entry(w ? RT_RANGEW : RT_RANGER);
		E(MOV(1, 0));
		E(TSTI(3));
		from[1] = hole(BF);
		lookup(w ? RT_WTAB : RT_RTAB, &from[0]);
		E(LDLD(1, 2, 0));
		E(LDL(2, 2));
		E(TST(2, 2));
		from[2] = hole(BT);
		E(AND(0, 1));
		E(ADD(1, 3));
		E(ADDI(-1, 3));
		E(CMPHI(0, 3));
		from[3] = hole(BT);
		E(ADD(2, 1));
		if (w) {
			E(ADD(2, 3));
			E(LDGBR(RT_RAM));
			E(MOV(1, 2));
			E(SUB(0, 2));
			E(SUB(0, 3));
			for (int r = 2; r < 4; r++) {
				E(SHLR2(r));
				E(SHLR2(r));
				E(SHLR2(r));
				E(SHLR(r));
			}
			E(LDGBR(RT_SMC));
			E(LDBX(2, 2));
			E(LDBX(3, 3));
			E(OR(3, 2));
			E(RTS);
			E(TST(2, 2));
			range_vram(&from[2]);
		} else {
			E(RTS);
			E(SETT);
			if (rom.paged) {
				u16 *no = from[2], *over;

				here(no);
				E(TST(0, 0));
				from[2] = hole(BT);
				E(MOV(0, 2));
				E(MOV(1, 0));		/* all on one page? */
				E(ADD(3, 0));
				E(ADDI(-1, 0));
				E(XOR(1, 0));
				lit(~(ROM_PAGE - 1), 3);
				E(TST(3, 0));
				over = hole(BF);
				lookup_page(&no);
				E(ADD(2, 1));
				E(RTS);
				E(SETT);
				here(over);
				here(no);
			}
		}
		for (int k = 0; k < 4; k++)
			here(from[k]);
		E(RTS);
		E(CLRT);
	}

	/* The interpreter does the instruction at r1 */
	rt_entry(RT_STEP);
	lit(at(slow_step), 2);
	save = out;
	E(STSPRM(R_HOST));
	E(MOV(1, 3));
	save_regs();
	E(MOV(3, 1));
	call_c();
	load_regs();
	E(LDSPRP(R_HOST));
	E(RTS);
	E(NOP);

	/* The BIOS call at r1 */
	rt_entry(RT_SWI);
	lit(at(slow_swi), 2);
	E(BRA);
	point(out - 1, save, false);
	E(NOP);

	/* MRS or MSR in r1, what it writes in r3 */
	rt_entry(RT_PSR);
	lit(at(slow_psr), 2);
	a = hole(BRA);
	E(NOP);

	/* The low byte of CPSR becomes r1 */
	rt_entry(RT_MODE);
	lit(at(slow_mode), 2);
	point(a, out, false);
	E(STSPRM(R_HOST));
	E(STLD(12, AT_SP, R_G));
	E(BRA);
	point(out - 1, slow, false);
	out[-1] |= 0x1000;	/* BSR */
	E(NOP);
	E(LDLD(AT_SP, R_G, 12));
	E(LDSPRP(R_HOST));
	E(RTS);
	E(NOP);

	/* Drops the lines of the instruction cache listed at r4, r5 of them. Runs uncached */
	while (at(out) & 3)
		E(NOP);
	forget = out;
	E(MOVI(0, 1));
	E(LDLP(4, 0));
	E(0x4510);		/* dt r5 */
	E(0x8ffc);		/* bf/s, to the load */
	E(STL(1, 0));
	for (int n = 0; n < 8; n++)	/* before cached code runs again */
		E(NOP);
	E(RTS);
	E(NOP);

	/* In from C, to the code in r4 */
	while (at(out) & 3)
		E(NOP);
	enter = out;
	for (int r = 8; r < 15; r++)
		E(STLM(r, R_HOST));
	E(STSPRM(R_HOST));
	E(STCGBRM(R_HOST));
	E(MOV(4, 0));
	lit(at(&g.r[8]), R_G);
	lit(at(rt), 1);
	E(STCGBR(2));
	E(LDCGBR(1));
	E(STLD(2, RT_GBR, 1));
	load_regs();
	E(JMP(0));
	E(NOP);
	rt_flush();
	while (at(out) & 31)
		E(NOP);
	first_block = out;
	code_sync(jit_arena, at(out) - at(jit_arena));
}

/* ---- running ---- */

static bool boot_code;		/* what is compiled is from when a real BIOS was running */

static bool compiles(u32 key)
{
	u32 r = key >> 24;

	return r == 2 || r == 3 || (g.booting ? r == 0 && key : r >= 8 && r < 14);	/* 0 is an empty slot */
}

/* Something asked to go straight to key from now on */
static void link(u32 key)
{
	u32 stub = rt[RT_FROM] - 8, resets = jit_counts.resets, code = find(key);
	u16 *p = (u16 *)(uintptr_t)stub;

	if (!code)
		code = compile(key);
	if (resets != jit_counts.resets)
		return;
	p[0] = MOVL_PC(1, 0);
	p[1] = JMP(0);
	p[2] = p[3] = NOP;
	*(u32 *)(p + 4) = code;
	code_sync(p, 12);
	jit_counts.links++;
}

static void jit_run(void)
{
	if (g.costs_changed) {
		g.costs_changed = 0;
		if (memcmp(costs, g.cost_s, sizeof(costs)))
			reset();
	}
	for (;;) {
		u32 key = g.pc | g.thumb, code;

		if (boot_code != g.booting)
			jit_start();
		if (!compiles(key)) {
			if (!cpu_bios_irq()) {
				jit_counts.stepped++;
				cpu_step();
			}
			if (g.edge && cpu_due())
				return;
			continue;
		}
		struct hash *h = &hash[key >> 1 & (HASH - 1)];

		if (h->key == key) {
			code = h->code;
		} else {
			code = find(key);
			if (!code)
				code = compile(key);
			*h = (struct hash){ .key = key, .code = code, .cost = jump_cost(key) };
		}
		flags_in();
		rebias();
		g.r[15] = g.pc;		/* not in the BIOS, that's all that matters */
		key = sh4_call(enter, code);
		unbias();
		flags_out();
		g.thumb = g.pc & 1;
		switch (key) {
		case LEAVE_LINK:
			link(g.pc);
			break;
		case LEAVE_DISPATCH:
			if (!g.thumb)
				g.pc &= ~3u;
			key = g.pc;
			g.left -= jump_cost(key);
			if (g.booting && key >> 24 >= 8) {	/* the game: compiled code didn't notice */
				bios_done();
				break;
			}
			if (compiles(key) && !cpu_due()) {
				h = &hash[key >> 1 & (HASH - 1)];
				h->code = find(key);
				if (!h->code)
					h->code = compile(key);
				h->cost = jump_cost(key);
				h->key = key;
			}
			break;
		case LEAVE_STEP:
			if (bios_call(g.pc)) {
				if (cpu_due())
					return;
				continue;
			}
			slow_step(g.pc);		/* with its Thumb bit */
			unbias();
			flags_out();
			if (g.edge && cpu_due())
				return;
			continue;
		}
		g.pc &= ~1u;
		if (key != LEAVE_LINK && key != LEAVE_STALE && cpu_due())
			return;
	}
}

void jit_start(void)
{
	memset(rtab, 0, sizeof(rtab));
	memset(wtab, 0, sizeof(wtab));
	memset(rewrites, 0, sizeof(rewrites));
	times = 0;
	boot_code = g.booting;
	for (u32 i = 0; i < 256; i++) {
		u32 r = i >> 4, p = i & 31;
		struct region *e = &rtab[i];

		if (r == 2) {
			*e = (struct region){ at(g.ewram), sizeof(g.ewram) - 1 };
			wtab[i] = *e;
		} else if (r == 3) {
			*e = (struct region){ at(g.iwram), sizeof(g.iwram) - 1 };
			wtab[i] = *e;
		} else if (r == 6) {
			*e = (struct region){ at(g.vram), 0x1ffff };
			wtab[i] = (struct region){ 0, 0x1ffff };
		} else if (r == 13 && rom.save_type == SAVE_EEPROM) {
			/* C knows where the ROM ends and the chip starts */
		} else if (r >= 8 && r < 14 && (i & 31) << 20 < rom.size && rom.paged) {
			*e = (struct region){ 0, at(rom_map) };
		} else if (r >= 8 && r < 14 && (p + 1) << 20 <= rom.size && rom.page[p * 32] != rom.page[p * 32 + 1]) {
			*e = (struct region){ at(rom.page[p * 32]), (1 << 20) - 1 };
		}
	}
	rt[RT_HASH] = at(hash);
	rt[RT_RTAB] = at(rtab);
	rt[RT_WTAB] = at(wtab);
	rt[RT_RAM] = at(g.iwram);
	rt[RT_SMC] = at(g.code_map);
	make_runtime();
	reset();
	jit_counts.bytes = at(out) - at(jit_arena);
	code_written = rewritten;
	video_lazy = true;
	find_pc = locate;
	cpu_exec = jit_run;
}

const char *const jit_entry_names[] = {
	"", "", "rt_link", "rt_exit", "rt_dispatch", "rt_step", "rt_stepx", "rt_r32", "rt_r16", "rt_r8", "rt_r16s",
	"rt_w32", "rt_w16", "rt_w8", "rt_ranger", "rt_rangew", "rt_stale", "rt_mode", "rt_psr", "rt_swi",
	"r32_ewram", "r32_iwram", "r32_rom", "r32_vram", "r16_ewram", "r16_iwram", "r16_rom", "r16_vram",
	"r8_ewram", "r8_iwram", "r8_rom", "r8_vram", "r16s_ewram", "r16s_iwram", "r16s_rom", "r16s_vram",
	"w32_ewram", "w32_iwram", "", "w32_vram", "w16_ewram", "w16_iwram", "", "w16_vram",
	"w8_ewram", "w8_iwram", "", "", NULL
};
u32 jit_entry(int i) { return rt[i]; }
u32 jit_blocks(void) { return at(first_block); }
