/* The BIOS calls, natively. The only ARM code here is what an interrupt has to run. */
#include <math.h>
#include <stdio.h>
#include <string.h>
#include "gba.h"

#define R g.r
#define IRQ_FLAGS 0x03007ff8
#define LOGO 0x9e1e78ba	/* FNV-1a of the header's logo */

static s16 sine[256];

void bios_init(void)
{
	static const u32 irq[] = {
		0xe92d500f,	/* stmfd sp!, {r0-r3, r12, lr} */
		0xe3a00301,	/* mov   r0, #0x04000000 */
		0xe28fe000,	/* add   lr, pc, #0 */
		0xe510f004,	/* ldr   pc, [r0, #-4]  ; 03007ffc, mirrored */
		0xe8bd500f,	/* ldmfd sp!, {r0-r3, r12, lr} */
		0xe25ef004,	/* subs  pc, lr, #4 */
		0, 0xe55ec002,	/* what the bus holds after returning */
	};

	g.bios[0x18 / 4] = 0xea000042;	/* b 0x128 */
	memcpy(&g.bios[0x128 / 4], irq, sizeof(irq));
	g.bios_bus = 0xe129f000;
	for (int i = 0; i < 256; i++)
		sine[i] = (s16)(sin(i * 3.14159265358979323846 / 128) * 16384);
}

/* ---- a real one's start-up ---- */

const u8 *bios_rom;
bool bios_logo = true;

bool bios_boots(void)
{
	const u8 *h = rom_page(0);
	u32 hash = 0x811c9dc5;
	u8 sum = 0x19;

	if (!bios_rom || !bios_logo)
		return false;
	for (int i = 4; i < 0x9c; i++)	/* the logo */
		hash = (hash ^ h[i]) * 0x01000193;
	for (int i = 0xa0; i <= 0xbd; i++)
		sum += h[i];
	return hash == LOGO && !sum;
}

/* From here on the calls are ours */
void bios_done(void)
{
	g.booting = 0;
	bios_init();
}

/* ---- maths ---- */

static void divide(s32 num, s32 den)
{
	if (!den) {
		R[0] = num < 0 ? -1 : 1;
		R[1] = num;
		R[3] = 1;
	} else if (num == INT32_MIN && den == -1) {
		R[0] = R[3] = 0x80000000;
		R[1] = 0;
	} else {
		s32 q = num / den;

		R[0] = q;
		R[1] = num % den;
		R[3] = q < 0 ? -q : q;
	}
}

static u32 square_root(u32 v)
{
	u32 r = 0;

	for (u32 bit = 0x8000; bit; bit >>= 1)
		if ((r | bit) * (r | bit) <= v)
			r |= bit;
	return r;
}

/* The BIOS's polynomial, digit for digit */
static s32 arctan(s32 t, s32 *r1, s32 *r3)
{
	static const s16 k[] = { 0x390, 0x91c, 0xfb6, 0x16aa, 0x2081, 0x3651 };
	s32 a = -((s32)((u32)t * (u32)t) >> 14), b = 0xa9;

	for (int i = 0; i < 6; i++)
		b = ((b * a) >> 14) + k[i];
	b = ((b * a) >> 14) + 0xa2f9;
	if (r1)
		*r1 = a;
	if (r3)
		*r3 = b;
	return (s32)((u32)t * (u32)b) >> 16;
}

static u32 arctan2(s32 x, s32 y, s32 *r1)
{
	if (!y)
		return x >= 0 ? 0 : 0x8000;
	if (!x)
		return y >= 0 ? 0x4000 : 0xc000;
	if (y >= 0) {
		if (x >= 0 && x >= y)
			return arctan((y << 14) / x, r1, NULL);
		if (x < 0 && -x >= y)
			return arctan((y << 14) / x, r1, NULL) + 0x8000;
		return 0x4000 - arctan((x << 14) / y, r1, NULL);
	}
	if (x <= 0 && -x > -y)
		return arctan((y << 14) / x, r1, NULL) + 0x8000;
	if (x > 0 && x >= -y)
		return arctan((y << 14) / x, r1, NULL) + 0x10000;
	return 0xc000 - arctan((x << 14) / y, r1, NULL);
}

static void bg_affine_set(u32 src, u32 dst, u32 n)
{
	for (; n; n--, src += 20, dst += 16) {
		s32 cx = rd32(src), cy = rd32(src + 4);
		s16 dx = rd16(src + 8), dy = rd16(src + 10), sx = rd16(src + 12), sy = rd16(src + 14);
		u8 t = rd16(src + 16) >> 8;
		s32 sn = sine[t], cs = sine[(t + 64) & 255];
		s16 pa = (cs * sx) >> 14, pb = -((sn * sx) >> 14), pc = (sn * sy) >> 14, pd = (cs * sy) >> 14;

		wr16(dst, pa);
		wr16(dst + 2, pb);
		wr16(dst + 4, pc);
		wr16(dst + 6, pd);
		wr32(dst + 8, cx - (pa * dx + pb * dy));
		wr32(dst + 12, cy - (pc * dx + pd * dy));
	}
}

static void obj_affine_set(u32 src, u32 dst, u32 n, u32 step)
{
	for (; n; n--, src += 8, dst += step * 4) {
		s16 sx = rd16(src), sy = rd16(src + 2);
		u8 t = rd16(src + 4) >> 8;
		s32 sn = sine[t], cs = sine[(t + 64) & 255];

		wr16(dst, (cs * sx) >> 14);
		wr16(dst + step, -((sn * sx) >> 14));
		wr16(dst + step * 2, (sn * sy) >> 14);
		wr16(dst + step * 3, (cs * sy) >> 14);
	}
}

/* ---- copies and decompression ---- */

static void cpu_set(u32 src, u32 dst, u32 ctl, bool fast)
{
	u32 n = ctl & 0x1fffff, step = fast || (ctl >> 26 & 1) ? 4 : 2;
	bool fill = ctl >> 24 & 1;

	if (fast)
		n = (n + 7) & ~7u;
	if (!(src & 0x0e000000))
		return;
	g.left -= n * 2;
	for (; n; n--, dst += step, src += fill ? 0 : step) {
		if (step == 4)
			wr32(dst, rd32(src));
		else
			wr16(dst, src >> 25 == 7 ? rd16(src) : rd16(src) >> 8 * (src & 1));	/* as ldrh does */
	}
}

/* Bytes out, in halfwords when the destination is VRAM */
struct out {
	u32 at, end;
	bool vram;
	u8 low;
};

static void put(struct out *o, u8 v)
{
	if (!o->vram)
		wr8(o->at, v);
	else if (o->at & 1)
		wr16(o->at - 1, o->low | v << 8);
	else
		o->low = v;
	o->at++;
}

static u8 get_back(struct out *o, u32 at)
{
	return o->vram && (o->at & 1) && at == o->at - 1 ? o->low : rd8(at);
}

static struct out out_for(u32 *src, u32 dst, bool vram)
{
	u32 size = rd32(*src) >> 8;

	*src += 4;
	g.left -= size * 2;
	return (struct out){ dst, dst + size, vram, 0 };
}

static void lz77(u32 src, u32 dst, bool vram)
{
	struct out o = out_for(&src, dst, vram);

	while (o.at < o.end) {
		u8 flags = rd8(src++);

		for (int i = 0; i < 8 && o.at < o.end; i++, flags <<= 1) {
			if (flags & 0x80) {
				u32 b = rd8(src) << 8 | rd8(src + 1), n = (b >> 12) + 3;
				u32 back = (b & 0xfff) + 1;

				src += 2;
				for (; n && o.at < o.end; n--)
					put(&o, get_back(&o, o.at - back));
			} else {
				put(&o, rd8(src++));
			}
		}
	}
}

static void run_length(u32 src, u32 dst, bool vram)
{
	struct out o = out_for(&src, dst, vram);

	while (o.at < o.end) {
		u8 f = rd8(src++);
		u32 n = f & 0x80 ? (f & 0x7f) + 3 : f + 1;

		for (; n && o.at < o.end; n--)
			put(&o, rd8(f & 0x80 ? src : src++));
		if (f & 0x80)
			src++;
	}
}

static void huffman(u32 src, u32 dst)
{
	u32 head = rd32(src), size = head >> 8, bits = head & 15, tree = src + 5, node = tree;
	u32 word = 0, have = 0, end = dst + size;

	if (!bits)
		return;
	g.left -= size * 4;
	src += 4 + (rd8(src + 4) + 1) * 2;
	while (dst < end) {
		u32 data = rd32(src);

		src += 4;
		for (int i = 0; i < 32 && dst < end; i++, data <<= 1) {
			u8 n = rd8(node);
			u32 right = data >> 31, next = (node & ~1u) + (n & 0x3f) * 2 + 2 + right;

			if (!(n & (right ? 0x40 : 0x80))) {
				node = next;
				continue;
			}
			word |= (rd8(next) & ((1u << bits) - 1)) << have;
			have += bits;
			node = tree;
			if (have >= 32) {
				wr32(dst, word);
				dst += 4;
				word = have = 0;
			}
		}
	}
}

static void unfilter(u32 src, u32 dst, unsigned size, bool vram)
{
	struct out o = out_for(&src, dst, vram);
	u16 v = 0;

	if (size == 2) {
		for (; o.at < o.end; o.at += 2, src += 2)
			wr16(o.at, v += rd16(src));
		return;
	}
	while (o.at < o.end)
		put(&o, v += rd8(src++));
}

static void bit_unpack(u32 src, u32 dst, u32 info)
{
	u32 n = rd16(info), sw = rd8(info + 2), dw = rd8(info + 3), off = rd32(info + 4);
	u32 word = 0, have = 0;
	bool zero = off >> 31;

	if (!sw || !dw || sw > 8 || dw > 32)
		return;
	off &= 0x7fffffff;
	g.left -= n * 8;
	for (; n; n--) {
		u32 b = rd8(src++);

		for (u32 i = 0; i < 8; i += sw) {
			u32 v = b >> i & ((1u << sw) - 1);

			if (v || zero)
				v += off;
			word |= v << have;
			have += dw;
			if (have >= 32) {
				wr32(dst, word);
				dst += 4;
				word = have = 0;
			}
		}
	}
}

/* ---- system ---- */

static void soft_reset(void)
{
	bool ram = g.iwram[0x7ffa];

	memset(g.iwram + 0x7e00, 0, 0x200);
	memset(R, 0, sizeof(R));
	cpu_set_cpsr(MODE_SYS);
	memset(g.bank, 0, sizeof(g.bank));
	g.bank[2][0] = 0x03007fa0;
	g.bank[3][0] = 0x03007fe0;
	R[13] = 0x03007f00;
	cpu_jump(ram ? 0x02000000 : 0x08000000);
}

static void register_ram_reset(u32 what)
{
	static const u16 set[] = { BG2PA, BG2PA + 6, BG3PA, BG3PA + 6 };

	video_sync();
	IO(DISPCNT) = 0x80;
	if (what & 0x01)
		memset(g.ewram, 0, sizeof(g.ewram));
	if (what & 0x02)
		memset(g.iwram, 0, 0x7e00);
	if (what & 0x04) {
		memset(g.pal, 0, sizeof(g.pal));
		g.pal_stamp = video_time;
	}
	if (what & 0x08) {
		memset(g.vram, 0, sizeof(g.vram) + sizeof(g.vram_again));
		for (u32 i = 0; i < sizeof(g.vram); i += 32)
			vram_touch(i);
	}
	if (what & 0x10)
		memset(g.oam, 0, sizeof(g.oam));
	if (what & 0x20) {
		for (u32 r = 0x120; r < 0x12c; r += 2)
			io_write(r, 0, 0xffff);
		io_write(RCNT, 0x8000, 0xffff);
	}
	if (what & 0x40) {
		io_write(SOUNDCNT_X, 0, 0xffff);
		io_write(SOUNDCNT_H, 0x880e, 0xffff);
		io_write(SOUNDBIAS, 0x200, 0xffff);
		memset(&IO(0x90), 0, 16);
	}
	if (what & 0x80) {
		for (u32 r = DISPSTAT; r < 0x60; r += 2)
			io_write(r, 0, 0xffff);
		for (u32 r = DMA0SAD; r < 0x110; r += 2)
			io_write(r, 0, 0xffff);
		for (int i = 0; i < 4; i++)
			io_write(set[i], 0x100, 0xffff);
		io_write(IE, 0, 0xffff);
		io_write(IF, 0xffff, 0xffff);
		io_write(IME, 0, 0xffff);
		io_write(WAITCNT, 0, 0xffff);
	}
	video_plan();
	poke();
}

/* Sleeps until the game's handler has flagged one of the interrupts. Meanwhile the SWI stays
 * the next instruction, so the handler returns to it and it looks again. */
static void intr_wait(bool discard, u16 want, u32 swi_pc)
{
	u16 seen = rd16(IRQ_FLAGS);
	bool first = g.wait_pc != swi_pc;

	if (first && discard) {
		seen &= ~want;
		wr16(IRQ_FLAGS, seen);
	}
	if (seen & want) {
		wr16(IRQ_FLAGS, seen & ~want);
		g.wait_pc = 0;
		return;
	}
	g.wait_pc = swi_pc;
	g.pc = swi_pc;
	IO(IME) = 1;
	g.halted = 1;
	poke();
}

static void midi_key_to_freq(u32 wave, u32 key, u32 fine)
{
	R[0] = (u32)(rd32(wave + 4) / pow(2, (180.0 - key - fine / 256.0) / 12));
}

void bios_swi(unsigned n, u32 swi_pc)
{
	s32 r1 = R[1], r3 = R[3];

	if (g.booting) {
		cpu_swi();
		return;
	}
	g.left -= 40;
	g.bios_bus = 0xe3a02004;
	switch (n) {
	case 0x00: soft_reset(); break;
	case 0x01: register_ram_reset(R[0]); break;
	case 0x02:
	case 0x03: g.halted = 1; poke(); break;
	case 0x04: intr_wait(R[0], R[1], swi_pc); break;
	case 0x05: intr_wait(true, IRQ_VBLANK, swi_pc); break;
	case 0x06: divide(R[0], R[1]); break;
	case 0x07: divide(R[1], R[0]); break;
	case 0x08: R[0] = square_root(R[0]); break;
	case 0x09:
		R[0] = arctan(R[0], &r1, &r3);
		R[1] = r1;
		R[3] = r3;
		break;
	case 0x0a:
		R[0] = arctan2(R[0], R[1], &r1) & 0xffff;
		R[1] = r1;
		R[3] = 0x170;
		break;
	case 0x0b: cpu_set(R[0], R[1], R[2], false); break;
	case 0x0c: cpu_set(R[0], R[1], R[2], true); break;
	case 0x0d: R[0] = 0xbaae187f; R[1] = 1; R[3] = 0x4000; break;
	case 0x0e: bg_affine_set(R[0], R[1], R[2]); break;
	case 0x0f: obj_affine_set(R[0], R[1], R[2], R[3]); break;
	case 0x10: bit_unpack(R[0], R[1], R[2]); break;
	case 0x11: lz77(R[0], R[1], false); break;
	case 0x12: lz77(R[0], R[1], true); break;
	case 0x13: huffman(R[0], R[1]); break;
	case 0x14: run_length(R[0], R[1], false); break;
	case 0x15: run_length(R[0], R[1], true); break;
	case 0x16: unfilter(R[0], R[1], 1, false); break;
	case 0x17: unfilter(R[0], R[1], 1, true); break;
	case 0x18: unfilter(R[0], R[1], 2, false); break;
	case 0x19: IO(SOUNDBIAS) = (IO(SOUNDBIAS) & 0xfc00) | (R[0] ? 0x200 : 0); break;
	case 0x1f: midi_key_to_freq(R[0], R[1], R[2]); break;
	default: {
		char msg[48];

		snprintf(msg, sizeof(msg), "bios: SWI %02x not done, from %08x", n, (unsigned)swi_pc);
		gba_log(msg);
	}
	}
}
