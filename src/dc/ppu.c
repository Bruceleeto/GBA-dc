/* GBA video on the PVR.
 *
 * Each line only notes its registers. After line 159:
 *  - Every background map in use is a cached 8bpp texture. A GBA tile is 64 consecutive
 *    bytes of it, resent only when the tile or its map entry was written (vram_stamp).
 *  - Sprite memory is mirrored as two sprite sheets, 4bpp and 8bpp, tile for tile.
 *  - Lines with the same registers form bands; a layer is a quad per band and window span,
 *    or a quad per line where rotation/scaling changes line by line.
 *  - Priority is depth. Colour 0 is dropped by the punch-through list's alpha test.
 *  - Blended layers go in the translucent list, back to front: colour x EVA + screen x EVB.
 *  - A window made of sprites: their shapes go in front of everything, in the colour behind it all, and leave
 *    their depth. What shows inside follows in the translucent list, only where the depth is exactly that.
 *
 * The GBA's 240x160 are drawn into a texture (screen) and that goes on the TV as one quad, any
 * size: layers cost the same however big the picture is.
 *
 * PVR palette: 0 BG 16-colour (every 16th entry clear), 256 BG 256-colour, 512 and 768 the
 * same for sprites. 16-colour tiles have their palette number put into the texels. */
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <arch/timer.h>
#include <dc/pvr.h>
#include <dc/sq.h>
#include "core/gba.h"
#include "ppu.h"

#ifndef PVRCHECK
#include <dc/asic.h>
#include <kos/thread.h>
#else
u64 timer_us_gettime64(void);	/* not in the PC headers */
#endif

#ifndef PVR_PT_ALPHA_REF
#define PVR_PT_ALPHA_REF 0x011c
#endif

enum { BLOCK = 64 };

struct ui_size pvr_view = { "", 2, 2, 80, 80, false };
void (*pvr_over)(bool translucent);

/* ---- what each line looked like ---- */

/* Most lines have the same registers as the one above and share its copy: one for each would
 * fill the whole data cache */
#define L(y, reg) (looks[look_of[y]].io[(reg) >> 1])
static union look_regs { u16 io[0x2c]; u32 w[0x2c / 2]; } looks[160];
static u8 look_of[160];
static unsigned nlooks;
static s32 refs[160][2][2];
static u16 backs[160];	/* palette entry 0, behind it all: games draw skies by changing it line by line */

/* What differs from the line above. BG n: CH_BG << n, and CH_AFF << (n - 2) */
enum { CH_DISP = 1, CH_WIN = 2, CH_BLEND = 4, CH_BG = 8, CH_AFF = 0x80, CH_BACK = 0x200 };
static u16 changed[160];

unsigned pvr_missing;
u32 pvr_waited;
struct pvr_times pvr_times;

static bool in_range(unsigned p, u16 reg)
{
	unsigned a = reg >> 8, b = reg & 0xff;

	return a <= b ? p >= a && p < b : p >= a || p < b;
}

static bool differ(unsigned y, unsigned reg, unsigned bytes)
{
	return memcmp(&L(y, reg), &L(y - 1, reg), bytes);
}

static void find_changes(void)
{
	changed[0] = 0xffff;
	for (unsigned y = 1; y < 160; y++) {
		bool same = look_of[y] == look_of[y - 1];
		u16 c = 0;

		if (backs[y] != backs[y - 1])
			c |= CH_BACK;
		if (!same) {
			if (differ(y, DISPCNT, 2))
				c |= CH_DISP;
			if (differ(y, WIN0H, 12))
				c |= CH_WIN;
			if (differ(y, BLDCNT, 6))
				c |= CH_BLEND;
			for (int n = 0; n < 4; n++)
				if (differ(y, BG0CNT + n * 2, 2) || differ(y, BG0HOFS + n * 4, 4))
					c |= CH_BG << n;
		}
		for (int i = 0; i < 2; i++)
			if (L(y, DISPCNT) >> (13 + i) & 1 &&
			    in_range(y, L(y, WIN0V + i * 2)) != in_range(y - 1, L(y, WIN0V + i * 2)))
				c |= CH_WIN;
		for (int i = 0; i < 2; i++) {
			const s32 *r = refs[y][i], *q = refs[y - 1][i];
			const s16 *m = (const s16 *)&L(y, BG2PA + i * 16);

			if ((!same && differ(y, BG2PA + i * 16, 8)) || r[0] != q[0] + m[1] || r[1] != q[1] + m[3])
				c |= CH_AFF << i;
		}
		changed[y] = c;
	}
}

static unsigned band_end(unsigned y, u16 mask)
{
	while (++y < 160 && !(changed[y] & mask))
		;
	return y;
}

struct span { u8 x0, x1, show, out; };	/* show: as WININ, bits 0-3 BGs, 4 sprites, 5 effects. out: of windows 0 and 1 */

/* 0 punch-through, 1 translucent, 2 inside the sprites' window, 3 that window's shape */
static int pass;

static unsigned find_spans(unsigned y, struct span *s)
{
	u16 disp = L(y, DISPCNT);
	u8 cut[6] = { 0, 240 };
	unsigned cuts = 2, n = 0;

	if (pass >= 2 && !(disp & 0x8000))
		return 0;
	if (!(disp & 0xe000)) {
		*s = (struct span){ 0, 240, 0x3f, true };
		return 1;
	}
	for (int i = 0; i < 2; i++) {
		u16 h = L(y, WIN0H + i * 2);

		if (!(disp >> (13 + i) & 1) || !in_range(y, L(y, WIN0V + i * 2)))
			continue;
		for (int k = 0; k < 16; k += 8) {
			unsigned v = h >> k & 0xff, at = cuts++;

			for (v = v > 240 ? 240 : v; cut[at - 1] > v; at--)
				cut[at] = cut[at - 1];
			cut[at] = v;
		}
	}
	for (unsigned c = 0; c + 1 < cuts; c++) {
		u8 show = L(y, WINOUT) >> (pass >= 2 ? 8 : 0) & 0x3f;
		bool out = true;

		if (cut[c] == cut[c + 1])
			continue;
		for (int i = 1; i >= 0; i--)
			if (disp >> (13 + i) & 1 && in_range(y, L(y, WIN0V + i * 2)) &&
			    in_range(cut[c], L(y, WIN0H + i * 2)))
				show = L(y, WININ) >> 8 * i & 0x3f, out = false;
		if (pass >= 2 && !out)
			continue;
		if (n && s[n - 1].show == show && s[n - 1].out == out && s[n - 1].x1 == cut[c])
			s[n - 1].x1 = cut[c + 1];
		else
			s[n++] = (struct span){ cut[c], cut[c + 1], show, out };
	}
	return n;
}

/* ---- textures ---- */

static u32 *vram_sq;	/* the store queues, aimed at VRAM */

static u32 *texel(pvr_ptr_t tex, u32 off)
{
	return vram_sq + ((((uintptr_t)tex & 0xffffff) + off) >> 2);
}

/* x and y bits alternate, y first */
static u32 spread(u32 v)
{
	v = (v | v << 8) & 0x00ff00ff;
	v = (v | v << 4) & 0x0f0f0f0f;
	v = (v | v << 2) & 0x33333333;
	return (v | v << 1) & 0x55555555;
}

/* Where a tile goes in a w x h tile texture, in tiles */
static u32 tile_at(u32 x, u32 y, u32 w, u32 h)
{
	u32 m = w < h ? w : h;

	return (spread(x & (m - 1)) << 1 | spread(y & (m - 1))) + (x / m + y / m) * m * m;
}

static inline u32 pair4(u32 a, u32 b, u32 add)
{
	return ((a & 15) | (b & 15) << 8 | (a & 0xf0) << 12 | (b & 0xf0) << 20) + add;
}

static inline u32 pair8(u32 a, u32 b)
{
	return (a & 0xff) | (b & 0xff) << 8 | (a & 0xff00) << 8 | b >> 8 << 24;
}

static u32 nibbles_back(u32 v)
{
	v = __builtin_bswap32(v);
	return (v >> 4 & 0x0f0f0f0f) | (v & 0x0f0f0f0f) << 4;
}

/* An 8x8 tile as 8bpp texels: two store queue lines, each a 4x8 half */
static void put_tile4(u32 *d, const u32 *src, u32 entry)
{
	u32 add = (entry >> 12) * 0x10101010u, flip = entry & 0x800 ? 7 : 0, r[8];

	for (int y = 0; y < 8; y++)
		r[y] = entry & 0x400 ? nibbles_back(src[y ^ flip]) : src[y ^ flip];
	for (int x = 0; x < 32; x += 16, d += 8) {
		for (int y = 0; y < 8; y += 4) {
			u32 *o = d + y;

			o[0] = pair4(r[y] >> x, r[y + 1] >> x, add);
			o[1] = pair4(r[y + 2] >> x, r[y + 3] >> x, add);
			o[2] = pair4(r[y] >> (x + 8), r[y + 1] >> (x + 8), add);
			o[3] = pair4(r[y + 2] >> (x + 8), r[y + 3] >> (x + 8), add);
		}
		sq_flush(d);
	}
}

static void put_tile8(u32 *d, const u8 *src, u32 stride, u32 entry)
{
	u32 flip = entry & 0x800 ? 7 : 0, r[8][2];

	for (int y = 0; y < 8; y++) {
		const u32 *s = (const u32 *)(src + (y ^ flip) * stride);

		r[y][0] = entry & 0x400 ? __builtin_bswap32(s[1]) : s[0];
		r[y][1] = entry & 0x400 ? __builtin_bswap32(s[0]) : s[1];
	}
	for (int x = 0; x < 2; x++, d += 8) {
		for (int y = 0; y < 8; y += 4) {
			u32 *o = d + y;

			o[0] = pair8(r[y][x], r[y + 1][x]);
			o[1] = pair8(r[y + 2][x], r[y + 3][x]);
			o[2] = pair8(r[y][x] >> 16, r[y + 1][x] >> 16);
			o[3] = pair8(r[y + 2][x] >> 16, r[y + 3][x] >> 16);
		}
		sq_flush(d);
	}
}

static inline bool newer(u32 unit, u32 than)
{
	return (s32)(g.vram_stamp[unit] - than) > 0;
}

/* Of the 2 KB from here */
static inline bool block_newer(u32 block, u32 than)
{
	return (s32)(g.vram_block[block] - than) > 0;
}

static bool any_newer(u32 unit, u32 count, u32 than)
{
	for (u32 end = unit + count; unit < end; ) {
		u32 stop = (unit | 63) + 1;

		if (stop > end)
			stop = end;
		if (block_newer(unit / 64, than))
			for (u32 u = unit; u < stop; u++)
				if (newer(u, than))
					return true;
		unit = stop;
	}
	return false;
}

/* A background as a texture, by everything in BGCNT that decides its pixels */
enum { TEXT = 1, AFFINE, MODE3, MODE4, MODE5 };
struct layer {
	pvr_ptr_t tex;
	u32 cap, key;
	u32 synced;		/* video_time when it was last right; 0: never */
	u32 used;
	u16 w, h;		/* pixels */
	pvr_poly_hdr_t hdr[4];	/* punch-through, translucent, and in the sprites' window: solid, blended */
};
#define BIG 2
static struct layer pool[8];
static pvr_ptr_t sheet4, sheet8[2];	/* 256-colour sprites may start halfway into a tile: the second is for those */
static u32 synced4, synced8[2];
static pvr_poly_hdr_t obj_hdr[18][4];	/* by palette; 16, 17: 256 colours */
static pvr_poly_hdr_t flat_hdr;

static void make_hdr(pvr_poly_hdr_t *h, pvr_ptr_t tex, u32 fmt, u32 w, u32 hh)
{
	for (int i = 0; i < 4; i++) {
		bool tr = i > 0;
		pvr_poly_cxt_t c;

		pvr_poly_cxt_txr(&c, tr ? PVR_LIST_TR_POLY : PVR_LIST_PT_POLY, fmt, w, hh, tex, PVR_FILTER_NONE);
		c.gen.culling = PVR_CULLING_NONE;
		c.gen.alpha = PVR_ALPHA_ENABLE;
		c.gen.specular = true;
		c.gen.shading = false;
		c.txr.env = PVR_TXRENV_MODULATEALPHA;
		c.txr.alpha = PVR_TXRALPHA_ENABLE;
		/* The PVR insists on these two for punch-through (System Architecture, TSP instruction word).
		 * With ONE and ZERO, transparent texels came out black in some tiles, on hardware only. */
		c.blend.src = i & 1 ? PVR_BLEND_ONE : PVR_BLEND_SRCALPHA;
		c.blend.dst = PVR_BLEND_INVSRCALPHA;
		c.depth.comparison = i < 2 ? PVR_DEPTHCMP_GEQUAL : PVR_DEPTHCMP_EQUAL;
		pvr_poly_compile(&h[i], &c);
	}
}

static void sync_text(struct layer *l, u16 cnt)
{
	u32 chars = (cnt >> 2 & 3) * 0x4000, base = (cnt >> 8 & 31) * 0x800, w = l->w / 8, h = l->h / 8;
	u32 deep = cnt >> 7 & 1, bytes = 0x8000u << deep, since = l->synced;
	bool tiles;

	if (chars + bytes > 0x10000)
		bytes = 0x10000 - chars;
	tiles = any_newer(chars / 32, bytes / 32, since);
	for (u32 sy = 0; sy < h; sy += 32)
		for (u32 sx = 0; sx < w; sx += 32, base += 0x800) {
			bool maps;

			if (base >= 0x10000)
				return;
			maps = block_newer(base / 0x800, since);
			if (!maps && !tiles)
				continue;
			for (u32 i = 0; i < 1024; i += 16) {
				const u16 *map = (const u16 *)(g.vram + base) + i;
				bool all = maps && newer((base + i * 2) / 32, since);

				if (!all && !tiles)
					continue;
				for (u32 k = 0; k < 16; k++) {
					u32 e = map[k], at = chars + ((e & 0x3ff) * 32 << deep);
					u32 *d;

					if (at >= 0x10000)
						continue;
					if (!all && !newer(at / 32, since) && !(deep && newer(at / 32 + 1, since)))
						continue;
					d = texel(l->tex, tile_at(sx + (i & 16) + k, sy + i / 32, w, h) * BLOCK);
					if (deep)
						put_tile8(d, g.vram + at, 8, e);
					else
						put_tile4(d, (const u32 *)(g.vram + at), e);
				}
			}
		}
}

static void sync_affine(struct layer *l, u16 cnt)
{
	u32 chars = (cnt >> 2 & 3) * 0x4000, base = (cnt >> 8 & 31) * 0x800, w = l->w / 8, since = l->synced;
	static u8 dirty[256];
	static u8 sent[sizeof(pool) / sizeof(*pool)][128 * 128];	/* the maps the textures were made from */
	u32 shift = w == 16 ? 4 : w == 32 ? 5 : w == 64 ? 6 : 7;
	bool tiles = any_newer(chars / 32, 512 < (0x10000 - chars) / 32 ? 512 : (0x10000 - chars) / 32, since);

	if (tiles)
		for (u32 t = 0; t < 256; t++) {
			u32 unit = chars / 32 + t * 2;

			dirty[t] = unit < 0x800 && block_newer(unit / 64, since) && (newer(unit, since) || newer(unit + 1, since));
		}
	for (u32 i = 0; i < w * w && base + i < 0x10000; i += 32) {
		bool maps = block_newer((base + i) / 0x800, since) && newer((base + i) / 32, since);
		const u8 *map = g.vram + base + i;
		u8 *had = sent[l - pool] + i;

		if (!maps && !tiles)
			continue;
		for (u32 k = 0; k < 32; k += 4) {
			u32 row;

			/* A steering kart rewrites a column of the map, one entry in each line */
			if (since && !tiles && *(const u32 *)(map + k) == *(const u32 *)(had + k))
				continue;
			row = spread((i + k) >> shift);
			for (u32 n = k; n < k + 4; n++) {
				u32 t = map[n], at = chars + t * 64;

				if (since && t == had[n] && !(tiles && dirty[t]))
					continue;
				had[n] = t;
				if (at < 0x10000)
					put_tile8(texel(l->tex, (spread((i + n) & (w - 1)) << 1 | row) * BLOCK), g.vram + at, 8, 0);
			}
		}
	}
}

static u32 to_pvr(u32 c)	/* one or two BGR555 to ARGB1555 */
{
	return (c & 0x001f001f) << 10 | (c & 0x03e003e0) | (c >> 10 & 0x001f001f) | 0x80008000;
}

static void sync_bitmap(struct layer *l, unsigned kind, u32 page)
{
	u32 since = l->synced;

	if (kind == MODE4) {
		for (u32 y = 0; y < 20; y++)
			if (any_newer((page + y * 8 * 240) / 32, 60, since))
				for (u32 x = 0; x < 30; x++)
					put_tile8(texel(l->tex, tile_at(x, y, 32, 32) * BLOCK),
						  g.vram + page + y * 8 * 240 + x * 8, 240, 0);
		return;
	}
	for (u32 y = 0, w = kind == MODE3 ? 480 : 320, h = kind == MODE3 ? 160 : 128; y < h; y++) {
		const u32 *s = (const u32 *)(g.vram + page + y * w);
		u32 *d = texel(l->tex, y * 512);

		if (!any_newer((page + y * w) / 32, w / 32, since))
			continue;
		for (u32 x = 0; x < w; x += 32, d += 8, s += 8) {
			for (int i = 0; i < 8; i++)
				d[i] = to_pvr(s[i]);
			sq_flush(d);
		}
	}
}

static struct layer *layer_get(unsigned y, unsigned n, unsigned kind)
{
	u16 cnt = L(y, BG0CNT + n * 2);
	u32 key, need, w = 256, h = 256, page = L(y, DISPCNT) & 0x10 ? 0xa000 : 0;
	struct layer *l = NULL;

	if (kind == TEXT) {
		w <<= cnt >> 14 & 1;
		h <<= cnt >> 15;
		key = kind << 16 | (cnt & 0xdf8c);
	} else if (kind == AFFINE) {
		w = h = 128 << (cnt >> 14);
		key = kind << 16 | (cnt & 0xdf0c);
	} else {
		key = kind << 16 | (kind == MODE3 ? 0 : page);
	}
	need = kind == MODE3 || kind == MODE5 ? 256 * 256 * 2 : w * h;

	for (unsigned i = 0; i < sizeof(pool) / sizeof(*pool); i++) {
		struct layer *p = &pool[i];

		if (p->synced && p->key == key) {
			l = p;
			break;
		}
		/* the oldest that is big enough; big ones only if needed */
		if (p->cap < need || p->used == video_time)
			continue;
		if (!l || p->cap < l->cap || (p->cap == l->cap && p->used < l->used))
			l = p;
	}
	if (!l) {
		pvr_missing |= PVR_MISS_VRAM;
		return NULL;
	}
	if (!l->synced || l->key != key) {
		l->key = key;
		l->synced = 0;
		l->w = w;
		l->h = h;
		make_hdr(l->hdr, l->tex, kind == MODE3 || kind == MODE5 ? PVR_TXRFMT_ARGB1555 | PVR_TXRFMT_NONTWIDDLED :
			 PVR_TXRFMT_PAL8BPP | PVR_TXRFMT_8BPP_PAL(kind == TEXT && !(cnt & 0x80) ? 0 : 1), w, h);
	}
	l->used = video_time;
	if (l->synced != video_time) {
		if (kind == TEXT)
			sync_text(l, cnt);
		else if (kind == AFFINE)
			sync_affine(l, cnt);
		else
			sync_bitmap(l, kind, kind == MODE3 ? 0 : page);
		l->synced = video_time;
	}
	return l;
}

static unsigned bg_kind(unsigned n, u16 disp)
{
	unsigned mode = disp & 7;

	if (!(disp >> (8 + n) & 1) || (disp & 0x80))
		return 0;
	if (mode == 0 || (mode == 1 && n < 2))
		return TEXT;
	if ((mode == 1 && n == 2) || (mode == 2 && n >= 2))
		return AFFINE;
	return n == 2 && mode >= 3 && mode <= 5 ? (unsigned)MODE3 + mode - 3 : 0;
}

/* The sheets: 32 x 32 tiles of 4bpp, 16 x 32 of 8bpp, in GBA order */
static void sync_sheets(bool four, bool eight, bool half)
{
	const u32 *obj = (const u32 *)(g.vram + 0x10000);

	if (four && synced4 != video_time) {
		for (u32 t = 0; t < 1024; t++) {
			const u32 *r = obj + t * 8;
			u32 *d;

			if (!(t & 63) && !block_newer(0x20 + t / 64, synced4)) {
				t += 63;
				continue;
			}
			if (!newer(0x800 + t, synced4))
				continue;
			d = texel(sheet4, tile_at(t & 31, t >> 5, 32, 32) * 32);
			/* two pixels to a byte: a word is 2 wide and 4 high */
			for (int x = 0; x < 4; x++) {
				u32 k = x * 8, v[2];

				for (int y = 0; y < 2; y++) {
					u32 a = r[y * 4] >> k, b = r[y * 4 + 1] >> k, c = r[y * 4 + 2] >> k, e = r[y * 4 + 3] >> k;

					v[y] = (a & 15) | (b & 15) << 4 | (c & 15) << 8 | (e & 15) << 12;
					v[y] |= (a >> 4 & 15) << 16 | (b >> 4 & 15) << 20 | (c >> 4 & 15) << 24 | (e >> 4 & 15) << 28;
				}
				/* swap the middle two bytes: y1 x0 and y0 x1 */
				for (int y = 0; y < 2; y++)
					v[y] = (v[y] & 0xff0000ff) | (v[y] & 0xff00) << 8 | (v[y] >> 8 & 0xff00);
				d[(x & 1) + (x >> 1) * 4] = v[0];
				d[(x & 1) + (x >> 1) * 4 + 2] = v[1];
			}
			sq_flush(d);
		}
		synced4 = video_time;
	}
	for (u32 odd = 0; odd < 2; odd++) {
		u32 since = synced8[odd];

		if (!(odd ? half : eight) || since == video_time)
			continue;
		for (u32 t = 0; t < 512; t++) {
			u32 unit = t * 2 + odd, b = t / 32;

			if (!(t & 31) && !block_newer(0x20 + b, since) && !(odd && block_newer(0x20 + (b + 1) % 16, since)))
				t += 31;
			else if (newer(0x800 + unit, since) || newer(0x800 + (unit + 1) % 1024, since))
				put_tile8(texel(sheet8[odd], tile_at(t & 15, t >> 4, 16, 32) * BLOCK),
					  (const u8 *)(obj + unit * 8), 8, 0);
		}
		synced8[odd] = video_time;
	}
}

static void sync_palette(void)
{
	static u32 synced;
	static u16 sent[512];	/* the PVR's registers are slow */

	if ((s32)(g.pal_stamp - synced) <= 0)
		return;
	for (u32 i = 0; i < 512; i++) {
		if (synced && sent[i] == g.pal[i])
			continue;
		sent[i] = g.pal[i];
		u32 c = to_pvr(g.pal[i]) & 0xffff, at = (i & 256) * 2 + (i & 255);

		pvr_set_pal_entry(at, i & 15 ? c : 0);
		pvr_set_pal_entry(at + 256, i & 255 ? c : 0);
	}
	synced = video_time;
}

/* ---- drawing ---- */

struct look {
	u32 argb, oargb;
	bool tr;
};
struct point { float x, y, u, v; };
static const pvr_poly_hdr_t *last_hdr;

static void send_hdr(const pvr_poly_hdr_t *h)
{
	if (h == last_hdr)
		return;
	last_hdr = h;
	u32 *d = pvr_dr_target();

	for (int i = 0; i < 8; i++)
		d[i] = ((const u32 *)h)[i];
	pvr_dr_commit(d);
}

static inline void vertex(const struct point *p, float z, const struct look *k, bool end)
{
	pvr_vertex_t *d = pvr_dr_target();

	d->flags = end ? PVR_CMD_VERTEX_EOL : PVR_CMD_VERTEX;
	d->x = p->x;
	d->y = p->y;
	d->z = z;
	d->u = p->u;
	d->v = p->v;
	d->argb = k->argb;
	d->oargb = k->oargb;
	pvr_dr_commit(d);
}

/* u and v run along x and y */
static void quad(float x0, float y0, float x1, float y1, float u0, float v0, float u1, float v1, float z,
		 const struct look *k)
{
	vertex(&(struct point){ x0, y0, u0, v0 }, z, k, false);
	vertex(&(struct point){ x1, y0, u1, v0 }, z, k, false);
	vertex(&(struct point){ x0, y1, u0, v1 }, z, k, false);
	vertex(&(struct point){ x1, y1, u1, v1 }, z, k, true);
}

static u32 grey(u32 sixteenths) { return sixteenths * 255 / 16 * 0x010101u; }
static u32 cap(u32 v) { return v > 16 ? 16 : v; }

/* How a layer (0-3 BGs, 4 sprites, 5 backdrop) comes out on this line. under: the layers behind it */
static struct look look_for(unsigned y, unsigned layer, bool effects, bool semi, unsigned under)
{
	u16 cnt = L(y, BLDCNT), alpha = L(y, BLDALPHA);
	unsigned effect = cnt >> 6 & 3, second = cnt >> 8 & 0x3f;
	bool first = effects && (cnt >> layer & 1);
	u32 ey = cap(L(y, BLDY) & 31);

	if ((semi || (first && effect == 1)) && second & under) {
		if (under & ~second & 0x1f)
			pvr_missing |= PVR_MISS_MIXED_BLEND;
		return (struct look){ (255 - cap(alpha >> 8 & 31) * 255 / 16) << 24 | grey(cap(alpha & 31)), 0, true };
	}
	if (first && effect == 2)
		return (struct look){ 0xff000000 | grey(16 - ey), grey(ey), false };
	if (first && effect == 3)
		return (struct look){ 0xff000000 | grey(16 - ey), 0, false };
	return (struct look){ 0xffffffff, 0, false };
}

#define WINDOW_Z 900.0f
static float bg_z(unsigned prio, unsigned n) { return pass >= 2 ? WINDOW_Z : 1 + (3 - prio) * 200 + 3 - n; }
static float obj_z(unsigned prio, unsigned i) { return pass >= 2 ? WINDOW_Z : 11 + (3 - prio) * 200 + 127 - i; }

/* Layers that show on this line behind priority prio, layer n (sprites: n = -1) */
static unsigned layers_under(unsigned y, unsigned prio, int n, u8 show)
{
	u16 disp = L(y, DISPCNT);
	unsigned r = 1 << 5;

	for (int i = 0; i < 4; i++) {
		unsigned p = L(y, BG0CNT + i * 2) & 3;

		if (show >> i & 1 && bg_kind(i, disp) && (p > prio || (p == prio && i > n)))
			r |= 1 << i;
	}
	if (disp & 0x1000 && show & 0x10 && n >= 0 && prio < 3)
		r |= 1 << 4;
	return r;
}

static void draw_text(const struct layer *l, unsigned n, unsigned y, unsigned end, float z, const struct span *s,
		      const struct look *k)
{
	float u = L(y, BG0HOFS + n * 4) & 511, v = L(y, BG0VOFS + n * 4) & 511, iw = 1.0f / l->w, ih = 1.0f / l->h;

	quad(s->x0, y, s->x1, end, (u + s->x0) * iw, (v + y) * ih, (u + s->x1) * iw, (v + end) * ih, z, k);
}

/* Narrow [x0, x1) to where 0 <= r + p * x < size */
static void inside(s32 r, s32 p, s32 size, s32 *x0, s32 *x1)
{
	s32 a = r + p * *x0, b = r + p * (*x1 - 1);

	if (*x0 >= *x1 || (a >= 0 && a < size && b >= 0 && b < size))
		return;
	if (!p) {
		*x1 = *x0;
		return;
	}
	if (p < 0) {	/* the same with the sign turned */
		r = size - 1 - r;
		p = -p;
	}
	if (r + p * *x0 < 0)
		*x0 = (-r + p - 1) / p;
	if (r + p * (*x1 - 1) >= size)
		*x1 = (size - 1 - r) / p + 1;
}

/* The GBA samples at the pixel's corner, the PVR in its middle, so step back half a pixel. That is right on
 * a texel's edge: when nothing is scaled, go for the texel's middle instead */
static float nudge(s32 p, s32 q) { return q || abs(p) != 256 ? -0.5f : p > 0 ? 0 : -1; }

#ifndef EDGE
#define EDGE 3.0f	/* and well off the edge, in 256ths of a texel: the PVR rounds a little */
#endif

static void draw_affine(const struct layer *l, unsigned n, unsigned kind, unsigned y, unsigned end, float z,
			const struct span *s, const struct look *k)
{
	const s16 *m = (const s16 *)&L(y, BG2PA + (n - 2) * 16);
	s32 pa = m[0], pb = m[1], pc = m[2], pd = m[3];
	bool wrap = kind == AFFINE && L(y, BG0CNT + n * 2) & 0x2000;
	s32 w = (kind == MODE5 ? 160 : kind == AFFINE ? l->w : 240) << 8;
	s32 h = (kind == MODE5 ? 128 : kind == AFFINE ? l->h : 160) << 8;
	float iw = 1.0f / (l->w * 256), ih = 1.0f / (l->h * 256), across = nudge(pa, pc), down = nudge(pd, pb);
	float eu = pa * across + EDGE, ev = pc * across + EDGE;

	while (y < end) {
		unsigned y1 = end;
		s32 rx = refs[y][n - 2][0], ry = refs[y][n - 2][1], x0 = s->x0, x1 = s->x1;
		float u0, u1, v0, v1, du, dv;

		if (wrap) {
			rx &= w - 1;
			ry &= h - 1;
		} else {
			s32 rows = end - y - 1, a0 = x0, a1 = x1;

			/* one quad for the lot if no corner leaves the map */
			inside(rx, pa, w, &a0, &a1);
			inside(ry, pc, h, &a0, &a1);
			inside(rx + pb * rows, pa, w, &a0, &a1);
			inside(ry + pd * rows, pc, h, &a0, &a1);
			if (a0 != x0 || a1 != x1) {
				y1 = y + 1;
				inside(rx, pa, w, &x0, &x1);
				inside(ry, pc, h, &x0, &x1);
			}
		}
		if (x0 < x1) {
			float ny = y1 - y > 1 ? pb * down : 0, my = y1 - y > 1 ? pd * down : 0;

			u0 = (rx + pa * x0 + eu + ny) * iw;
			u1 = (rx + pa * x1 + eu + ny) * iw;
			v0 = (ry + pc * x0 + ev + my) * ih;
			v1 = (ry + pc * x1 + ev + my) * ih;
			du = y1 - y > 1 ? pb * (s32)(y1 - y) * iw : 0;
			dv = y1 - y > 1 ? pd * (s32)(y1 - y) * ih : 0;
			vertex(&(struct point){ x0, y, u0, v0 }, z, k, false);
			vertex(&(struct point){ x1, y, u1, v1 }, z, k, false);
			vertex(&(struct point){ x0, y1, u0 + du, v0 + dv }, z, k, false);
			vertex(&(struct point){ x1, y1, u1 + du, v1 + dv }, z, k, true);
		}
		y = y1;
	}
}

/* Priorities each background has somewhere (bit = priority), and those it blends at */
static u8 bg_prios[4], bg_blends[4], obj_prios;
static bool obj_blends;

static void draw_bg(unsigned n, unsigned only_prio)
{
	const u16 mask = CH_DISP | CH_WIN | CH_BLEND | CH_BG << n;

	if (!((pass == 1 ? bg_blends : bg_prios)[n] >> only_prio & 1))
		return;

	for (unsigned y = 0, end; y < 160; y = end) {
		unsigned kind = bg_kind(n, L(y, DISPCNT)), prio = L(y, BG0CNT + n * 2) & 3, spans;
		struct span s[5];
		struct layer *l = NULL;

		end = band_end(y, mask);
		if (!kind || prio != only_prio)
			continue;
		spans = find_spans(y, s);
		for (unsigned i = 0; i < spans; i++) {
			struct look k;

			if (!(s[i].show >> n & 1))
				continue;
			k = look_for(y, n, s[i].show & 0x20, false, layers_under(y, prio, n, s[i].show));
			if (k.tr)
				bg_blends[n] |= 1 << prio;
			if (pass < 2 && k.tr != pass)
				continue;
			if (!l && !(l = layer_get(y, n, kind)))
				break;
			send_hdr(&l->hdr[pass < 2 ? pass : 2 + k.tr]);
			if (kind == TEXT)
				draw_text(l, n, y, end, bg_z(prio, n), &s[i], &k);
			else
				for (unsigned y0 = y, y1; y0 < end; y0 = y1) {
					y1 = band_end(y0, CH_AFF << (n - 2));
					if (y1 > end)
						y1 = end;
					draw_affine(l, n, kind, y0, y1, bg_z(prio, n), &s[i], &k);
				}
		}
	}
}

/* Where sprites show, and how */
struct region {
	float x0, y0, x1, y1;
	u8 y, show;
};
static struct region regions[160 * 5];
static unsigned nregions;

static void find_regions(void)
{
	nregions = 0;
	for (unsigned y = 0, end; y < 160; y = end) {
		struct span s[5];
		unsigned spans;

		end = band_end(y, CH_DISP | CH_WIN | CH_BLEND | (pass == 3 ? CH_BACK : 0));
		if ((L(y, DISPCNT) & 0x1080) != 0x1000)
			continue;
		spans = find_spans(y, s);
		for (unsigned i = 0; i < spans; i++)
			if (s[i].show & 0x10 || pass == 3)
				regions[nregions++] = (struct region){ s[i].x0, y, s[i].x1, end, y, s[i].show };
	}
}

/* Cut a convex polygon along x, y, u or v (at: 0 to 3) = edge, keeping the side where sign * p >= sign * edge */
static unsigned cut(struct point *p, unsigned n, int at, float edge, float sign)
{
	struct point out[16];
	unsigned m = 0;

	for (unsigned i = 0; i < n; i++) {
		const struct point *a = &p[i], *b = &p[i + 1 == n ? 0 : i + 1];
		float da = ((&a->x)[at] - edge) * sign, db = ((&b->x)[at] - edge) * sign;

		if (da >= 0)
			out[m++] = *a;
		if ((da > 0 && db < 0) || (da < 0 && db > 0)) {
			float t = da / (da - db);

			out[m++] = (struct point){ a->x + (b->x - a->x) * t, a->y + (b->y - a->y) * t,
						   a->u + (b->u - a->u) * t, a->v + (b->v - a->v) * t };
		}
	}
	memcpy(p, out, m * sizeof(*p));
	return m;
}

struct sprite {
	s32 x, y, w, h, bw, bh;
	float z;
	bool affine;
	u16 a1;
	float inv[4];		/* screen from texture */
	bool flat;		/* no such thing, all of it is on a line of the texture: inv is texture from screen */
	float edge;		/* as nudge() and EDGE do for backgrounds */
};

/* A w x h piece of a sprite at (px, py) in it, from (u, v) in its sheet */
static void draw_piece(const struct sprite *s, s32 px, s32 py, s32 w, s32 h, s32 u, s32 v, float iu, float iv,
		       const struct region *r, const struct look *k)
{
	struct point p[16];
	unsigned n = 4;
	bool whole = nregions == 1 && r->y1 - r->y0 == 160 && r->x1 - r->x0 == 240;

	if (!s->affine) {
		float x0, y0, x1, y1, u0 = u * iu, v0 = v * iv, u1 = (u + w) * iu, v1 = (v + h) * iv, t;

		if (s->a1 & 0x1000) {
			px = s->w - px - w;
			t = u0, u0 = u1, u1 = t;
		}
		if (s->a1 & 0x2000) {
			py = s->h - py - h;
			t = v0, v0 = v1, v1 = t;
		}
		x0 = s->x + px;
		y0 = s->y + py;
		x1 = x0 + w;
		y1 = y0 + h;
		if (!whole) {
			float du = (u1 - u0) / w, dv = (v1 - v0) / h;

			if (x0 < r->x0) u0 += (r->x0 - x0) * du, x0 = r->x0;
			if (y0 < r->y0) v0 += (r->y0 - y0) * dv, y0 = r->y0;
			if (x1 > r->x1) u1 -= (x1 - r->x1) * du, x1 = r->x1;
			if (y1 > r->y1) v1 -= (y1 - r->y1) * dv, y1 = r->y1;
			if (x0 >= x1 || y0 >= y1)
				return;
		}
		quad(x0, y0, x1, y1, u0, v0, u1, v1, s->z, k);
		return;
	}
	for (unsigned i = 0; i < 4 && s->flat; i++) {
		s32 cx = i == 1 || i == 2 ? s->bw : 0, cy = i >= 2 ? s->bh : 0;
		float dx = cx - s->bw / 2 - 0.5f, dy = cy - s->bh / 2 - 0.5f;

		p[i] = (struct point){ s->x + cx, s->y + cy, s->w / 2 + s->edge - px + s->inv[0] * dx + s->inv[1] * dy,
				       s->h / 2 + s->edge - py + s->inv[2] * dx + s->inv[3] * dy };
	}
	if (s->flat) {
		n = cut(p, n, 2, 0, 1);
		n = cut(p, n, 2, w, -1);
		n = cut(p, n, 3, 0, 1);
		n = cut(p, n, 3, h, -1);
		for (unsigned i = 0; i < n; i++) {
			p[i].u = (u + p[i].u) * iu;
			p[i].v = (v + p[i].v) * iv;
		}
	}
	for (unsigned i = 0; i < 4 && !s->flat; i++) {
		s32 cx = i == 1 || i == 2 ? w : 0, cy = i >= 2 ? h : 0;
		float tx = px + cx - s->w / 2 - s->edge, ty = py + cy - s->h / 2 - s->edge;

		p[i] = (struct point){ s->x + s->bw / 2 + 0.5f + s->inv[0] * tx + s->inv[1] * ty,
				       s->y + s->bh / 2 + 0.5f + s->inv[2] * tx + s->inv[3] * ty,
				       (u + cx) * iu, (v + cy) * iv };
	}
	/* never outside its box, or the region */
	n = cut(p, n, 0, fmaxf(s->x, r->x0), 1);
	n = cut(p, n, 0, fminf(s->x + s->bw, r->x1), -1);
	n = cut(p, n, 1, fmaxf(s->y, r->y0), 1);
	n = cut(p, n, 1, fminf(s->y + s->bh, r->y1), -1);
	if (n < 3)
		return;
	for (unsigned i = 0; i < n; i++)
		vertex(&p[i & 1 ? n - 1 - i / 2 : i / 2], s->z, k, i == n - 1);
}

static u32 rgb(u32 c);
static u32 faded(u32 c, const struct look *k);

static void draw_sprite(unsigned i)
{
	static const u8 sizes[3][4][2] = {
		{ { 8, 8 }, { 16, 16 }, { 32, 32 }, { 64, 64 } },
		{ { 16, 8 }, { 32, 8 }, { 32, 16 }, { 64, 32 } },
		{ { 8, 16 }, { 8, 32 }, { 16, 32 }, { 32, 64 } },
	};
	const u16 *o = &g.oam[i * 4];
	u16 a0 = o[0], a1 = o[1], a2 = o[2];
	u32 kind = a0 >> 10 & 3, deep = a0 >> 13 & 1, tile = a2 & 0x3ff, prio = a2 >> 10 & 3;
	struct sprite s = { .affine = a0 >> 8 & 1, .a1 = a1, .z = obj_z(prio, i) };

	if ((!s.affine && a0 & 0x200) || a0 >> 14 == 3 || kind == 3)
		return;
	if ((kind == 2) != (pass == 3))
		return;
	s.w = s.bw = sizes[a0 >> 14][a1 >> 14][0];
	s.h = s.bh = sizes[a0 >> 14][a1 >> 14][1];
	if (s.affine && a0 & 0x200) {
		s.bw *= 2;
		s.bh *= 2;
	}
	s.y = a0 & 0xff;
	if (s.y + s.bh > 256)
		s.y -= 256;
	s.x = (s32)((u32)(a1 & 0x1ff) << 23) >> 23;
	if (s.y >= 160 || s.y + s.bh <= 0 || s.x >= 240 || s.x + s.bw <= 0)
		return;
	if (a0 & 0x1000)
		pvr_missing |= PVR_MISS_MOSAIC;
	if (s.affine) {
		const u16 *q = &g.oam[(a1 >> 9 & 31) * 16 + 3];
		float a = (s16)q[0], b = (s16)q[4], c = (s16)q[8], d = (s16)q[12], det = a * d - b * c;

		s.flat = det == 0;
		if (s.flat) {
			s.inv[0] = a / 256, s.inv[1] = b / 256, s.inv[2] = c / 256, s.inv[3] = d / 256;
		} else {
			det = 256 / det;
			s.inv[0] = d * det;
			s.inv[1] = -b * det;
			s.inv[2] = -c * det;
			s.inv[3] = a * det;
		}
		s.edge = !b && !c && fabsf(a) == 256 && fabsf(d) == 256 ? 0.5f : 0.02f;
	}

	for (unsigned n = 0; n < nregions; n++) {
		const struct region *r = &regions[n];
		u16 disp = L(r->y, DISPCNT);
		u32 stride = disp & 0x40 ? (u32)s.w >> 3 << deep : 32, wide = s.w >> 3 << deep;
		float iu = deep ? 1 / 128.0f : 1 / 256.0f, iv = 1 / 256.0f;
		u32 odd = deep && disp & 0x40 ? tile & 1 : 0, first = deep ? tile & ~1u : tile;
		struct look k;

		if (s.y >= r->y1 || s.y + s.bh <= r->y0 || s.x >= r->x1 || s.x + s.bw <= r->x0)
			continue;
		if ((disp & 7) >= 3 && tile < 512)
			continue;
		k = look_for(r->y, 4, r->show & 0x20, kind == 1, layers_under(r->y, prio, -1, r->show));
		obj_blends |= k.tr;
		if (pass < 2 && k.tr != pass)
			continue;
		if (pass == 3) {
			k = look_for(r->y, 5, r->show & 0x20, false, 0);
			k = (struct look){ 0xff000000, faded(rgb(backs[r->y]), &k) & 0xffffff, false };
		}
		send_hdr(&obj_hdr[deep ? 16 + odd : a2 >> 12][pass == 3 ? 0 : pass == 2 ? 2 + k.tr : pass]);
		if (stride == 32 && (first & 31) + wide <= 32 && (first >> 5) + (s.h >> 3) <= 32) {
			draw_piece(&s, 0, 0, s.w, s.h, (first & 31) >> deep << 3, first >> 5 << 3, iu, iv, r, &k);
			continue;
		}
		for (s32 row = 0; row < s.h >> 3; row++)
			for (u32 at = 0, len; at < wide; at += len) {
				u32 t = (first + row * stride + at) & 0x3ff;

				len = 32 - (t & 31);
				if (len > wide - at)
					len = wide - at;
				draw_piece(&s, at >> deep << 3, row * 8, len >> deep << 3, 8,
					   (t & 31) >> deep << 3, t >> 5 << 3, iu, iv, r, &k);
			}
	}
}

static u32 rgb(u32 c)
{
	u32 r = c & 31, v = c >> 5 & 31, b = c >> 10 & 31;

	return 0xff000000 | (r << 3 | r >> 2) << 16 | (v << 3 | v >> 2) << 8 | (b << 3 | b >> 2);
}

static u32 faded(u32 c, const struct look *k)
{
	u32 r = 0xff000000, f = (k->argb & 0xff) + 1, add = k->oargb & 0xff;

	for (int i = 0; i < 24; i += 8) {
		u32 v = ((c >> i & 0xff) * f >> 8) + add;

		r |= (v > 255 ? 255 : v) << i;
	}
	return r;
}

/* The colour behind everything, and a frame in front of whatever sticks out */
static void draw_back(void)
{

	send_hdr(&flat_hdr);
	for (unsigned y = 0, end; y < 160; y = end) {
		struct span s[5];
		unsigned spans = find_spans(y, s);
		bool blank = L(y, DISPCNT) & 0x80;

		end = band_end(y, CH_DISP | CH_WIN | CH_BLEND | CH_BACK);
		if (blank)
			spans = 1, s[0] = (struct span){ 0, 240, 0, true };
		for (unsigned i = 0; i < spans; i++) {
			struct look k = look_for(y, 5, s[i].show & 0x20, false, 0);

			k.argb = blank ? 0xffffffff : faded(rgb(backs[y]), &k);
			k.oargb = 0;
			quad(s[i].x0, y, s[i].x1, end, 0, 0, 0, 0, 0.5f, &k);
		}
	}
}

static void draw_layers(void)
{
	last_hdr = NULL;
	for (int prio = 3; prio >= 0; prio--) {
		for (int n = 3; n >= 0; n--)
			draw_bg(n, prio);
		if (nregions && obj_prios >> prio & 1 && (pass != 1 || obj_blends))
			for (int i = 127; i >= 0; i--)
				if ((g.oam[i * 4 + 2] >> 10 & 3) == prio)
					draw_sprite(i);
	}
}

/* A window made of sprites anywhere? */
static bool has_window(void)
{
	bool on = false;

	for (unsigned y = 0; y < 160 && !on; y = band_end(y, CH_DISP))
		on = (L(y, DISPCNT) & 0x9080) == 0x9000;
	for (int i = 0; i < 128 && on; i++)
		if ((g.oam[i * 4] & 0xc00) == 0x800 && (g.oam[i * 4] & 0x300) != 0x200)
			return true;
	return false;
}

static void draw_window_shape(void)
{
	pass = 3;
	find_regions();
	for (int i = 127; i >= 0; i--)
		draw_sprite(i);
}

static void draw_window_inside(void)
{
	pass = 2;
	find_regions();
	draw_layers();
}

/* Bring every texture up to date before the first list opens */
static void sync_all(bool sprites)
{
	bool four = false, eight = false, half = false;

	obj_prios = 0;
	obj_blends = false;
	memset(bg_prios, 0, sizeof(bg_prios));
	memset(bg_blends, 0, sizeof(bg_blends));
	vram_sq = sq_lock((void *)PVR_TA_TEX_MEM);
	for (unsigned n = 0; n < 4; n++)
		for (unsigned y = 0; y < 160; y = band_end(y, CH_DISP | CH_BG << n)) {
			unsigned kind = bg_kind(n, L(y, DISPCNT));

			if (kind) {
				layer_get(y, n, kind);
				bg_prios[n] |= 1 << (L(y, BG0CNT + n * 2) & 3);
			}
			if (kind && L(y, BG0CNT + n * 2) & 0x40 && L(y, MOSAIC) & 0xff)
				pvr_missing |= PVR_MISS_MOSAIC;
		}
	for (int i = 0; i < 128; i++) {
		u16 a0 = g.oam[i * 4];

		if ((a0 & 0x300) != 0x200) {
			*(a0 & 0x2000 ? &eight : &four) = true;
			half |= a0 & 0x2000 && g.oam[i * 4 + 2] & 1;
			obj_prios |= 1 << (g.oam[i * 4 + 2] >> 10 & 3);
		}
	}
	sync_sheets(four && sprites, eight && sprites, half && sprites);
	sq_unlock();
}

enum { VBLANK_US = 16683 };
static volatile u32 drawn_us;	/* the PVR, since last looked at */

static u32 show_waited;		/* in between, for the scene that goes on the TV */

/* Before the wait at from, after it at to: what took the time? */
static void note_times(u64 from, u64 to)
{
#ifdef PVRCHECK
	(void)from, (void)to;
#else
	static u64 resumed;
	u32 drawing, work = from - resumed - show_waited;

	drawing = drawn_us;
	drawn_us = 0;
	pvr_times.drawing += drawing;
	if (drawing > pvr_times.drawing_max)
		pvr_times.drawing_max = drawing;
	if (resumed) {
		if (work > pvr_times.work_max)
			pvr_times.work_max = work;
		if (work > VBLANK_US)
			pvr_times.late_work++;
		else if (drawing > VBLANK_US)
			pvr_times.late_drawing++;
	}
	resumed = to;
#endif
}

enum { SCREEN_W = 256 };	/* a texture's width. Columns from 240 aren't drawn */
static pvr_ptr_t screen;
static pvr_poly_hdr_t screen_hdr[2];	/* sharp, smooth */

static u32 wait_ready(void)
{
	u64 t = timer_us_gettime64();

	pvr_wait_ready();
	t = timer_us_gettime64() - t;
	pvr_waited += t;
	return t;
}

void pvr_show(bool game)
{
	const struct ui_size *v = &pvr_view;
	const struct look plain = { 0xffffffff, 0, false };
	/* smooth: not half way into the column and row past the end */
	float in = v->smooth ? 0.5f : 0, x1 = 240 - in, y1 = 160 - in;

	show_waited = wait_ready();
	pvr_scene_begin();
	pvr_list_begin(PVR_LIST_OP_POLY);
	last_hdr = NULL;
	if (game) {
		send_hdr(&screen_hdr[v->smooth]);
		quad(v->left, v->top, v->left + 240 * v->sx, v->top + 160 * v->sy, 0, 0, x1 / SCREEN_W, y1 / 256, 5000, &plain);
	}
	if (pvr_over)
		pvr_over(false);
	pvr_list_finish();
	if (pvr_over) {
		pvr_list_begin(PVR_LIST_TR_POLY);
		pvr_over(true);
		pvr_list_finish();
	}
	pvr_scene_finish();
}

static void draw_frame(void)
{
	bool window;
	u64 t;

	pass = 0;
	find_changes();
	find_regions();
	window = has_window();
	/* "Ready" is when the last scene, the one for the TV, starts being drawn. The one before, which reads the
	 * textures and the palette, is done by then, and they can change. The next one into the texture
	 * waits for the TV's by itself. */
	t = timer_us_gettime64();
	wait_ready();
	note_times(t, timer_us_gettime64());
	sync_palette();
	sync_all(nregions || window);

	PVR_SET(PVR_FB_CFG_2, PVR_GET(PVR_FB_CFG_2) & ~8);	/* no dithering */
	pvr_scene_begin_rtt(screen, 240, 160, SCREEN_W);
	last_hdr = NULL;
	pvr_list_begin(PVR_LIST_OP_POLY);
	draw_back();
	pvr_list_finish();
	for (pass = 0; pass < 2; pass++) {
		pvr_list_begin(pass ? PVR_LIST_TR_POLY : PVR_LIST_PT_POLY);
		draw_layers();
		if (window) {
			int now = pass;

			now ? draw_window_inside() : draw_window_shape();
			pass = now;
			find_regions();
		}
		pvr_list_finish();
	}
	pvr_scene_finish();
	video_time++;
	pvr_show(true);
}

bool pvr_skip;

/* Which copy has the registers as they are now */
static unsigned look_now(void)
{
	const u32 *now = (const u32 *)g.io;
	union look_regs *l = &looks[nlooks - 1];

	if (nlooks) {
		u32 d = now[0] ^ l->w[0];

		for (unsigned i = 2; i < 0x2c / 2; i++)		/* 1 is DISPSTAT and VCOUNT */
			d |= now[i] ^ l->w[i];
		if (!d)
			return nlooks - 1;
	}
	if (nlooks < 160)
		l = &looks[nlooks++];
	memcpy(l, now, sizeof(*l));
	return nlooks - 1;
}

void pvr_line(unsigned y)
{
	if (pvr_skip)
		return;
	if (!y)
		nlooks = 0;
	look_of[y] = look_now();
	for (int i = 0; i < 4; i++)
		refs[y][i >> 1][i & 1] = g.bg_ref[i >> 1][i & 1];
	backs[y] = g.pal[0];
	if (y == 159)
		draw_frame();
}

#ifndef PVRCHECK
/* KOS marks whoever waits for a finished render as ready, but doesn't switch to them: they
 * sleep on until the next 10 ms tick. Its own "ready" wake-up does switch. */
static asic_evt_handler_entry_t kos_render_done;

static void render_done(uint32_t code, void *data)
{
	pvr_stats_t st;

	(void)data;
	kos_render_done.hdl(code, kos_render_done.data);
	pvr_get_stats(&st);
	if (st.rnd_last_time < 1000000000)	/* the first one has no start */
		drawn_us += st.rnd_last_time / 1000;
	thd_schedule(true);
}
#endif

int pvr_save(const char *path)
{
	FILE *f = fopen(path, "wb");
	bool ok;

	if (!f)
		return -1;
	ok = true;
	for (unsigned y = 0; y < 160; y++) {
		struct line l;

		memcpy(l.io, &looks[look_of[y]], sizeof(l.io));
		memcpy(l.ref, refs[y], sizeof(l.ref));
		ok &= fwrite(&l, sizeof(l), 1, f) == 1;
	}
	ok = ok && fwrite(g.vram, sizeof(g.vram), 1, f) &&
	     fwrite(g.pal, sizeof(g.pal), 1, f) && fwrite(g.oam, sizeof(g.oam), 1, f) &&
	     fwrite(backs, sizeof(backs), 1, f);
	return fclose(f) || !ok ? -1 : 0;
}

int pvr_start(void)
{
	static const pvr_init_params_t params = {
		.opb_sizes = { PVR_BINSIZE_8, PVR_BINSIZE_0, PVR_BINSIZE_16, PVR_BINSIZE_0, PVR_BINSIZE_32 },
		.vertex_buf_size = 512 * 1024,
		.autosort_disabled = true,
		.opb_overflow_count = 3,
	};
	pvr_poly_cxt_t c;

	if (pvr_init(&params))
		return -1;
#ifndef PVRCHECK
	kos_render_done = asic_evt_set_handler(ASIC_EVT_PVR_RENDERDONE_TSP, render_done, NULL);
#endif
	PVR_SET(PVR_PT_ALPHA_REF, 0x80);
	pvr_set_pal_format(PVR_PAL_ARGB1555);
	for (unsigned i = 0; i < sizeof(pool) / sizeof(*pool); i++) {
		pool[i].cap = i < BIG ? 1024 * 1024 : 512 * 512;
		if (!(pool[i].tex = pvr_mem_malloc(pool[i].cap)))
			return -1;
	}
	sheet4 = pvr_mem_malloc(256 * 256 / 2);
	sheet8[0] = pvr_mem_malloc(128 * 256);
	sheet8[1] = pvr_mem_malloc(128 * 256);
	if (!sheet4 || !sheet8[0] || !sheet8[1])
		return -1;
	for (int i = 0; i < 16; i++)
		make_hdr(obj_hdr[i], sheet4, PVR_TXRFMT_PAL4BPP | PVR_TXRFMT_4BPP_PAL(32 + i), 256, 256);
	for (int i = 0; i < 2; i++)
		make_hdr(obj_hdr[16 + i], sheet8[i], PVR_TXRFMT_PAL8BPP | PVR_TXRFMT_8BPP_PAL(3), 128, 256);
	pvr_poly_cxt_col(&c, PVR_LIST_OP_POLY);
	c.gen.culling = PVR_CULLING_NONE;
	pvr_poly_compile(&flat_hdr, &c);
	if (!(screen = pvr_mem_malloc(SCREEN_W * 160 * 2)))
		return -1;
	for (int i = 0; i < 2; i++) {
		pvr_poly_cxt_txr(&c, PVR_LIST_OP_POLY, PVR_TXRFMT_RGB565 | PVR_TXRFMT_NONTWIDDLED, SCREEN_W, 256, screen,
				 i ? PVR_FILTER_BILINEAR : PVR_FILTER_NONE);
		c.gen.culling = PVR_CULLING_NONE;
		c.txr.env = PVR_TXRENV_REPLACE;
		pvr_poly_compile(&screen_hdr[i], &c);
	}
	return 0;
}
