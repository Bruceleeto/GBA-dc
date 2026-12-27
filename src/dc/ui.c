/* The menu: glass panels in a GBA's indigo over slow ribbons, lit in the Dreamcast's orange.
 *
 * All of it comes from one texture (tools/mkui.py). Panels are a disc cut in nine. What belongs
 * behind the game's window is drawn after it and passes only where the background is: the
 * background is nearer than anything of the game's, and those are drawn "further or equal". */
#include <math.h>
#include <stdio.h>
#include <string.h>
#include <dc/pvr.h>
#include "ppu.h"
#include "ui.h"
#include "ui_atlas.h"

#define STR2(x) #x
#define STR(x) STR2(x)
#define SYM(x) STR(__USER_LABEL_PREFIX__) #x
__asm__(".section .rodata\n.balign 4\n.globl " SYM(ui_raw) "\n" SYM(ui_raw) ":\n.incbin \"src/dc/ui.raw\"\n.text\n");
extern const u8 ui_raw[];

enum { TW = 512, TH = 256 };
enum { SMALL, BODY, BIG };
#define Z_BACK	5500.0f		/* the game is at 5000 */
#define Z_UNDER	5400.0f
#define Z_OVER	6000.0f

#define ORANGE	0xff8a1f
#define PALE	0xd9d4f5
#define DIM	0xa79fd6

const struct ui_size ui_sizes[] = {
	{ "Sharp", 2, 2, 80, 80, false },
	{ "Stretched", 640 / 240.0f, 480 / 160.0f, 0, 0, false },
	{ "Smooth", 640 / 240.0f, 480 / 160.0f, 0, 0, true },
};
int ui_size, ui_skip;

static pvr_poly_hdr_t back_hdr, under_hdr, over_hdr, text_hdr, picture_hdr;
static pvr_ptr_t picture;	/* 256x256 */
static const pvr_poly_hdr_t *hdr;
static const struct ui *u;
static float z, fade;		/* everything's alpha */

static u32 twiddle(u32 v)
{
	u32 r = 0;

	for (int i = 0; i < 8; i++)
		r |= (v >> i & 1) << 2 * i;
	return r;
}

int ui_start(void)
{
	pvr_ptr_t tex = pvr_mem_malloc(TW * TH * 2);
	volatile u16 *to = (volatile u16 *)tex;
	pvr_poly_cxt_t c;

	if (!tex)
		return -1;
	for (u32 y = 0; y < TH; y++)
		for (u32 x = 0; x < TW; x++) {
			u32 a = ui_raw[(y * TW + x) >> 1] >> 4 * (x & 1) & 15;

			to[(x >> 8 << 16) + (twiddle(x & 255) << 1 | twiddle(y))] = a << 12 | 0xfff;
		}
	pvr_poly_cxt_col(&c, PVR_LIST_OP_POLY);
	c.gen.culling = PVR_CULLING_NONE;
	pvr_poly_compile(&back_hdr, &c);
	for (int i = 0; i < 3; i++) {
		pvr_poly_cxt_txr(&c, PVR_LIST_TR_POLY, PVR_TXRFMT_ARGB4444 | PVR_TXRFMT_TWIDDLED, TW, TH, tex,
				 i == 2 ? PVR_FILTER_NONE : PVR_FILTER_BILINEAR);
		c.gen.culling = PVR_CULLING_NONE;
		c.depth.comparison = i ? PVR_DEPTHCMP_ALWAYS : PVR_DEPTHCMP_LEQUAL;
		c.depth.write = PVR_DEPTHWRITE_DISABLE;
		pvr_poly_compile(i == 0 ? &under_hdr : i == 1 ? &over_hdr : &text_hdr, &c);
	}
	picture = pvr_mem_malloc(256 * 256 * 2);
	if (!picture)
		return -1;
	pvr_poly_cxt_txr(&c, PVR_LIST_TR_POLY, PVR_TXRFMT_RGB565 | PVR_TXRFMT_NONTWIDDLED, 256, 256, picture, PVR_FILTER_BILINEAR);
	c.gen.culling = PVR_CULLING_NONE;
	c.depth.comparison = PVR_DEPTHCMP_ALWAYS;
	c.depth.write = PVR_DEPTHWRITE_DISABLE;
	pvr_poly_compile(&picture_hdr, &c);
	return 0;
}

void ui_picture(const u16 *rows, int y, int n)
{
	volatile u32 *to = (volatile u32 *)picture + y * 128;
	const u32 *from = (const u32 *)rows;

	for (; n; n--, to += 128, from += 120)
		for (int x = 0; x < 120; x++)
			to[x] = from[x];
}

/* ---- pieces ---- */

static void use(const pvr_poly_hdr_t *h)
{
	if (h == hdr)
		return;
	hdr = h;
	u32 *d = pvr_dr_target();

	for (int i = 0; i < 8; i++)
		d[i] = ((const u32 *)h)[i];
	pvr_dr_commit(d);
}

static void vertex(float x, float y, float tu, float tv, u32 argb, bool end)
{
	pvr_vertex_t *d = pvr_dr_target();

	d->flags = end ? PVR_CMD_VERTEX_EOL : PVR_CMD_VERTEX;
	d->x = x;
	d->y = y;
	d->z = z;
	d->u = tu / TW;
	d->v = tv / TH;
	d->argb = argb;
	d->oargb = 0;
	pvr_dr_commit(d);
}

static void quad(float x0, float y0, float x1, float y1, float u0, float v0, float u1, float v1, u32 above, u32 below)
{
	vertex(x0, y0, u0, v0, above, false);
	vertex(x1, y0, u1, v0, above, false);
	vertex(x0, y1, u0, v1, below, false);
	vertex(x1, y1, u1, v1, below, true);
}

static u32 col(u32 rgb, float a)
{
	return (u32)(a * fade * 255) << 24 | rgb;
}

static u32 mix(u32 a, u32 b, float t)
{
	u32 r = 0;

	for (int i = 0; i < 32; i += 8)
		r |= (u32)((a >> i & 255) * (1 - t) + (b >> i & 255) * t) << i;
	return r;
}

enum { DISC = 0, RING = 64, SOFT = 128 };

/* One of the round shapes, its corners r big and the rest stretched */
static void nine(int kind, float x, float y, float w, float h, float r, u32 above, u32 below)
{
	float xs[4] = { x, x + r, x + w - r, x + w }, ys[4] = { y, y + r, y + h - r, y + h };
	static const float at[4] = { 0.5f, 32, 32, 63.5f };

	for (int j = 0; j < 3; j++) {
		u32 a = mix(above, below, (ys[j] - y) / h), b = mix(above, below, (ys[j + 1] - y) / h);

		if (ys[j + 1] <= ys[j])
			continue;
		for (int i = 0; i < 3; i++)
			if (xs[i + 1] > xs[i] && !(kind == RING && i == 1 && j == 1))
				quad(xs[i], ys[j], xs[i + 1], ys[j + 1], 448 + at[i], kind + at[j], 448 + at[i + 1], kind + at[j + 1], a, b);
	}
}

static void glass(float x, float y, float w, float h, float r, u32 above, u32 below, float a)
{
	nine(SOFT, x - 14, y - 8, w + 28, h + 30, 30, col(0, 0.45f * a), col(0, 0.6f * a));
	nine(DISC, x, y, w, h, r, col(above, a), col(below, a));
	nine(DISC, x + 2, y + 2, w - 4, r * 1.7f, r * 0.85f, col(0xffffff, 0.22f * a), col(0xffffff, 0.03f * a));
	nine(RING, x, y, w, h, r, col(0xffffff, 0.45f * a), col(0xffffff, 0.12f * a));
}

static float text_width(int size, const char *s)
{
	float w = 0;

	for (; *s; s++)
		if (*s >= 32 && *s < 127)
			w += glyphs[size][*s - 32].step;
	return w;
}

/* y is the baseline. Nothing is drawn outside x0 to x1 */
static void text_in(int size, float x, float y, u32 argb, const char *s, float x0, float x1)
{
	x = floorf(x);
	y = floorf(y);
	for (; *s; s++) {
		const struct glyph *g;
		float l, r, cut_l, cut_r;

		if (*s < 32 || *s >= 127)
			continue;
		g = &glyphs[size][*s - 32];
		l = x + g->dx;
		r = l + g->w;
		cut_l = l < x0 ? x0 - l : 0;
		cut_r = r > x1 ? r - x1 : 0;
		if (g->w && cut_l + cut_r < g->w)
			quad(l + cut_l, y + g->dy, r - cut_r, y + g->dy + g->h,
			     g->x + cut_l, g->y, g->x + g->w - cut_r, g->y + g->h, argb, argb);
		x += g->step;
	}
}

static void text(int size, float x, float y, u32 rgb, float a, const char *s)
{
	use(&text_hdr);
	text_in(size, x + 1, y + 1, col(0, 0.5f * a), s, -999, 999);
	text_in(size, x, y, col(rgb, a), s, -999, 999);
}

/* Too long: cut, or if it's the chosen one, slid along */
static void text_fit(int size, float x, float y, float w, u32 rgb, float a, const char *s, bool slide)
{
	float all = text_width(size, s), off = 0;
	char cut[64];

	use(&text_hdr);
	if (all > w && slide) {
		float over = all - w + 6, t = fmodf((u->frame - u->sel_frame) / 60.0f, over / 40 * 2 + 3);

		t -= 1.5f;
		off = t < 0 ? 0 : t < over / 40 ? t * 40 : t < over / 40 + 1.5f ? over : over - (t - over / 40 - 1.5f) * 40;
		off = off < 0 ? 0 : off;
	} else if (all > w) {
		size_t n = strlen(s);

		n = n > sizeof(cut) - 4 ? sizeof(cut) - 4 : n;
		do {
			memcpy(cut, s, n);
			strcpy(cut + n, "...");
		} while (text_width(size, cut) > w && --n);
		s = cut;
	}
	text_in(size, x - off + 1, y + 1, col(0, 0.5f * a), s, x, x + w);
	text_in(size, x - off, y, col(rgb, a), s, x, x + w);
}

/* ---- the screen ---- */

/* Behind it all, with a hole where the game is */
static void background(void)
{
	const struct ui_size *v = &pvr_view;
	float x0 = v->left, y0 = v->top, x1 = x0 + 240 * v->sx, y1 = y0 + 160 * v->sy;
	u32 top = mix(0xff000000, 0xff150f38, u->open), bottom = mix(0xff000000, 0xff43309a, u->open);
	u32 a = mix(top, bottom, y0 / 480), b = mix(top, bottom, y1 / 480);

	z = Z_BACK;
	use(&back_hdr);
	if (u->playing < 0) {
		quad(0, 0, 640, 480, 0, 0, 0, 0, top, bottom);
		return;
	}
	quad(0, 0, 640, y0, 0, 0, 0, 0, top, a);
	quad(0, y1, 640, 480, 0, 0, 0, 0, b, bottom);
	quad(0, y0, x0, y1, 0, 0, 0, 0, a, b);
	quad(x1, y0, 640, y1, 0, 0, 0, 0, a, b);
}

static void ribbons(void)
{
	static const struct { float y, high, wide, speed; u32 rgb; float a; } r[] = {
		{ 150, 46, 110, 0.31f, 0x7d66ff, 0.20f }, { 270, 60, 150, -0.23f, 0x3f7dff, 0.16f },
		{ 385, 38, 80, 0.42f, ORANGE, 0.20f },
	};
	float t = u->frame / 60.0f;

	for (int i = 0; i < 3; i++)
		for (int side = 0; side < 2; side++)
			for (int k = 0; k <= 20; k++) {
				float x = k * 32, p = x / 190 + t * r[i].speed + i * 2;
				float mid = r[i].y + sinf(p) * r[i].high + sinf(p * 0.43f + t * 0.2f) * 30;
				float half = r[i].wide * (0.55f + 0.45f * sinf(p * 0.7f + 1)) / 2;
				float edge = side ? mid + half : mid - half;
				bool end = k == 20;

				vertex(x, side ? mid : edge, 456, 200, col(r[i].rgb, side ? r[i].a : 0), false);
				vertex(x, side ? edge : mid, 456, 200, col(r[i].rgb, side ? 0 : r[i].a), end);
			}
}

static float button(float x, float y, const char *letter, u32 rgb, const char *label)
{
	float w = letter[1] ? text_width(SMALL, letter) + 16 : 24;

	use(&over_hdr);
	nine(DISC, x, y - 12, w, 24, 12, col(mix(rgb, 0xffffff, 0.35f) & 0xffffff, 1), col(rgb, 1));
	nine(RING, x, y - 12, w, 24, 12, col(0xffffff, 0.7f), col(0xffffff, 0.2f));
	text(SMALL, x + (w - text_width(SMALL, letter)) / 2, y + 5, 0xffffff, 1, letter);
	text(SMALL, x + w + 7, y + 5, PALE, 1, label);
	return x + w + 7 + text_width(SMALL, label) + 20;
}

static void triangle(float x, float y, float s, u32 argb)
{
	vertex(x, y - s, 456, 200, argb, false);
	vertex(x + s * 1.6f, y, 456, 200, argb, false);
	vertex(x, y + s, 456, 200, argb, true);
}

static void header(float in)
{
	char s[16];
	float y = 48 - (1 - in) * 60, x = 24;

	use(&over_hdr);
	nine(SOFT, x - 12, y - 40, 190, 56, 28, col(ORANGE, 0.25f), col(ORANGE, 0.25f));
	text(BIG, x, y, 0xffffff, 1, "GBA");
	text(BIG, x + text_width(BIG, "GBA"), y, ORANGE, 1, "-dc");
	snprintf(s, sizeof(s), "%d:%02d", u->hour, u->minute);
	use(&over_hdr);
	glass(550, y - 24, 74, 28, 14, 0x54449f, 0x2c2168, 0.8f);
	text(BODY, 587 - text_width(BODY, s) / 2, y - 4, 0xffffff, 1, s);
}

static void preview(float x, float y, float w, float h)
{
	u32 c = col(0xffffff, u->preview);
	/* the texture is as big as the text's in quad()'s eyes */
	const float right = 239.5f * TW / 256, low = 159.5f * TH / 256;

	use(&picture_hdr);
	quad(x, y, x + w, y + h, 0.5f * TW / 256, 0.5f * TH / 256, right, low, c, c);
}

static void window(void)
{
	const float x = 24, y = 84, w = 320, h = 160 * 4 / 3.0f;

	use(&over_hdr);
	if (u->playing >= 0 && u->preview > 0) {
		preview(x, y, w, h);
		return;
	}
	if (u->playing >= 0) {
		nine(DISC, x, y, w, 70, 4, col(0xffffff, 0.13f), col(0xffffff, 0));
		nine(DISC, x + 8, y + 8, 78, 22, 11, col(0, 0.6f), col(0, 0.6f));
		text(SMALL, x + 47 - text_width(SMALL, "Paused") / 2, y + 24, 0xffffff, 1, "Paused");
		return;
	}
	nine(DISC, x, y, w, h, 6, col(0x0b0820, 0.92f), col(0x1d1450, 0.92f));
	nine(DISC, x, y, w, 80, 6, col(0xffffff, 0.12f), col(0xffffff, 0));
	if (u->loading) {
		const char *name = u->games[u->sel].name;
		float n = text_width(BODY, name);

		text(SMALL, x + w / 2 - text_width(SMALL, "Loading") / 2, y + 76, DIM, 1, "Loading");
		text_fit(BODY, n > 288 ? x + 16 : x + (w - n) / 2, y + 102, 288, 0xffffff, 1, name, false);
		use(&over_hdr);
		nine(DISC, x + 40, y + 124, 240, 14, 7, col(0, 0.6f), col(0, 0.4f));
		nine(DISC, x + 40, y + 124, 14 + 226 * u->progress, 14, 7, col(0xffc27a, 1), col(ORANGE, 1));
		nine(RING, x + 40, y + 124, 240, 14, 7, col(0xffffff, 0.4f), col(0xffffff, 0.2f));
	} else {
		float beat = 1 + 0.04f * sinf(u->frame / 25.0f), s = 34 * beat;
		const char *m = u->message ? u->message : "Pick a game";

		nine(SOFT, x + w / 2 - 70, y + 86 - 70, 140, 140, 70, col(ORANGE, 0.35f), col(ORANGE, 0.35f));
		nine(DISC, x + w / 2 - s, y + 86 - s, 2 * s, 2 * s, s, col(0xffb05c, 1), col(0xe8650a, 1));
		nine(RING, x + w / 2 - s, y + 86 - s, 2 * s, 2 * s, s, col(0xffffff, 0.7f), col(0xffffff, 0.2f));
		triangle(x + w / 2 - 10, y + 86, 17, col(0xffffff, 1));
		text(BODY, x + w / 2 - text_width(BODY, m) / 2, y + 160, 0xffffff, 1, m);
		if (u->preview > 0 && !u->message)
			preview(x, y, w, h);
	}
}

static void card(float in)
{
	const struct game *it = u->count ? &u->games[u->sel] : NULL;
	float x = 16, y = 320 + (1 - in) * 180;
	char s[64];

	use(&over_hdr);
	glass(x, y, 336, 92, 14, 0x54449f, 0x231a58, 0.82f);
	if (!it)
		return;
	text_fit(BODY, x + 16, y + 30, 304, 0xffffff, 1, it->name, true);
	if (it->size >= 1 << 20)
		snprintf(s, sizeof(s), "%lu MB", (unsigned long)(it->size + (1 << 19)) >> 20);
	else
		snprintf(s, sizeof(s), "%lu KB", (unsigned long)it->size >> 10);
	if (u->region)
		snprintf(s + strlen(s), sizeof(s) - strlen(s), "   %s   %.4s", u->region, u->code);
	text(SMALL, x + 16, y + 52, PALE, 1, s);
	text(SMALL, x + 16, y + 74, u->sel == u->playing ? 0xffb05c : DIM, 1,
	     u->sel == u->playing ? "Playing now" : u->fits ? "Loads whole" : "Big one: may load as you play");
}

static void list(float in)
{
	float x = 364 + (1 - in) * 300, y = 76, w = 260;
	char s[24];

	use(&over_hdr);
	glass(x, y, w, 336, 14, 0x54449f, 0x231a58, 0.82f);
	text(BODY, x + 16, y + 27, 0xffffff, 1, "Games");
	snprintf(s, sizeof(s), "%d of %d", u->count ? u->sel + 1 : 0, u->count);
	text(SMALL, x + w - 16 - text_width(SMALL, s), y + 26, DIM, 1, s);
	use(&over_hdr);
	quad(x + 12, y + 37, x + w - 12, y + 38, 450, 194, 462, 206, col(0xffffff, 0.25f), col(0xffffff, 0.25f));
	for (int i = 0; i < UI_ROWS && u->top + i < u->count; i++) {
		int n = u->top + i;
		float ry = y + 44 + i * 26, left = x + 16;

		if (n == u->sel) {
			float glow = 0.35f + 0.15f * sinf(u->frame / 18.0f);

			use(&over_hdr);
			nine(SOFT, x - 4, ry - 10, w, 46, 22, col(ORANGE, glow), col(ORANGE, glow));
			nine(DISC, x + 7, ry, w - 22, 26, 9, col(0xffa94d, 1), col(0xe8650a, 1));
			nine(DISC, x + 9, ry + 1, w - 26, 12, 6, col(0xffffff, 0.35f), col(0xffffff, 0.08f));
		}
		if (n == u->playing) {
			use(&over_hdr);
			triangle(left, ry + 13, 5, col(n == u->sel ? 0xffffff : 0xffb05c, 1));
			left += 14;
		}
		text_fit(BODY, left, ry + 19, x + w - 22 - left, n == u->sel ? 0xffffff : PALE, 1, u->games[n].name, n == u->sel);
	}
	if (u->count > UI_ROWS) {
		float all = UI_ROWS * 26, bar = all * UI_ROWS / u->count;

		bar = bar < 20 ? 20 : bar;
		use(&over_hdr);
		nine(DISC, x + w - 10, y + 44, 4, all, 2, col(0, 0.4f), col(0, 0.4f));
		nine(DISC, x + w - 10, y + 44 + (all - bar) * u->top / (u->count - UI_ROWS), 4, bar, 2, col(0xffffff, 0.8f), col(PALE, 0.8f));
	}
}

static void controls(float in)
{
	static const struct { const char *key; u32 rgb; const char *what; } keys[2][9] = {
		{
			{ "A", 0xd8342b, "A" }, { "B", 0x2b6fd8, "B" }, { "Y", 0x2f9e44, "Select" }, { "START", 0x6d62a8, "Start" },
			{ "L", 0x6d62a8, "L" }, { "R", 0x6d62a8, "R" }, { "X", 0xd9a514, "Menu" },
			{ "R + X", 0x6d62a8, "Screenshot" }, { "L + X", 0x6d62a8, "Profile 10 seconds" },
		}, {
			{ "A", 0xd8342b, "Play or resume" }, { "B", 0x2b6fd8, "Back to game" }, { "X", 0xd9a514, "Back to game" },
			{ "Y", 0x2f9e44, "Options" }, { "START", 0x6d62a8, "Restart the game" },
			{ "UP / DOWN", 0x6d62a8, "Choose" }, { "LEFT / RIGHT", 0x6d62a8, "Page" },
			{ "L", 0x6d62a8, "Controls" }, { "R + X", 0x6d62a8, "Screenshot" },
		},
	};
	float y = 76 + (1 - in) * 30, all = fade;

	fade *= in;
	use(&over_hdr);
	glass(16, y, 608, 336, 14, 0x54449f, 0x231a58, 0.98f);
	for (int c = 0; c < 2; c++) {
		float x = 36 + c * 304;

		text(BODY, x, y + 28, 0xffb05c, 1, c ? "In the menu" : "In a game");
		for (int i = 0; i < 9; i++) {
			const char *key = keys[c][i].key;
			float ky = y + 54 + i * 27, w = key[1] ? text_width(SMALL, key) + 16 : 24;

			/* the keys end in line, so what they do starts in line */
			button(x + 112 - w, ky, key, keys[c][i].rgb, keys[c][i].what);
		}
	}
	text(SMALL, 36, y + 318, DIM, 1, "D-pad or stick to move.  A + B + Y + START + L + R together: quit");
	fade = all;
}

static void options(float in)
{
	static const char *const skips[UI_SKIPS] = { "Off", "Automatic", "1 of 2", "2 of 3" };
	static const char *const logos[3] = { "Off", "On", "No BIOS" };
	static const char *const what[UI_OPTIONS][4] = {
		{ "Twice the size, every pixel the same", "The whole TV, 4:3", "The whole TV, 4:3, edges softened" },
		{ "Draw every frame. A slow game slows down", "Leave out pictures only when a game falls behind",
		  "Draw every second frame", "Draw every third frame" },
		[OPT_SAVES] = { "See what is on the VMUs, and delete it" },
		[OPT_LOGO] = { "Games start at once", "Games start with the GBA's own logo", "The logo needs a gba_bios.bin beside the games" },
	};
	const int now[UI_OPTIONS] = { ui_size, ui_skip, !bios_rom ? 2 : bios_logo, 0 };
	float x = 120, y = 114 + (1 - in) * 30, w = 400, all = fade;

	fade *= in;
	use(&over_hdr);
	glass(x, y, w, 248, 14, 0x54449f, 0x231a58, 0.98f);
	text(BODY, x + 20, y + 30, 0xffb05c, 1, "Options");
	for (int i = 0; i < UI_OPTIONS; i++) {
		const char *v = i == OPT_SIZE ? ui_sizes[ui_size].name : i == OPT_SKIP ? skips[ui_skip] : i == OPT_LOGO ? logos[now[i]] : "Open";
		float ry = y + 48 + i * 36, mid = x + 285;

		if (i == u->option) {
			use(&over_hdr);
			nine(DISC, x + 10, ry, w - 20, 30, 9, col(0xffa94d, 1), col(0xe8650a, 1));
			nine(DISC, x + 12, ry + 1, w - 24, 14, 6, col(0xffffff, 0.35f), col(0xffffff, 0.08f));
			vertex(x + 186, ry + 15, 456, 200, col(0xffffff, 1), false);
			vertex(x + 195, ry + 9, 456, 200, col(0xffffff, 1), false);
			vertex(x + 195, ry + 21, 456, 200, col(0xffffff, 1), true);
			triangle(x + 375, ry + 15, 6, col(0xffffff, 1));
		}
		text(BODY, x + 22, ry + 21, i == u->option ? 0xffffff : PALE, 1, i == OPT_SIZE ? "Screen" : i == OPT_SKIP ? "Frame skip" : i == OPT_LOGO ? "GBA logo" : "Saves");
		text(BODY, mid - text_width(BODY, v) / 2, ry + 21, i == u->option ? 0xffffff : PALE, 1, v);
	}
	text(SMALL, x + 22, y + 220, DIM, 1, what[u->option][now[u->option]]);
	fade = all;
}

static void saves(float in)
{
	const struct ui_files *f = u->files;
	float x = 16, y = 76 + (1 - in) * 30, w = 608, all = fade;
	const struct ui_file *it;
	char s[80];

	fade *= in;
	use(&over_hdr);
	glass(x, y, w, 336, 14, 0x54449f, 0x231a58, 0.98f);
	text(BODY, x + 20, y + 28, 0xffb05c, 1, "Saves");
	if (!f->vmus)
		snprintf(s, sizeof(s), "No VMU");
	else if (f->room < 0)
		snprintf(s, sizeof(s), "VMU %s can't be read", f->vmu);
	else
		snprintf(s, sizeof(s), "VMU %s:  %d blocks free", f->vmu, f->room);
	text(SMALL, x + w - 20 - text_width(SMALL, s), y + 27, PALE, 1, s);
	if (f->vmus && f->room >= 0 && !f->count)
		text(BODY, x + w / 2 - text_width(BODY, "Nothing on it") / 2, y + 170, DIM, 1, "Nothing on it");
	for (int i = 0; i < UI_FILE_ROWS && f->top + i < f->count; i++) {
		bool on = f->top + i == f->sel;
		float ry = y + 42 + i * 28;

		it = &f->file[f->top + i];
		if (on) {
			use(&over_hdr);
			nine(DISC, x + 10, ry, w - 20, 26, 9, col(0xffa94d, 1), col(0xe8650a, 1));
			nine(DISC, x + 12, ry + 1, w - 24, 12, 6, col(0xffffff, 0.35f), col(0xffffff, 0.08f));
		}
		text_fit(BODY, x + 22, ry + 19, 330, on ? 0xffffff : it->ours ? 0xffb05c : PALE, 1, *it->title ? it->title : it->name, false);
		text(SMALL, x + 368, ry + 18, on ? 0xffffff : DIM, 1, it->name);
		snprintf(s, sizeof(s), "%d block%s", it->blocks, it->blocks == 1 ? "" : "s");
		text(SMALL, x + w - 24 - text_width(SMALL, s), ry + 18, on ? 0xffffff : PALE, 1, s);
	}
	if (f->said)
		text(SMALL, x + 22, y + 318, 0xffb05c, 1, f->said);
	else if (f->count)
		text(SMALL, x + 22, y + 318, DIM, 1, "In orange: saves made by GBA-dc");
	if (f->ask && f->count) {
		it = &f->file[f->sel];
		use(&over_hdr);
		glass(130, 190, 380, 104, 14, 0x8a3a3a, 0x3a1430, 0.98f);
		text_fit(BODY, 150, 220, 340, 0xffffff, 1, *it->title ? it->title : it->name, false);
		text(SMALL, 150, 242, PALE, 1, "Delete it? It can't be brought back.");
		button(button(150, 270, "A", 0xd8342b, "Delete"), 270, "B", 0x2b6fd8, "Keep it");
	}
	fade = all;
}

/* A word in a pill */
static void pill(float mid, float y, const char *s)
{
	float w = text_width(SMALL, s) + 32;

	use(&over_hdr);
	nine(DISC, mid - w / 2, y, w, 32, 16, col(0x1d1450, 0.85f), col(0x1d1450, 0.85f));
	text(SMALL, mid - w / 2 + 16, y + 21, 0xffffff, 1, s);
}

static void hints(float in)
{
	float x = 24, y = 440 + (1 - in) * 60;
	bool on = u->playing >= 0;

	if (u->controls > 0) {
		button(x, y, "L", 0x6d62a8, "Close");
		return;
	}
	if (u->saves > 0) {
		x = button(x, y, "A", 0xd8342b, "Delete");
		if (u->files->vmus > 1)
			x = button(x, y, "LEFT / RIGHT", 0x6d62a8, "Next VMU");
		x = button(x, y, "START", 0x6d62a8, "Look again");
		button(x, y, "B", 0x2b6fd8, "Close");
		return;
	}
	if (u->options > 0) {
		x = button(x, y, "LEFT / RIGHT", 0x6d62a8, "Change");
		button(x, y, "Y", 0x2f9e44, "Close");
		return;
	}
	x = button(x, y, "A", 0xd8342b, on && u->sel == u->playing ? "Resume" : "Play");
	if (on)
		x = button(x, y, "X", 0xd9a514, "Back to game");
	x = button(x, y, "Y", 0x2f9e44, "Options");
	if (on && u->sel == u->playing)
		x = button(x, y, "START", 0x6d62a8, "Restart");
	button(x, y, "L", 0x6d62a8, "Controls");
}

static void draw_menu(bool translucent)
{
	float in = u->open;

	hdr = NULL;
	fade = 1;
	if (!translucent) {
		background();
		return;
	}
	fade = in;
	z = Z_UNDER;
	use(&under_hdr);
	ribbons();
	glass(pvr_view.left - 8, pvr_view.top - 8, 240 * pvr_view.sx + 16, 160 * pvr_view.sy + 16, 12, 0x6a59bd, 0x2c2168, 0.9f);
	z = Z_OVER;
	header(in);
	window();
	card(in);
	list(in);
	if (u->controls > 0)
		controls(u->controls);
	if (u->options > 0)
		options(u->options);
	if (u->saves > 0)
		saves(u->saves);
	if (u->note)
		pill(380, 18, u->note);
	hints(in);
}

void ui_over_game(const struct ui *what)
{
	const struct ui_size *v = &ui_sizes[ui_size];
	float t = what->open;

	u = what;
	pvr_view.sx = v->sx + (4 / 3.0f - v->sx) * t;
	pvr_view.sy = v->sy + (4 / 3.0f - v->sy) * t;
	pvr_view.left = v->left + (24 - v->left) * t;
	pvr_view.top = v->top + (84 - v->top) * t;
	pvr_view.smooth = t > 0 || v->smooth;
	pvr_over = draw_menu;
}

void ui_frame(const struct ui *what)
{
	ui_over_game(what);
	pvr_show(what->playing >= 0);
}

/* ---- over a game ---- */

static u32 hint_left;
static const char *note;

static void draw_hint(bool translucent)
{
	hdr = NULL;
	if (!translucent)
		return;
	z = Z_OVER;
	fade = 1;
	if (note)
		pill(320, 428, note);
	if (!note && hint_left) {
		fade = hint_left > 30 ? 1 : hint_left / 30.0f;
		use(&over_hdr);
		nine(DISC, 270, 428, 100, 32, 16, col(0x1d1450, 0.8f), col(0x1d1450, 0.8f));
		button(284, 444, "X", 0xd9a514, "Menu");
	}
	hint_left -= hint_left > 0;
	if (!note && !hint_left)
		pvr_over = NULL;
}

void ui_note(const char *what)
{
	note = what;
	if (note && !pvr_over)
		pvr_over = draw_hint;
}

void ui_playing(void)
{
	pvr_view = ui_sizes[ui_size];
	pvr_over = NULL;
	hint_left = 0;
}

void ui_hint(u32 frames)
{
	hint_left = frames;
	pvr_over = draw_hint;
}
