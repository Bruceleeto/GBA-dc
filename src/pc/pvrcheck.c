/* Both renderers on the same frames, compared. Needs libpvr: make pvrcheck */
#ifdef PVRCHECK
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <dc/pvr.h>
#include "kos_pvr.h"
#include "core/gba.h"
#include "dc/ppu.h"
#include "dc/ui.h"

void kos_pvr_present(void) {}
uint64_t timer_us_gettime64(void) { return 0; }

int pvr_init(const pvr_init_params_t *p)
{
	kos_pvr_set_presort(p->autosort_disabled);
	kos_pvr_set_vertex_bytes(p->vertex_buf_size);
	kos_pvr_set_opb_sizes((const int *)p->opb_sizes);
	kos_pvr_set_opb_overflow(p->opb_overflow_count);
	return kos_pvr_init();
}

void check_frame(u32 frame, const char *shot);

extern bool check_wanted;	/* false: libpvr doesn't draw */
static void both(unsigned y)
{
	video_line(y);
	pvr_line(y);
}

void check_start(void)
{
	if (pvr_start()) {
		fprintf(stderr, "pvr_start failed\n");
		exit(1);
	}
	video_out = both;
	setvbuf(stdout, NULL, _IOLBF, 0);
}

/* A frame saved on the console (pvr_save), through both renderers: prefix-soft.ppm, prefix-pvr.ppm */
int check_shot(const char *path, const char *prefix)
{
	static struct line lines[160];
	static u16 backs[160];
	bool have_backs;
	FILE *f = fopen(path, "rb");
	char out[512];

	if (!f || !fread(lines, sizeof(lines), 1, f) || !fread(g.vram, sizeof(g.vram), 1, f) ||
	    !fread(g.pal, sizeof(g.pal), 1, f) || !fread(g.oam, sizeof(g.oam), 1, f)) {
		fprintf(stderr, "can't read %s\n", path);
		return 1;
	}
	have_backs = fread(backs, sizeof(backs), 1, f);	/* older shots don't */
	fclose(f);
	for (u32 i = 0; i < sizeof(g.vram); i += 32)
		vram_touch(i);
	g.pal_stamp = video_time;
	check_wanted = true;
	for (int frame = 0; frame < 4; frame++)		/* the PVR shows an earlier one */
		for (unsigned y = 0; y < 160; y++) {
			memcpy(g.io, lines[y].io, sizeof(lines[y].io));
			memcpy(g.bg_ref, lines[y].ref, sizeof(g.bg_ref));
			g.io[VCOUNT >> 1] = y;
			if (have_backs)
				g.pal[0] = backs[y];
			both(y);
		}
	snprintf(out, sizeof(out), "%s-pvr.ppm", prefix);
	check_frame(0, out);
	snprintf(out, sizeof(out), "%s-soft.ppm", prefix);
	if (!(f = fopen(out, "wb")))
		return 1;
	fprintf(f, "P6\n240 160\n255\n");
	for (int i = 0; i < 240 * 160; i++)
		for (int s = 0; s < 15; s += 5) {
			u8 v = g.fb[i / 240][i % 240] >> s & 31;

			fputc(v << 3 | v >> 2, f);
		}
	fclose(f);
	return 0;
}

/* The menu, over a frame saved on the console or with no game: src/dc/ui.c */
int check_ui(const char *gfx, const char *out, float open, int loading)
{
	static const char *const names[] = { "Advance Wars", "Castlevania - Aria of Sorrow", "Doom", "Drill Dozer",
		"F-Zero - Maximum Velocity", "Golden Sun", "Mario Kart - Super Circuit", "Metroid Fusion",
		"Pokemon - FireRed Version", "Quake", "Sonic Advance", "Super Mario Advance 3 - Yoshi's Island",
		"Wario Land 4", "Zelda - The Minish Cap" };
	static struct game games[14];
	static u8 rgb[480][640][3];
	bool game = strcmp(gfx, "-");
	struct ui ui = { .games = games, .count = 14, .sel = game ? 6 : 8, .playing = game ? 6 : -1, .open = open, .frame = 400,
			 .sel_frame = 380, .region = "Europe", .code = "AMKP", .fits = true, .hour = 14, .minute = 8,
			 .loading = loading, .progress = 0.6f };
	FILE *f;

	for (int i = 0; i < 14; i++) {
		strcpy(games[i].name, names[i]);
		games[i].size = 4 << 20;
	}
	ui.controls = getenv("UI_CONTROLS") != NULL;
	ui.options = getenv("UI_OPTIONS") != NULL;
	ui.note = getenv("UI_NOTE");
	if (getenv("UI_SAVES")) {
		static struct ui_files list = { .vmu = "A1", .vmus = 2, .room = 87, .count = 6, .sel = 1, .file = {
			{ "GBAAMKP00", "Mario Kart - Super Circuit (Euro", 8, true }, { "GBABPRE00", "Pokemon - FireRed Version (USA)", 61, true },
			{ "SONICADV_SYS", "SONIC ADVENTURE", 10, false }, { "SONICADV_INT", "", 18, false },
			{ "GBAA3AE00", "Super Mario Advance 3 - Yoshi's", 5, true }, { "EVO_DATA.001", "Soul Calibur", 11, false } } };

		list.ask = atoi(getenv("UI_SAVES")) == 2;
		ui.saves = 1;
		ui.files = &list;
	}
	ui_size = getenv("UI_SIZE") ? atoi(getenv("UI_SIZE")) : 0;
	ui_skip = getenv("UI_SKIP") ? atoi(getenv("UI_SKIP")) : 0;
	ui.option = getenv("UI_OPTION") ? atoi(getenv("UI_OPTION")) : ui_skip > 0;
	if (ui_start() || (game && check_shot(gfx, out)))
		return 1;
	if (getenv("UI_PREVIEW") && (f = fopen(getenv("UI_PREVIEW"), "rb"))) {
		static u16 pic[160][240];

		if (fread(pic, 1, sizeof(pic), f) == sizeof(pic))
			ui_picture(pic[0], 0, 160);
		fclose(f);
		ui.preview = 1;
	}
	check_wanted = true;
	for (int i = 0; i < 4; i++)
		ui_frame(&ui);
	if (!kos_pvr_read_front(&rgb[0][0][0], 640 * 3, 640, 480) || !(f = fopen(out, "wb")))
		return 1;
	fprintf(f, "P6\n640 480\n255\n");
	fwrite(rgb, 1, sizeof(rgb), f);
	return fclose(f);
}

/* Of the four PVR pixels to a GBA one, the nearest counts: rotated edges are finer than the GBA's */
void check_frame(u32 frame, const char *shot)
{
	static u8 rgb[480][640][3];
	unsigned off = 0, far = 0;
	FILE *f;

	if (!kos_pvr_read_front(&rgb[0][0][0], 640 * 3, 640, 480)) {
		printf("frame %u: nothing drawn\n", frame);
		return;
	}
	for (int y = 0; y < 160; y++)
		for (int x = 0; x < 240; x++) {
			int best = 255;

			for (int k = 0; k < 4; k++) {
				const u8 *p = rgb[80 + y * 2 + (k >> 1)][80 + x * 2 + (k & 1)];
				int worst = 0;

				for (int c = 0; c < 3; c++) {
					int d = abs((p[c] >> 3) - (g.fb[y][x] >> 5 * c & 31));

					worst = d > worst ? d : worst;
				}
				best = worst < best ? worst : best;
			}
			off += best > 1;
			far += best > 4;
		}
	if (getenv("SHOTDUMP"))
		pvr_save(getenv("SHOTDUMP"));
	printf("frame %u: %u pixels off, %u far off, missing %x\n", frame, off, far, pvr_missing);
	pvr_missing = 0;
	if ((f = fopen(shot, "wb"))) {
		fprintf(f, "P6\n480 320\n255\n");
		for (int y = 80; y < 400; y++)
			fwrite(rgb[y][80], 3, 480, f);
		fclose(f);
	}
}
#endif
