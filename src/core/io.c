/* I/O registers, DMA, timers and the sound FIFOs. */
#include <string.h>
#include "gba.h"

#define NEVER 0x40000000u
#define OPEN  0x10000u
enum { HDMA_BYTES = 8 };	/* the most each line's DMA may move and still be left for later */

/* Bits that read back. OPEN: nothing there, or write only. */
static u32 read_mask(u32 off)
{
	switch (off) {
	case 0x00: case 0x02: case 0x04: case 0x06: return 0xffff;
	case 0x08: case 0x0a: return 0xdfff;
	case 0x0c: case 0x0e: return 0xffff;
	case 0x48: case 0x4a: return 0x3f3f;
	case 0x50: return 0x3fff;
	case 0x52: return 0x1f1f;
	case 0x60: return 0x007f;
	case 0x62: case 0x68: return 0xffc0;
	case 0x64: case 0x6c: case 0x74: return 0x4000;
	case 0x70: return 0x00e0;
	case 0x72: return 0xe000;
	case 0x78: return 0xff00;
	case 0x7c: return 0x40ff;
	case 0x80: return 0xff77;
	case 0x82: return 0x770f;
	case 0x84: return 0x008f;
	case 0x88: return 0xc3fe;
	case 0x66: case 0x6a: case 0x6e: case 0x76: case 0x7a: case 0x7e: case 0x86: case 0x8a:
	case 0xb8: case 0xc4: case 0xd0: case 0xdc:
	case 0x136: case 0x142: case 0x15a: case 0x206: case 0x20a: case 0x302:
		return 0;
	case 0xba: case 0xc6: case 0xd2: return 0xf7e0;
	case 0xde: return 0xffe0;
	case 0x200: case 0x202: return 0x3fff;
	case 0x208: return 1;
	case 0x300: return 1;
	}
	if ((off >= 0x90 && off < 0xa0) || (off >= 0x100 && off < 0x110) ||
	    (off >= 0x120 && off < 0x12c) || (off >= 0x130 && off < 0x136) ||
	    off == 0x140 || (off >= 0x150 && off < 0x15a) || off == 0x204)
		return 0xffff;
	return OPEN;
}

/* ---- timers ---- */

static const u8 timer_shift[4] = { 0, 6, 8, 10 };

static bool timer_on(int i) { return g.timer[i].cnt & 0x80; }
static bool timer_chained(int i) { return i && (g.timer[i].cnt & 4); }

static u32 timer_count(int i)
{
	struct timer *t = &g.timer[i];
	u32 n = t->count;

	if (!timer_on(i) || timer_chained(i))
		return n;
	n += (now() - t->start) >> timer_shift[t->cnt & 3];
	if (n >= 0x10000)
		n = t->reload + (n - 0x10000) % (0x10000 - t->reload);
	return n;
}

static bool timer_feeds_sound(int i)
{
	u16 h = IO(SOUNDCNT_H);

	return i < 2 && (IO(SOUNDCNT_X) & 0x80) &&
	       (((h & 0x0300) && (h >> 10 & 1) == i) || ((h & 0x3000) && (h >> 14 & 1) == i));
}

/* Does anyone care when this one overflows? */
static bool timer_watched(int i)
{
	return timer_on(i) && !timer_chained(i) &&
	       ((g.timer[i].cnt & 0x40) || (i < 3 && timer_on(i + 1) && timer_chained(i + 1)) ||
		timer_feeds_sound(i));
}

static u32 timer_due(int i)
{
	struct timer *t = &g.timer[i];

	return t->start + ((0x10000 - t->count) << timer_shift[t->cnt & 3]);
}

/* How many times it can overflow and only move a sample along. The next one after that asks for more. */
static u32 timer_quiet(int i)
{
	struct timer *t = &g.timer[i];
	u16 h = IO(SOUNDCNT_H);
	u32 n = 32;

	if ((t->cnt & 0x40) || (timer_on(i + 1) && timer_chained(i + 1)) || !timer_feeds_sound(i) ||
	    (0x10000u - t->reload) << timer_shift[t->cnt & 3] > 1 << 18)
		return 0;
	for (int f = 0; f < 2; f++)
		if ((h & 0x0300 << 4 * f) && (h >> (10 + 4 * f) & 1) == i) {
			u32 have = g.fifo[f].count > 17 ? g.fifo[f].count - 17 : 0;

			n = have < n ? have : n;
		}
	return n;
}

static void dma_run(int i);

static void fifo_tick(int i)
{
	struct fifo *f = &g.fifo[i];

	if (f->count) {
		f->out = f->data[f->head];
		f->head = (f->head + 1) & 31;
		f->count--;
	}
	sound_sample(i, f->out);
	if (f->count <= 16)
		for (int d = 1; d < 3; d++) {
			u16 cnt = IO(DMA0SAD + d * 12 + 10);

			if ((cnt & 0xb000) == 0xb000 && (g.dma[d].dst & 0x3fc) == (u32)(FIFO_A + i * 4))
				dma_run(d);
		}
}

static void fifo_write(int i, u16 v, u16 mask)
{
	struct fifo *f = &g.fifo[i];

	timer_catch_up();
	for (int k = 0; k < 2; k++)
		if ((mask >> 8 * k & 0xff) && f->count < 32)
			f->data[(f->head + f->count++) & 31] = v >> 8 * k;
}

static void timer_overflow(int i)
{
	struct timer *t = &g.timer[i];

	t->count = t->reload;
	if (t->cnt & 0x40)
		irq_raise(IRQ_TIMER0 << i);
	if (timer_feeds_sound(i)) {
		u16 h = IO(SOUNDCNT_H);

		if ((h & 0x0300) && (h >> 10 & 1) == i)
			fifo_tick(0);
		if ((h & 0x3000) && (h >> 14 & 1) == i)
			fifo_tick(1);
	}
	if (i < 3 && timer_on(i + 1) && timer_chained(i + 1) && ++g.timer[i + 1].count == 0x10000)
		timer_overflow(i + 1);
}

static bool in_events;

void timer_catch_up(void)
{
	if (in_events)
		return;
	in_events = true;
	for (int i = 0; i < 2; i++)
		while (timer_watched(i) && (s32)(now() - timer_due(i)) >= 0 && timer_quiet(i)) {
			g.timer[i].start = timer_due(i);
			timer_overflow(i);
		}
	in_events = false;
}

void timer_events(void)
{
	in_events = true;
	for (int i = 0; i < 4; i++)
		while (timer_watched(i) && (s32)(now() - timer_due(i)) >= 0) {
			g.timer[i].start = timer_due(i);
			timer_overflow(i);
		}
	in_events = false;
}

u32 timer_next(void)
{
	u32 best = NEVER;

	for (int i = 0; i < 4; i++)
		if (timer_watched(i)) {
			struct timer *t = &g.timer[i];
			u32 at = timer_due(i) - now();

			if (i < 2)
				at += timer_quiet(i) * ((0x10000 - t->reload) << timer_shift[t->cnt & 3]);
			if ((s32)at < 0)	/* DMA took a while */
				at = 0;
			best = at < best ? at : best;
		}
	return best;
}

/* Whether a timer is watched may be about to change: bring them all up to date */
static void timers_sync(void)
{
	timer_catch_up();
	g.timers_changed = 1;
	for (int i = 0; i < 4; i++)
		if (timer_on(i) && !timer_chained(i)) {
			u32 n = timer_count(i), s = timer_shift[g.timer[i].cnt & 3];

			g.timer[i].start += (now() - g.timer[i].start) >> s << s;
			g.timer[i].count = n;
		}
}

static void timer_control(int i, u16 v)
{
	struct timer *t = &g.timer[i];
	bool was_on = timer_on(i);

	timers_sync();
	t->cnt = v & 0xc7;
	if (!was_on && timer_on(i))
		t->count = t->reload;
	t->start = now();
	poke();
}

/* ---- DMA ---- */

/* Each line's DMA is quiet if all it can do is change how the lines after look: colours, scrolling.
 * Those cost no time here, so that many lines can be done at once */
static bool quiet(int i)
{
	const u32 reg = DMA0SAD + i * 12;
	u32 dst = g.dma[i].dst, src = g.dma[i].src >> 24, bytes = IO(reg + 8) << (IO(reg + 10) & 0x0400 ? 2 : 1);
	u16 cnt = IO(reg + 10);

	if ((cnt & 0xf180) != 0xa000 || !(cnt & 0x0200) || !bytes || bytes > HDMA_BYTES)	/* enabled, no interrupt, source going up */
		return false;
	if (src != 2 && src != 3 && !(src >= 8 && src < 13))
		return false;
	if (dst >> 24 == 5)
		return (cnt >> 5 & 3) != 1;
	return dst >> 24 == 4 && (cnt >> 5 & 3) > 1 && (dst & 0xffffff) >= 8 && (dst & 0xffffff) + bytes <= 0x58;
}

bool hdma_quiet(void)
{
	for (int i = 0; i < 4; i++)
		if ((IO(DMA0SAD + i * 12 + 10) & 0xb000) == 0xa000 && !quiet(i))
			return false;
	return true;
}

/* What it has yet to read, as it was when lines were last caught up with: if the game changes
 * some, the lines before that get the old. */
static struct watch {
	u32 off, bytes, mask;	/* from g.iwram; going round at mask */
	u32 base;		/* where that memory starts */
	u8 was[160 * HDMA_BYTES + 4] __attribute__((aligned(4)));
} watch[4];

static void watch_bits(const struct watch *w, bool on)
{
	for (u32 k = 0; w->bytes && k < w->bytes + 124; k += 128) {	/* the last too, wherever it starts */
		u32 at = k < w->bytes ? k : w->bytes - 4;
		u8 *m = &g.code_map[(w->base + ((w->off + at) & w->mask)) >> 7];

		*m = on ? *m | 2 : *m & ~2;
	}
}

void hdma_watch(void)
{
	for (int i = 0; i < 4; i++) {
		watch_bits(&watch[i], false);
		watch[i].bytes = 0;
	}
	for (int i = 0; i < 4; i++) {
		const u32 reg = DMA0SAD + i * 12;
		struct watch *w = &watch[i];
		u32 src = g.dma[i].src;

		if ((IO(reg + 10) & 0xb000) != 0xa000 || !quiet(i) || src >> 24 > 3)
			continue;
		w->mask = src >> 24 == 2 ? sizeof(g.ewram) - 1 : sizeof(g.iwram) - 1;
		w->base = src >> 24 == 2 ? sizeof(g.iwram) : 0;
		w->off = src & w->mask & ~3u;
		w->bytes = 160 * (IO(reg + 8) << (IO(reg + 10) & 0x0400 ? 2 : 1)) + 4;
		for (u32 k = 0; k < w->bytes; k += 4)
			*(u32 *)(w->was + k) = *(u32 *)(g.iwram + w->base + ((w->off + k) & w->mask));
		watch_bits(w, true);
	}
}

static u32 *watched(struct watch *w, u32 word)
{
	u32 k = (word * 4 - w->base - w->off) & w->mask;

	return word * 4 - w->base <= w->mask && k < w->bytes ? (u32 *)(w->was + k) : NULL;
}

void hdma_wrote(u32 word, u32 n)
{
	u32 *at = (u32 *)g.iwram + word, new[32], *was;

	if ((s32)(now() - g.video_at) >= 0) {
		memcpy(new, at, n * 4);
		for (int i = 0; i < 4; i++)
			for (u32 k = 0; watch[i].bytes && k < n; k++)
				if ((was = watched(&watch[i], word + k)))
					at[k] = *was;
		video_sync();
		memcpy(at, new, n * 4);
	}
	for (int i = 0; i < 4; i++)
		for (u32 k = 0; watch[i].bytes && k < n; k++)
			if ((was = watched(&watch[i], word + k)))
				*was = at[k];
}

static void dma_run(int i)
{
	struct dma *d = &g.dma[i];
	const u32 reg = DMA0SAD + i * 12;
	u16 cnt = IO(reg + 10);
	u32 n = IO(reg + 8), dst;
	bool word = cnt & 0x0400, fifo = (i == 1 || i == 2) && (cnt & 0x3000) == 0x3000;
	bool free = (cnt & 0x3000) == 0x2000 && quiet(i);
	int src_mode = cnt >> 7 & 3, dst_mode = cnt >> 5 & 3, unit, ss, ds;

	if (i < 3)
		n &= 0x3fff;
	if (!n)
		n = i == 3 ? 0x10000 : 0x4000;
	if (fifo) {
		n = 4;
		word = true;
		dst_mode = 2;
	}
	unit = word ? 4 : 2;
	ss = src_mode == 1 ? -unit : src_mode == 2 ? 0 : unit;
	if (d->src >= 0x08000000 && d->src < 0x0e000000)
		ss = unit;	/* the cartridge bus only counts up */
	ds = dst_mode == 1 ? -unit : dst_mode == 2 ? 0 : unit;
	d->src &= -unit;
	d->dst &= -unit;
	dst = d->dst;
	if (i == 3)
		eeprom_dma(dst, n);

	g.in_dma = true;
	if (!free)
		g.left -= n * 2 + 2;
	if (free && n == 1 && !word && dst >> 24 == 5) {	/* a colour each line: skies */
		u32 v = rd16(d->src);

		g.pal[(dst & 0x3ff) >> 1] = v;
		g.pal_stamp = video_time;
		g.dma_bus = d->latch = v * 0x10001u;
		d->src += ss;
		dst += ds;
		n = 0;
	} else if (ss == unit && ds == unit && mem_copy(dst, d->src, n * unit, unit)) {
		d->src += n * unit;
		dst += n * unit;
		d->latch = word ? rd32(d->src - 4) : rd16(d->src - 2) * 0x10001u;
		g.dma_bus = d->latch;
		n = 0;
	}
	for (; n; n--) {
		if (d->src >= 0x02000000)
			d->latch = word ? rd32(d->src) : rd16(d->src) * 0x10001u;
		g.dma_bus = d->latch;
		if (word)
			wr32(dst, d->latch);
		else
			wr16(dst, d->latch >> 8 * (dst & 2));
		d->src += ss;
		dst += ds;
	}
	g.in_dma = false;

	if (dst_mode != 3)
		d->dst = dst;
	else
		d->dst = (IO(reg + 4) | IO(reg + 6) << 16) & (i == 3 ? 0x0fffffff : 0x07ffffff);
	if (!(cnt & 0x0200) || !(cnt & 0x3000))
		IO(reg + 10) &= 0x7fff;
	if (cnt & 0x4000)
		irq_raise(IRQ_DMA0 << i);
	if (!free)
		poke();
}

void dma_trigger(unsigned timing)
{
	for (int i = 0; i < 4; i++) {
		u16 cnt = IO(DMA0SAD + i * 12 + 10);

		if ((cnt & 0x8000) && (cnt >> 12 & 3u) == timing)
			dma_run(i);
	}
}

static void dma_control(int i, u16 old, u16 v)
{
	const u32 reg = DMA0SAD + i * 12;

	if ((old & 0x8000) || !(v & 0x8000))
		return;
	g.dma[i].src = (IO(reg) | IO(reg + 2) << 16) & (i ? 0x0fffffff : 0x07ffffff);
	g.dma[i].dst = (IO(reg + 4) | IO(reg + 6) << 16) & (i == 3 ? 0x0fffffff : 0x07ffffff);
	if (!(v & 0x3000))
		dma_run(i);
}

/* ---- the registers ---- */

/* Fetch costs follow WAITCNT. With prefetch on, straight code runs at the sequential rate. */
void io_update_waits(void)
{
	static const u8 first[4] = { 4, 3, 2, 8 };
	u16 w = IO(WAITCNT);

	for (int r = 0; r < 16; r++) {
		int n16 = 1, s16_ = 1, n32 = 1, s32_ = 1;

		if (r == 2) {
			n16 = s16_ = 3;
			n32 = s32_ = 6;
		} else if (r >= 8 && r < 14) {
			int ws = (r - 8) >> 1;
			static const u8 second[3][2] = { { 2, 1 }, { 4, 1 }, { 8, 1 } };

			n16 = 1 + first[w >> (2 + 3 * ws) & 3];
			s16_ = 1 + second[ws][w >> (4 + 3 * ws) & 1];
			n32 = n16 + s16_;
			s32_ = 2 * s16_;
		} else if (r == 5 || r == 6) {
			n32 = s32_ = 2;
		}
		g.cost_n[1][r] = n16;
		g.cost_s[1][r] = s16_;
		g.cost_n[0][r] = n32;
		g.cost_s[0][r] = s32_;
	}
	g.costs_changed = 1;
}

u32 io_read(u32 off)
{
	u32 mask = read_mask(off);

	if (mask == OPEN) {
		if (g.in_dma)
			return (g.dma_bus >> 8 * (off & 2)) & 0xffff;
		find_pc();
		return fetch16(g.thumb ? g.r[15] : g.r[15] + (off & 2));
	}
	if (off >= TM0CNT_L && off < TM0CNT_L + 16) {
		int i = (off - TM0CNT_L) >> 2;

		return off & 2 ? g.timer[i].cnt : timer_count(i);
	}
	if (off == DISPSTAT || off == VCOUNT)
		video_look();
	else if (off < 0x60)
		video_sync();
	return IO(off) & mask;
}

void io_write(u32 off, u16 v, u16 mask)
{
	u16 *p = &IO(off), old;

	if (off < 0x60 || (off >= DMA0SAD && off < DMA0SAD + 48))
		video_sync();		/* lines up to now had the old one */
	old = *p;
	v = (old & ~mask) | (v & mask);
	if (off > VCOUNT && off < 0x60) {	/* video: many a line */
		*p = v;
		if (off >= BG2X && off < 0x40 && (off & 0xf) >= 8) {
			int i = (off - 0x20) >> 4, j = off >> 2 & 1;
			const u16 *r = &IO(off & ~2u);

			g.bg_ref[i][j] = (s32)((u32)(r[0] | r[1] << 16) << 4) >> 4;
		}
		return;
	}
	switch (off) {
	case DISPSTAT:
		if ((v ^ old) & 0xfff8) {
			video_look();		/* up to now it was the old one */
			*p = (*p & 7) | (v & 0xfff8);
			video_plan();
			poke();
		}
		return;
	case VCOUNT:
	case KEYINPUT:
		return;
	case FIFO_A: case FIFO_A + 2: case FIFO_B: case FIFO_B + 2:
		fifo_write((off - FIFO_A) >> 2, v, mask);
		return;
	case SOUNDCNT_H:
		timers_sync();
		if (v & 0x0800)
			g.fifo[0].count = 0;
		if (v & 0x8000)
			g.fifo[1].count = 0;
		*p = v & 0x770f;
		poke();
		return;
	case SOUNDCNT_X:
		timers_sync();
		*p = v & 0x80 ? 0x80 | (old & 0xf) : 0;
		if (!(v & 0x80)) {
			memset(&IO(0x60), 0, 0x22);
			sound_off();
		}
		poke();
		return;
	case IF:
		*p = old & ~(v & mask);
		return;
	case IE: case IME: case KEYCNT:
		*p = v;
		poke();
		return;
	case WAITCNT:
		*p = v & 0x5fff;
		g.waits_changed = 1;	/* costs are compiled in: it counts from the next edge */
		poke();
		return;
	case POSTFLG:
		if (mask & 0xff00) {	/* HALTCNT */
			g.halted = 1;
			g.edge = 1;	/* now: the next thing a real BIOS does is look for the interrupt it slept for */
			poke();
		}
		return;
	case SIOCNT:
		*p = v & ~0x80;		/* nobody at the other end */
		if ((v & 0x80) && !(v & 0x2000) && (v & 1)) {
			IO(SIODATA8) = IO(SIODATA32) = IO(SIODATA32 + 2) = 0xffff;
			if (v & 0x4000)
				irq_raise(IRQ_SERIAL);
		}
		return;
	}
	if (off >= TM0CNT_L && off < TM0CNT_L + 16) {
		int i = (off - TM0CNT_L) >> 2;

		if (off & 2)
			timer_control(i, ((g.timer[i].cnt & ~mask) | (v & mask)));
		else
		{
			timer_catch_up();
				g.timer[i].reload = (g.timer[i].reload & ~mask) | (v & mask);
			g.timers_changed = 1;
			poke();
		}
		return;
	}
	*p = v;
	if (off >= 0x60 && off < 0xa0)
		sound_write(off, old, mask);
	if (off >= DMA0SAD && off < DMA0SAD + 48) {
		int i = (off - DMA0SAD) / 12;
		u16 *cnt = &IO(DMA0SAD + i * 12 + 10), was = p == cnt ? old : *cnt;

		if (p == cnt)
			dma_control(i, old, v);
		if ((was & 0xb000) == 0xa000 || (*cnt & 0xb000) == 0xa000) {	/* each line's */
			video_plan();
			poke();
		}
	}
}
