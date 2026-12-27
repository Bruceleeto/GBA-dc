/* The game list, and what its buttons do. How it looks is in ui.c */
#include <arch/timer.h>
#include <ctype.h>
#include <kos/fs.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <time.h>
#include "jit/jit.h"
#include "menu.h"
#include "pad.h"
#include "ppu.h"
#include "rom.h"
#include "save.h"
#include "sound.h"
#include "ui.h"

static struct game *games;
static struct ui ui = { .playing = -1 };
static char code[5];
static const char *warning;	/* instead of what save.c has to say */
static int looked_at = -1;	/* whose header was read */

/* "Golden Sun (USA) [!].gba" to "Golden Sun" */
static void tidy(char *name, size_t len, const char *file, bool brackets)
{
	size_t n = strlen(file) - 4;
	char s[256];

	snprintf(s, sizeof(s), "%.*s", (int)n, file);
	for (char *c = s; *c; c++)
		if (*c == '_')
			*c = ' ';
	for (char *c = s + 1; !brackets && *s && *c; c++)
		if (c[-1] == ' ' && strchr("([#", *c)) {
			*c = 0;
			break;
		}
	for (n = strlen(s); n && s[n - 1] == ' '; )
		s[--n] = 0;
	snprintf(name, len, "%.*s", (int)len - 1, s);
}

/* And in its roms/. Only if that shows up: dc-tool crashes when asked to open a folder that isn't there */
static void look_in(const char *dir, bool deeper)
{
	char roms[16] = "";
	file_t d = fs_open(dir, O_RDONLY | O_DIR);
	const dirent_t *e;

	if (d == FILEHND_INVALID)
		return;
	while ((e = fs_readdir(d))) {
		size_t n = strlen(e->name);
		struct game *more, *it;

		if (deeper && !strcasecmp(e->name, "roms"))
			snprintf(roms, sizeof(roms), "%s/%.4s", dir, e->name);
		if (n < 5 || strcasecmp(e->name + n - 4, ".gba") || *e->name == '.' ||
		    n + strlen(dir) + 2 > sizeof(it->path))
			continue;
		if (ui.count % 32 == 0) {
			if (!(more = realloc(games, (ui.count + 32) * sizeof(*games))))
				break;
			games = more;
		}
		it = &games[ui.count++];
		snprintf(it->path, sizeof(it->path), "%s/%s", dir, e->name);
		tidy(it->name, sizeof(it->name), e->name, false);
		it->size = e->size > 0 ? e->size : 0;
	}
	fs_close(d);
	if (*roms)
		look_in(roms, false);
}

static int by_name(const void *a, const void *b)
{
	const struct game *x = a, *y = b;
	int d = strcasecmp(x->name, y->name);

	return d ? d : strcasecmp(x->path, y->path);
}

/* A real BIOS is only for its logo, so games do without */
static void find_bios(void)
{
	static const char *const places[] = { "/pc/bios", "/pc", "/cd/bios", "/cd" };
	static u8 real[0x4000] __attribute__((aligned(32)));
	char path[32];

	for (unsigned i = 0; i < sizeof(places) / sizeof(*places) && !bios_rom; i++) {
		file_t f;

		snprintf(path, sizeof(path), "%s/gba_bios.bin", places[i]);
		if ((f = fs_open(path, O_RDONLY)) == FILEHND_INVALID)
			continue;
		if (fs_total(f) == sizeof(real) && fs_read(f, real, sizeof(real)) == sizeof(real))
			bios_rom = real;
		fs_close(f);
		printf("bios: %s%s\n", path, bios_rom ? "" : " isn't one");
	}
}

int menu_start(u32 most)
{
	bool twin = false;

	find_bios();
	look_in("/pc", true);
	look_in("/cd", true);
	if (ui.count)
		qsort(games, ui.count, sizeof(*games), by_name);
	/* Two of the same name: those keep their brackets */
	for (int i = 0; i < ui.count; i++) {
		bool next = i + 1 < ui.count && !strcasecmp(games[i].name, games[i + 1].name);

		if (twin || next)
			tidy(games[i].name, sizeof(games[i].name), strrchr(games[i].path, '/') + 1, true);
		twin = next;
	}
	ui.games = games;
	if (!ui.count)
		ui.message = "No games found";
	printf("menu: %d games\n", ui.count);
	return rom_memory(most);
}

static void move_to(int sel)
{
	int last = ui.count > UI_ROWS ? ui.count - UI_ROWS : 0;

	ui.sel = sel < 0 ? 0 : sel >= ui.count ? ui.count - 1 : sel;
	ui.sel = ui.sel < 0 ? 0 : ui.sel;
	ui.sel_frame = ui.frame;
	/* two rows of what comes next */
	if (ui.top > ui.sel - 2)
		ui.top = ui.sel - 2;
	if (ui.top < ui.sel - UI_ROWS + 3)
		ui.top = ui.sel - UI_ROWS + 3;
	ui.top = ui.top < 0 ? 0 : ui.top > last ? last : ui.top;
}

static void look_at(int i)
{
	static const struct { char c; const char *name; } regions[] = {
		{ 'E', "USA" }, { 'P', "Europe" }, { 'J', "Japan" }, { 'D', "Germany" }, { 'F', "France" }, { 'S', "Spain" },
		{ 'I', "Italy" }, { 'X', "Europe" }, { 'Y', "Europe" }, { 'K', "Korea" }, { 'C', "China" },
	};
	file_t f = fs_open(games[i].path, O_RDONLY);

	looked_at = i;
	ui.region = NULL;
	if (f == FILEHND_INVALID)
		return;
	games[i].size = fs_total(f);
	if (fs_seek(f, 0xac, SEEK_SET) == 0xac && fs_read(f, code, 4) == 4 && isalnum((u8)code[0]) && isalnum((u8)code[3])) {
		ui.region = "Other";
		for (unsigned k = 0; k < sizeof(regions) / sizeof(*regions); k++)
			if (regions[k].c == code[3])
				ui.region = regions[k].name;
	}
	fs_close(f);
	ui.code = code;
}

static void show(void)
{
	static time_t minute;
	time_t now = time(NULL);

	if (now / 60 != minute) {
		struct tm tm;

		minute = now / 60;
		gmtime_r(&now, &tm);	/* the console's clock is local time */
		ui.hour = tm.tm_hour;
		ui.minute = tm.tm_min;
	}
	if (looked_at != ui.sel) {
		ui.region = NULL;
		if (ui.count && !ui.loading && ui.frame - ui.sel_frame > 12)
			look_at(ui.sel);
	}
	if (ui.count)
		ui.fits = games[ui.sel].size <= rom_room();
	ui.frame++;
	ui.note = warning ? warning : save_note();
	ui_frame(&ui);
}

static float ease(float t) { return t * t * (3 - 2 * t); }

enum { MOVE = 14 };	/* frames to open or close */

/* The game runs again while it grows back */
static void close_up(void)
{
	for (int i = MOVE - 1; i > 0; i--) {
		ui.frame++;
		ui.open = ease((float)i / MOVE);
		ui_over_game(&ui);
		gba_keys(0);
		gba_frame();
		sound_play();
	}
	ui_playing();
}

static void loading(float done)
{
	static u64 last;
	u64 now = timer_us_gettime64();

	if (now - last < 33000 && done > 0)
		return;
	last = now;
	ui.progress = done;
	show();
}

static bool start(int i)
{
	int failed;

	sound_pause();
	ui.playing = -1;
	ui.loading = true;
	ui.message = NULL;
	loading(0);
	failed = rom_load(games[i].path, loading);
	ui.loading = false;
	if (failed) {
		ui.message = "That one won't load";
		return false;
	}
	gba_reset();
	save_load(games[i].path);
	jit_start();
	ui.playing = i;
	return true;
}

/* Pressed this frame, or held and repeating */
static u32 pressed(u32 *held)
{
	static int count;
	static u32 before;
	u32 now = pad_read(), new = now & ~before;

	count = now == before ? count + 1 : 0;
	before = *held = now;
	if (count > 20 && count % 4 == 0)
		new |= now & (K_UP | K_DOWN | K_LEFT | K_RIGHT);
	return new;
}

/* The game that was stopped is about to go: its save must be on the VMU, or the player asks twice */
static bool may_leave(void)
{
	if (ui.playing < 0 || warning || save_finish(show))
		return true;
	warning = "Not saved! A again: lose it";
	return false;
}

static void change(int by)
{
	if (ui.option == OPT_SIZE)
		ui_size = (ui_size + UI_SIZES + by) % UI_SIZES;
	else if (ui.option == OPT_LOGO)
		bios_logo = !bios_logo && bios_rom;
	else
		ui_skip = (ui_skip + UI_SKIPS + by) % UI_SKIPS;
}

bool menu(void)
{
	u32 held;

	sound_pause();
	pvr_skip = false;
	warning = NULL;
	save_now();
	pressed(&held);		/* what is down already doesn't count */
	if (ui.playing >= 0)
		move_to(ui.playing);
	for (int i = 0, c = 0, o = 0, help = 0, opts = 0;;) {
		u32 keys = pressed(&held);
		bool on = ui.playing >= 0;

		if ((held & K_QUIT) == K_QUIT)
			return false;
		if (i < MOVE)
			i++;
		ui.open = ease((float)i / MOVE);
		if (keys && !(keys & K_A))
			warning = NULL;
		if (!help && (keys & K_Y || (opts && keys & K_B))) {
			opts = !opts;
			keys = 0;
		}
		o += opts ? o < 10 : -(o > 0);
		ui.options = ease(o / 10.0f);
		if (opts && !(keys & K_X && held & K_R)) {
			if (keys & (K_UP | K_DOWN))
				ui.option = (ui.option + (keys & K_UP ? UI_OPTIONS - 1 : 1)) % UI_OPTIONS;
			if (keys & (K_LEFT | K_RIGHT | K_A))
				change(keys & K_LEFT ? -1 : 1);
			keys = 0;
		}
		if (keys & K_L || (help && keys & (K_A | K_B))) {
			help = !help;
			keys = 0;
		}
		c += help ? c < 10 : -(c > 0);
		ui.controls = ease(c / 10.0f);
		if (keys & K_X && held & K_R) {
			take_shot();
		} else if (help) {
			keys = 0;
		} else if (on && (keys & (K_B | K_X) || (keys & K_A && ui.sel == ui.playing))) {
			break;
		} else if (keys & K_A && ui.count) {
			if (may_leave() && start(ui.sel))
				break;
		} else if (keys & K_START && on && ui.sel == ui.playing) {
			gba_reset();
			jit_start();
			break;
		}
		if (keys & (K_UP | K_DOWN))
			move_to(keys & K_UP ? ui.sel ? ui.sel - 1 : held & ~K_UP ? 0 : ui.count - 1 :
				ui.sel + 1 < ui.count ? ui.sel + 1 : 0);
		else if (keys & K_LEFT)
			move_to(ui.sel - UI_ROWS);
		else if (keys & K_RIGHT)
			move_to(ui.sel + UI_ROWS);
		show();
	}
	ui.controls = ui.options = 0;
	close_up();
	return true;
}

bool menu_boot(const char *part)
{
	for (int i = 0; i < ui.count; i++)
		if (strstr(games[i].path, part)) {
			ui.open = 1;
			move_to(i);
			if (!start(i))
				return false;
			close_up();
			return true;
		}
	return false;
}
