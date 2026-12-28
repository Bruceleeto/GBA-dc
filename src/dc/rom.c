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
#include "sound.h"

#define KEEP (1088 * 1024)	/* for everybody else: a screenshot takes 900 KB */

static file_t file = FILEHND_INVALID;
static char path[256];
struct rom_times rom_times;
static u8 *block;
static u32 block_pages;
static void (*tell)(float done);	/* while loading */
static u32 expected;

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

	sound_settle();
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
	if (tell)
		tell(rom_times.reads < expected ? (float)rom_times.reads / expected : 1);
}

u32 rom_room(void) { return block_pages * ROM_PAGE; }

/* One block, kept from game to game: nothing gets in between and splits it */
int rom_memory(u32 most)
{
	void *keep = malloc(KEEP);
	u32 room;

	__asm__("" : "+r"(keep));	/* or gcc sees that nobody uses it, and leaves it out */
	/* KOS prints "Out of memory" each time it can't, so start from what is left, less two pages for
	 * alignment. The top 64 KB are the stack */
	room = (_arch_mem_top - 0x10000 - (uintptr_t)sbrk(0)) / ROM_PAGE - 2;
	room = room < ROM_MAX_PAGES ? room : ROM_MAX_PAGES;
	for (room = most && most < room ? most : room; room >= 16; room--)
		if ((block = memalign(ROM_PAGE, room * ROM_PAGE)))
			break;
	free(keep);
	if (!keep || !block) {
		printf("rom: no memory\n");
		return -1;
	}
	block_pages = room;
	printf("rom: %lu KB of RAM for games\n", (unsigned long)rom_room() / 1024);
	return 0;
}

int rom_load(const char *from, void (*progress)(float done))
{
	u32 size, pages, used;

	if (file != FILEHND_INVALID)
		fs_close(file);
	snprintf(path, sizeof(path), "%s", from);
	file = fs_open(path, O_RDONLY);
	if (file == FILEHND_INVALID) {
		printf("rom: can't open %s\n", path);
		return -1;
	}
	size = fs_total(file);
	pages = size / ROM_PAGE + (size % ROM_PAGE != 0);
	printf("rom: %s, %lu bytes\n", path, (unsigned long)size);
	if (size < 0xc0 || pages > ROM_MAX_PAGES) {
		printf("rom: bad size\n");
		return -1;
	}
	memset(&rom_times, 0, sizeof(rom_times));
	expected = pages < block_pages ? pages : block_pages;
	tell = progress;
	used = rom_open(size, block, block_pages);
	tell = NULL;
	printf("rom: %.12s, %lu KB in RAM%s; %lu ms to read\n", (const char *)rom_page(0) + 0xa0,
	       (unsigned long)used * ROM_PAGE / 1024, rom.paged ? ", the rest as needed" : "",
	       (unsigned long)(rom_times.all / 1000));
	memset(&rom_times, 0, sizeof(rom_times));
	return 0;
}
