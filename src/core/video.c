/* Software renderer, a line at a time. The reference for the PVR one. */
#include <string.h>
#include "gba.h"

#define W 240
enum { L_OBJ = 4, L_BACK = 5 };
#define SEMI 0x80000u	/* sprite that always blends */

/* The two front pixels: colour | layer << 16 | SEMI */
static u32 top[W], under[W];
static u8 window[W];	/* which layers show; bit 5: effects */
static struct { u16 col; u8 prio, semi; } obj[W];
static u8 obj_window[W];

static inline void push(int x, u32 col, unsigned layer)
{
	if (window[x] >> layer & 1) {
		under[x] = top[x];
		top[x] = col | layer << 16;
	}
}

static u8 bg_byte(u32 a) { return a < 0x10000 ? g.vram[a] : 0; }

static void bg_text(unsigned n, unsigned y)
{
	u16 cnt = IO(BG0CNT + n * 2), last = 0;
	u32 chars = (cnt >> 2 & 3) * 0x4000, map = (cnt >> 8 & 31) * 0x800, size = cnt >> 14;
	u32 mos = cnt & 0x40 ? IO(MOSAIC) : 0, mh = (mos & 15) + 1, mv = (mos >> 4 & 15) + 1;
	u32 hofs = IO(BG0HOFS + n * 4) & 511, yy = y - y % mv + (IO(BG0VOFS + n * 4) & 511);
	bool have = false;

	if (yy & 256 && size & 2)
		map += size == 3 ? 0x1000 : 0x800;
	map += (yy >> 3 & 31) * 64;
	for (u32 x = 0; x < W; x++) {
		u32 xx = x + hofs, e, px, fx, fy, col;

		if (x % mh) {
			if (have)
				push(x, last, n);
			continue;
		}
		e = map + (xx >> 3 & 31) * 2 + (xx & 256 && size & 1 ? 0x800 : 0);
		e = bg_byte(e) | bg_byte(e + 1) << 8;
		fx = e & 0x400 ? 7 - (xx & 7) : xx & 7;
		fy = e & 0x800 ? 7 - (yy & 7) : yy & 7;
		if (cnt & 0x80) {
			px = col = bg_byte(chars + (e & 0x3ff) * 64 + fy * 8 + fx);
		} else {
			px = bg_byte(chars + (e & 0x3ff) * 32 + fy * 4 + fx / 2) >> 4 * (fx & 1) & 15;
			col = (e >> 12) * 16 + px;
		}
		have = px;
		if (px)
			push(x, last = g.pal[col] & 0x7fff, n);
	}
}

/* Tiled in modes 1 and 2, a bitmap in 3 to 5 */
static void bg_affine(unsigned n, unsigned y, unsigned mode)
{
	const u16 *reg = &IO(BG2PA + (n - 2) * 0x10);
	u16 cnt = IO(BG0CNT + n * 2);
	u32 chars = (cnt >> 2 & 3) * 0x4000, map = (cnt >> 8 & 31) * 0x800;
	u32 mos = cnt & 0x40 ? IO(MOSAIC) : 0, mh = (mos & 15) + 1, back = y % ((mos >> 4 & 15) + 1);
	s32 pa = (s16)reg[0], pb = (s16)reg[1], pc = (s16)reg[2], pd = (s16)reg[3];
	s32 rx = g.bg_ref[n - 2][0] - pb * (s32)back, ry = g.bg_ref[n - 2][1] - pd * (s32)back;
	s32 w = 128 << (cnt >> 14), h = w;
	u32 page = mode >= 4 && (IO(DISPCNT) & 0x10) ? 0xa000 : 0;

	if (mode >= 3) {
		w = mode == 5 ? 160 : 240;
		h = mode == 5 ? 128 : 160;
	}
	for (s32 x = 0; x < W; x++) {
		s32 k = x - x % (s32)mh, tx = (rx + pa * k) >> 8, ty = (ry + pc * k) >> 8;
		u32 i;

		if (mode < 3 && (cnt & 0x2000)) {
			tx &= w - 1;
			ty &= h - 1;
		} else if (tx < 0 || ty < 0 || tx >= w || ty >= h) {
			continue;
		}
		i = ty * w + tx;
		if (mode == 3 || mode == 5) {
			push(x, *(u16 *)(g.vram + page + i * 2) & 0x7fff, n);
			continue;
		}
		if (mode == 4)
			i = g.vram[page + i];
		else
			i = bg_byte(chars + bg_byte(map + (ty >> 3) * (w >> 3) + (tx >> 3)) * 64 +
				    (ty & 7) * 8 + (tx & 7));
		if (i)
			push(x, g.pal[i] & 0x7fff, n);
	}
}

static void sprites(unsigned y, unsigned mode)
{
	static const u8 sizes[3][4][2] = {
		{ { 8, 8 }, { 16, 16 }, { 32, 32 }, { 64, 64 } },
		{ { 16, 8 }, { 32, 8 }, { 32, 16 }, { 64, 32 } },
		{ { 8, 16 }, { 8, 32 }, { 16, 32 }, { 32, 64 } },
	};
	bool linear = IO(DISPCNT) & 0x40;
	u32 mos = IO(MOSAIC) >> 8, mh = (mos & 15) + 1, mv = (mos >> 4 & 15) + 1;

	for (int i = 0; i < 128; i++) {
		const u16 *o = &g.oam[i * 4];
		u16 a0 = o[0], a1 = o[1], a2 = o[2];
		bool affine = a0 & 0x100, big = a0 & 0x200, deep = a0 & 0x2000;
		s32 w, h, bw, bh, sx, sy, pa = 256, pb = 0, pc = 0, pd = 256;
		u32 kind = a0 >> 10 & 3, tile = a2 & 0x3ff, prio = a2 >> 10 & 3, stride;

		if ((!affine && big) || a0 >> 14 == 3 || kind == 3)
			continue;
		w = bw = sizes[a0 >> 14][a1 >> 14][0];
		h = bh = sizes[a0 >> 14][a1 >> 14][1];
		if (affine && big) {
			bw *= 2;
			bh *= 2;
		}
		sy = a0 & 0xff;
		if (sy + bh > 256)
			sy -= 256;
		if ((s32)y < sy || (s32)y >= sy + bh)
			continue;
		sx = (s32)((u32)(a1 & 0x1ff) << 23) >> 23;
		sy = (a0 & 0x1000 ? (s32)(y - y % mv) : (s32)y) - sy;
		if (sy < 0)
			sy = 0;
		if (affine) {
			const u16 *m = &g.oam[(a1 >> 9 & 31) * 16 + 3];

			pa = (s16)m[0];
			pb = (s16)m[4];
			pc = (s16)m[8];
			pd = (s16)m[12];
		}
		if (deep && !linear)
			tile &= ~1u;
		stride = linear ? (u32)w >> 3 << deep : 32;
		for (s32 bx = 0; bx < bw; bx++) {
			s32 x = sx + bx, k = bx, tx, ty;
			u32 t, px, col;

			if (x < 0 || x >= W)
				continue;
			if (a0 & 0x1000) {
				k = x - x % (s32)mh - sx;
				if (k < 0)
					k = 0;
			}
			if (affine) {
				tx = ((pa * (k - bw / 2) + pb * (sy - bh / 2)) >> 8) + w / 2;
				ty = ((pc * (k - bw / 2) + pd * (sy - bh / 2)) >> 8) + h / 2;
				if (tx < 0 || ty < 0 || tx >= w || ty >= h)
					continue;
			} else {
				tx = a1 & 0x1000 ? w - 1 - k : k;
				ty = a1 & 0x2000 ? h - 1 - sy : sy;
			}
			t = (tile + (ty >> 3) * stride + (tx >> 3 << deep)) & 0x3ff;
			if (mode >= 3 && t < 512)
				continue;
			t = 0x10000 + t * 32;
			if (deep) {
				px = col = g.vram[t + (ty & 7) * 8 + (tx & 7)];
			} else {
				px = g.vram[t + (ty & 7) * 4 + (tx & 7) / 2] >> 4 * (tx & 1) & 15;
				col = (a2 >> 12) * 16 + px;
			}
			if (kind == 2) {
				obj_window[x] |= !!px;
			} else if (prio < obj[x].prio) {
				/* a see-through pixel in front still lends its priority */
				if (px) {
					obj[x].col = g.pal[256 + col] & 0x7fff;
					obj[x].prio = prio;
					obj[x].semi = kind == 1;
				}
			}
		}
	}
}

static bool in_range(unsigned p, u16 reg)
{
	unsigned a = reg >> 8, b = reg & 0xff;

	return a <= b ? p >= a && p < b : p >= a || p < b;
}

static void windows(unsigned y, u16 disp)
{
	u8 out = IO(WINOUT) & 0x3f;

	if (!(disp & 0xe000)) {
		memset(window, 0x3f, W);
		return;
	}
	for (int x = 0; x < W; x++)
		window[x] = (disp & 0x8000) && obj_window[x] ? IO(WINOUT) >> 8 & 0x3f : out;
	for (int i = 1; i >= 0; i--) {
		if (!(disp >> (13 + i) & 1) || !in_range(y, IO(WIN0V + i * 2)))
			continue;
		for (int x = 0; x < W; x++)
			if (in_range(x, IO(WIN0H + i * 2)))
				window[x] = IO(WININ) >> 8 * i & 0x3f;
	}
}

static u32 mix(u32 a, u32 b, u32 ea, u32 eb)
{
	u32 r = 0;

	for (int s = 0; s < 15; s += 5) {
		u32 v = ((a >> s & 31) * ea + (b >> s & 31) * eb) >> 4;

		r |= (v > 31 ? 31 : v) << s;
	}
	return r;
}

static u32 cap(u32 v) { return v > 16 ? 16 : v; }

static void compose(u16 *out)
{
	u16 cnt = IO(BLDCNT);
	u32 ea = cap(IO(BLDALPHA) & 31), eb = cap(IO(BLDALPHA) >> 8 & 31), ey = cap(IO(BLDY) & 31);

	for (int x = 0; x < W; x++) {
		u32 t = top[x], u = under[x], lt = t >> 16 & 7, lu = u >> 16 & 7, effect = cnt >> 6 & 3;
		bool first = cnt >> lt & 1, second = cnt >> (8 + lu) & 1;

		if (t & SEMI && second)
			t = mix(t, u, ea, eb);
		else if (!(window[x] & 0x20) || !first)
			;
		else if (effect == 1 && second)
			t = mix(t, u, ea, eb);
		else if (effect == 2)
			t = mix(t, 0x7fff, 16 - ey, ey);
		else if (effect == 3)
			t = mix(t, 0, 16 - ey, 0);
		out[x] = t & 0x7fff;
	}
}

void video_line(unsigned y)
{
	u16 disp = IO(DISPCNT);
	unsigned mode = disp & 7;

	if (disp & 0x80) {
		memset(g.fb[y], 0xff, sizeof(g.fb[y]));
		return;
	}
	memset(obj_window, 0, sizeof(obj_window));
	for (int x = 0; x < W; x++) {
		top[x] = (g.pal[0] & 0x7fff) | L_BACK << 16;
		under[x] = 0x7fff0000;	/* layer 7: blends with nothing */
		obj[x].prio = 4;
	}
	if (disp & 0x1000)
		sprites(y, mode);
	windows(y, disp);

	for (int p = 3; p >= 0; p--) {
		for (int n = 3; n >= 0; n--) {
			if (!(disp >> (8 + n) & 1) || (IO(BG0CNT + n * 2) & 3) != p)
				continue;
			if (mode == 0 || (mode == 1 && n < 2))
				bg_text(n, y);
			else if ((n == 2 && mode <= 5) || (n == 3 && mode == 2))
				bg_affine(n, y, mode);
		}
		for (int x = 0; x < W; x++)
			if (obj[x].prio == p && (window[x] >> L_OBJ & 1)) {
				under[x] = top[x];
				top[x] = obj[x].col | L_OBJ << 16 | (obj[x].semi ? SEMI : 0);
			}
	}
	compose(g.fb[y]);
}
