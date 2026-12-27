/* Runs the core on a PC without a window: scripted keys in, screenshots out.
 *   gba-pc game.gba [-n frames] [-k 60:A,90:DOWN+B] [-s 100,200] [-o prefix]
 * -u text: stop once the game logs a line starting with it.
 * Keys are held for 4 frames from the one given; key*20 holds for 20. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <fcntl.h>
#include <unistd.h>
#include <zlib.h>
#include "core/gba.h"
#include "wav.h"

static const char *until;
static bool stop;

void gba_log(const char *text)
{
	puts(text);
	if (until && !strncmp(text, until, strlen(until)))
		stop = true;
}

static int rom_fd;

void rom_read_page(u32 page, u8 *to)
{
	ssize_t n = pread(rom_fd, to, ROM_PAGE, page * ROM_PAGE);

	n = n < 0 ? 0 : n;
	memset(to + n, 0xff, ROM_PAGE - n);
}

static u8 *block;

/* ROM_FRAMES=n: as if there were room for only n pages of 32 KB */
static int load(const char *path)
{
	const char *few = getenv("ROM_FRAMES");
	u32 frames = few ? strtoul(few, NULL, 10) : ROM_MAX_PAGES;
	off_t n;

	rom_fd = open(path, O_RDONLY);
	n = rom_fd < 0 ? -1 : lseek(rom_fd, 0, SEEK_END);
	if (n <= 0 || n > (off_t)(ROM_PAGE * ROM_MAX_PAGES) || frames < 16)
		return -1;
	block = block ? block : malloc(frames * ROM_PAGE);
	rom_open(n, block, frames);
	return 0;
}

static void chunk(FILE *f, const char *type, const u8 *data, u32 n)
{
	u32 crc = crc32(crc32(0, (const u8 *)type, 4), data, n);
	u8 b[4] = { n >> 24, n >> 16, n >> 8, n }, c[4] = { crc >> 24, crc >> 16, crc >> 8, crc };

	fwrite(b, 1, 4, f);
	fwrite(type, 1, 4, f);
	fwrite(data, 1, n, f);
	fwrite(c, 1, 4, f);
}

static void screenshot(const char *path)
{
	static u8 raw[160 * (1 + 240 * 3)], packed[sizeof(raw) + 1024];
	static const u8 head[13] = { 0, 0, 0, 240, 0, 0, 0, 160, 8, 2 };
	uLongf n = sizeof(packed);
	u8 *p = raw;
	FILE *f = fopen(path, "wb");

	if (!f)
		return;
	for (int y = 0; y < 160; y++) {
		*p++ = 0;
		for (int x = 0; x < 240; x++)
			for (int s = 0; s < 15; s += 5) {
				u8 v = g.fb[y][x] >> s & 31;

				*p++ = v << 3 | v >> 2;
			}
	}
	compress(packed, &n, raw, sizeof(raw));
	fwrite("\x89PNG\r\n\x1a\n", 1, 8, f);
	chunk(f, "IHDR", head, 13);
	chunk(f, "IDAT", packed, n);
	chunk(f, "IEND", raw, 0);
	fclose(f);
}

static u16 keys_at(const char *s, u32 frame)
{
	static const char *const names[] = { "A", "B", "SELECT", "START", "RIGHT", "LEFT", "UP", "DOWN", "R", "L" };
	u16 all = 0;

	while (s && *s) {
		char *end;
		u32 from = strtoul(s, &end, 10), len = 4;
		u16 keys = 0;

		s = *end ? end + 1 : end;
		while (*s && *s != ',' && *s != '*') {
			size_t n = strcspn(s, "+,*");

			for (int i = 0; i < 10; i++)
				if (strlen(names[i]) == n && !strncmp(s, names[i], n))
					keys |= 1 << i;
			s += n;
			s += *s == '+';
		}
		if (*s == '*') {
			len = strtoul(s + 1, &end, 10);
			s = end;
		}
		s += *s == ',';
		if (frame >= from && frame < from + len)
			all |= keys;
	}
	return all;
}

static bool listed(const char *s, u32 n)
{
	while (s && *s) {
		char *end;

		if (strtoul(s, &end, 10) == n)
			return true;
		s = *end ? end + 1 : end;
	}
	return false;
}

#ifdef STATS
void stats_frame(u32 frame);
#endif
#ifdef PVRCHECK	/* pc/pvrcheck.c */
extern bool check_wanted, pvr_skip;
void check_start(void);
void check_frame(u32 frame, const char *shot);
int check_shot(const char *path, const char *prefix);
int check_ui(const char *gfx, const char *out, float open, int loading);
#endif

/* -p folder: the menu's picture of a game, 240x160 in RGB565, as <beside the game>/folder/<its file name>.pic.
 * Of some moments in its first 40 seconds, the one with the most to see: what packs worst */
static char pic_path[1024];
static u16 pic[160][240];
static uLongf pic_best;

static void no_line(unsigned y) { (void)y; }

static bool pic_start(const char *game, const char *folder)
{
	const char *slash = strrchr(game, '/'), *file = slash ? slash + 1 : game;
	int n = snprintf(pic_path, sizeof(pic_path), "%.*s%s", (int)(file - game), game, folder);

	mkdir(pic_path, 0777);
	snprintf(pic_path + n, sizeof(pic_path) - n, "/%s.pic", file);
	return access(pic_path, F_OK) != 0;
}

static void pic_frame(u32 i)
{
	static u8 packed[sizeof(g.fb) * 2];
	uLongf n = sizeof(packed);

	video_out = i % 60 == 59 ? video_line : no_line;	/* the next one */
	if (i < 300 || i % 60 || compress(packed, &n, (const u8 *)g.fb, sizeof(g.fb)) != Z_OK || n <= pic_best)
		return;
	pic_best = n;
	for (int y = 0; y < 160; y++)
		for (int x = 0; x < 240; x++) {
			u16 c = g.fb[y][x], v = c >> 5 & 31;

			pic[y][x] = (c & 31) << 11 | v << 6 | (v >> 4) << 5 | (c >> 10 & 31);
		}
}

static int pic_end(void)
{
	FILE *f = fopen(pic_path, "wb");

	if (!f || fwrite(pic, 1, sizeof(pic), f) != sizeof(pic) || fclose(f)) {
		perror(pic_path);
		return 1;
	}
	return 0;
}

#ifdef JITCHECK	/* pc/jitcheck.c */
void jitcheck_start(void);
void jitcheck_frame(void);
int jitcheck_end(u32 frames);
#endif

int main(int argc, char **argv)
{
	const char *after = getenv("AFTER");	/* a game to play for 600 frames first, as if switched from the menu */
	const char *save = getenv("SAVE");	/* the save chip, kept in this file from run to run */
	const char *keys = NULL, *shots = NULL, *out = "shot";
	u32 frames = 600;
	FILE *f;
	clock_t t;

#ifdef PVRCHECK
	if (argc == 4 && !strcmp(argv[1], "--shot")) {
		check_start();
		return check_shot(argv[2], argv[3]);
	}
	if (argc == 6 && !strcmp(argv[1], "--ui")) {
		check_start();
		return check_ui(argv[2], argv[3], atof(argv[4]), atoi(argv[5]));
	}
#endif
	if (argc < 2 || load(after ? after : argv[1])) {
		fprintf(stderr, "usage: %s game.gba [-n frames] [-k keys] [-s frames] [-o prefix]\n", argv[0]);
		return 1;
	}
	for (int i = 2; i + 1 < argc; i += 2)
		switch (argv[i][1]) {
		case 'n': frames = atoi(argv[i + 1]); break;
		case 'k': keys = argv[i + 1]; break;
		case 's': shots = argv[i + 1]; break;
		case 'u': until = argv[i + 1]; break;
		case 'w': wav_open(argv[i + 1]); break;
		case 'o': out = argv[i + 1]; break;
		case 'p':
			if (!pic_start(argv[1], argv[i + 1]))
				return 0;	/* there already */
			frames = 2700;
			keys = "1230:A,1530:A,1830:START,2130:A";	/* past a choice of language */
			break;
		}
#ifdef PVRCHECK
	check_start();
#endif
	if (getenv("BIOS") && (f = fopen(getenv("BIOS"), "rb"))) {	/* a real one, for its start-up */
		static u8 real[0x4000];

		if (fread(real, 1, sizeof(real), f) == sizeof(real))
			bios_rom = real;
		fclose(f);
	}
	gba_reset();
#ifdef JITCHECK
	jitcheck_start();
#endif
	if (after) {
		for (u32 i = 0; i < 600; i++) {
			gba_frame();
#ifdef JITCHECK
			jitcheck_frame();
#endif
		}
		close(rom_fd);
		if (load(argv[1]))
			return 1;
		gba_reset();
#ifdef JITCHECK
		jitcheck_start();
#endif
	}
	if (save && (f = fopen(save, "rb"))) {
		if (!fread(g.save, 1, sizeof(g.save), f))
			fprintf(stderr, "%s is empty\n", save);
		fclose(f);
	}
	t = clock();
	for (u32 i = 1; i <= frames && !stop; i++) {
		gba_keys(keys_at(keys, i));
#ifdef PVRCHECK
		pvr_skip = getenv("SKIP") && i % atoi(getenv("SKIP"));	/* draw every nth only */
		check_wanted = listed(shots, i) || (!shots && i == frames);
#endif
		gba_frame();
		wav_frame();
		if (*pic_path)
			pic_frame(i);
#ifdef JITCHECK
		jitcheck_frame();
#endif
#ifdef STATS
		stats_frame(i);
#endif
		if (!*pic_path && (listed(shots, i) || (!shots && i == frames))) {
			char path[512];

			snprintf(path, sizeof(path), "%s-%u.png", out, i);
			screenshot(path);
#ifdef PVRCHECK
			snprintf(path, sizeof(path), "%s-%u-pvr.ppm", out, i);
			check_frame(i, path);
#endif
		}
	}
	wav_close();
	if (*pic_path)
		return pic_end();
	if (save && save_size() && (f = fopen(save, "wb"))) {
		fwrite(g.save, 1, save_size(), f);
		fclose(f);
	}
#ifdef JITCHECK
	if (jitcheck_end(frames))
		return 1;
#endif
	if (rom.paged)
		fprintf(stderr, "ROM paged: %u frames, %u pages loaded, %u returned\n", rom.frames, rom.loaded, rom.returned);
	fprintf(stderr, "%u frames in %.2f s, pc %08x\n", frames, (double)(clock() - t) / CLOCKS_PER_SEC, g.pc);
	return 0;
}
