/* Where the ROM comes from, and how much RAM it gets */
#include <arch/arch.h>
#include <arch/timer.h>
#include <kos/fs.h>
#include <malloc.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <unistd.h>
#include "rom.h"

#define KEEP (2048 * 1024)	/* for everybody else: a screenshot takes 900 KB */

static file_t file = FILEHND_INVALID;
static char path[256];
struct rom_times rom_times;

/* make ROM=Quake: the one with that in its name, if there is one; or else the first */
#ifndef ROM_NAME
#define ROM_NAME ""
#endif

static int find(const char *dir, char *path, size_t len)
{
	file_t d = fs_open(dir, O_RDONLY | O_DIR);
	const dirent_t *e;
	int found = -1;

	if (d == FILEHND_INVALID)
		return -1;
	while ((e = fs_readdir(d))) {
		size_t n = strlen(e->name);

		if (n > 4 && !strcasecmp(e->name + n - 4, ".gba")) {
			bool wanted = strstr(e->name, ROM_NAME);

			if (found && !wanted)
				snprintf(path, len, "%s/%s", dir, e->name);
			found = 0;
			if (wanted) {
				snprintf(path, len, "%s/%s", dir, e->name);
				break;
			}
		}
	}
	fs_close(d);
	return found;
}

static int read_all(file_t f, uint8_t *p, size_t n)
{
	while (n) {
		ssize_t r = fs_read(f, p, n);

		if (r <= 0)
			return -1;
		p += r;
		n -= r;
	}
	return 0;
}

/* The game can't go on without its page, so keep trying: a disc may need it */
void rom_read_page(u32 page, u8 *to)
{
	u32 at = page * ROM_PAGE, n = rom.size - at < ROM_PAGE ? rom.size - at : ROM_PAGE;
	u64 t = timer_us_gettime64();

	for (int tries = 0; fs_seek(file, at, SEEK_SET) != (off_t)at || read_all(file, to, n); tries++) {
		printf("rom: can't read page %lu\n", (unsigned long)page);
		if (tries == 5)
			arch_exit();
		fs_close(file);
		file = fs_open(path, O_RDONLY);
	}
	memset(to + n, 0xff, ROM_PAGE - n);
	t = timer_us_gettime64() - t;
	rom_times.reads++;
	rom_times.all += t;
	if (t > rom_times.longest)
		rom_times.longest = t;
}

int rom_load(const char *dir, u32 most)
{
	void *keep;
	u8 *block = NULL;
	u32 size, pages, frames, room, used;

	if (find(dir, path, sizeof(path))) {
		printf("rom: no .gba in %s\n", dir);
		return -1;
	}
	file = fs_open(path, O_RDONLY);
	if (file == FILEHND_INVALID) {
		printf("rom: can't open %s\n", path);
		return -1;
	}
	size = fs_total(file);
	pages = (size + ROM_PAGE - 1) / ROM_PAGE;
	printf("rom: %s, %lu bytes\n", path, (unsigned long)size);
	if (!size || pages > ROM_MAX_PAGES) {
		printf("rom: bad size\n");
		return -1;
	}

	/* As much as there is, in one block; cut to size below */
	keep = malloc(KEEP);
	/* KOS prints "Out of memory" each time it can't, so start from what is left, less two pages for
	 * alignment. The top 64 KB are the stack */
	room = (_arch_mem_top - 0x10000 - (uintptr_t)sbrk(0)) / ROM_PAGE - 2;
	frames = most && most < pages ? most : pages;
	for (frames = frames < room ? frames : room; frames >= 16; frames--)
		if ((block = memalign(ROM_PAGE, frames * ROM_PAGE)))
			break;
	free(keep);
	if (!keep || !block) {
		printf("rom: no memory\n");
		return -1;
	}
	used = rom_open(size, block, frames);
	if (used < frames && realloc(block, (used ? used : 1) * ROM_PAGE) != block) {
		printf("rom: block moved\n");	/* newlib shrinks in place */
		return -1;
	}
	printf("rom: %.12s, %lu KB in RAM%s; %lu ms to read\n", (const char *)rom_page(0) + 0xa0,
	       (unsigned long)used * ROM_PAGE / 1024, rom.paged ? ", the rest as needed" : "",
	       (unsigned long)(rom_times.all / 1000));
	memset(&rom_times, 0, sizeof(rom_times));
	return 0;
}
