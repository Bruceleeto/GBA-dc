/* The cartridge. All of it in RAM if it fits; if not, RAM is a cache of 32 KB pages (the idea
 * is gpSP's), filled by rom_read_page(). Compiled code has its constants inside and doesn't
 * need its page any more, so only data and new code bring pages in. */
#include <string.h>
#include "gba.h"

#define NONE 0xffff
#define MB_PAGES (0x100000 / ROM_PAGE)

struct rom rom;
u32 rom_map[ROM_MAX_PAGES * 3];
static u8 blank[ROM_PAGE] __attribute__((aligned(32)));
static u8 *mem;
static u16 owner[ROM_MAX_PAGES], where[ROM_MAX_PAGES];	/* page in a frame, frame of a page */
static u16 spare[ROM_MAX_PAGES];
static u32 nspare, hand;

static bool same(const u8 *p, u32 n) { return p[0] == 0xff && !memcmp(p, p + 1, n - 1); }
static u8 *frame(u32 f) { return mem + f * ROM_PAGE; }

/* Nintendo's save libraries leave their name in the ROM. Pages come in order. */
static void look_for_save(const u8 *p)
{
	static const struct { const char *name; u8 type; } ids[] = {
		{ "FLASH1M_V", SAVE_FLASH128 }, { "FLASH512_V", SAVE_FLASH64 },
		{ "FLASH_V", SAVE_FLASH64 }, { "SRAM_V", SAVE_SRAM }, { "SRAM_F_V", SAVE_SRAM },
		{ "EEPROM_V", SAVE_EEPROM },
	};
	static u8 seam[24];	/* the end of the page before, the start of this one */

	if (rom.save_type != SAVE_NONE)
		return;
	memcpy(seam + 12, p, 12);
	for (int part = 0; part < 2; part++) {
		const u8 *s = part ? p : seam;
		u32 n = part ? ROM_PAGE - 12 : 12;

		for (u32 off = 0; off <= n; off += 4) {
			if (s[off] != 'F' && s[off] != 'S' && s[off] != 'E')
				continue;
			for (unsigned k = 0; k < sizeof(ids) / sizeof(*ids); k++)
				if (!memcmp(s + off, ids[k].name, strlen(ids[k].name))) {
					rom.save_type = ids[k].type;
					return;
				}
		}
	}
	memcpy(seam, p + ROM_PAGE - 12, 12);
}

/* p = NULL: not at hand. The recompiler's code finds pages by rom_map, which holds what to add
 * to the GBA address, for each of the ROM's three places in the memory map. */
static void put_page(u32 i, u8 *p)
{
	rom.page[i] = p;
	if ((i + 1) * ROM_PAGE <= rom.size)
		for (u32 k = 0; k < 3; k++)
			rom_map[k * ROM_MAX_PAGES + i] =
				p ? (u32)(uintptr_t)p - (0x08000000 + k * 0x02000000 + i * ROM_PAGE) : 0;
}

static void give(u32 i, u32 f)
{
	owner[f] = i;
	where[i] = f;
	put_page(i, frame(f));
}

/* Two hands go round the frames. The first takes pages out of the maps but leaves them where
 * they are; who still needs one gets it back in rom_miss(). What the second hand, a quarter
 * behind, still finds out of the maps wasn't wanted meanwhile. */
static u32 free_frame(void)
{
	u32 n = rom.frames;

	if (nspare)
		return spare[--nspare];
	for (;;) {
		u32 back = (hand + n - n / 4) % n;

		if (owner[hand] != NONE)
			put_page(owner[hand], NULL);
		hand = (hand + 1) % n;
		if (owner[back] == NONE)
			return back;
		if (!rom.page[owner[back]]) {
			where[owner[back]] = NONE;
			owner[back] = NONE;
			return back;
		}
	}
}

const u8 *rom_miss(u32 i)
{
	u32 f = where[i];

	if (f != NONE) {
		rom.returned++;
		put_page(i, frame(f));
		return frame(f);
	}
	f = free_frame();
	rom_read_page(i, frame(f));
	rom.loaded++;
	if (same(frame(f), ROM_PAGE)) {
		spare[nspare++] = f;
		put_page(i, blank);
		return blank;
	}
	give(i, f);
	return frame(f);
}

/* Whole megabytes in a row while there is room: the recompiler reads those with one look-up.
 * Blank ones take none. */
u32 rom_open(u32 size, u8 *memory, u32 frames)
{
	u32 used = 0, i = 0;

	memset(&rom, 0, sizeof(rom));
	memset(g.save, 0xff, sizeof(g.save));
	memset(blank, 0xff, sizeof(blank));
	memset(where, 0xff, sizeof(where));
	memset(owner, 0xff, sizeof(owner));
	rom.size = size;
	rom.pages = (size + ROM_PAGE - 1) / ROM_PAGE;
	rom.frames = frames;
	mem = memory;
	nspare = hand = 0;
	while (i < rom.pages) {
		u32 n = rom.pages - i < MB_PAGES ? rom.pages - i : MB_PAGES;
		bool empty = true;

		if (used + n > frames) {	/* no room, but a blank one needs none */
			if (used == frames)
				break;
			for (u32 k = 0; k < n && empty; k++) {
				rom_read_page(i + k, frame(used));
				look_for_save(frame(used));
				empty = same(frame(used), ROM_PAGE);
			}
			if (!empty)
				break;
			for (u32 k = 0; k < n; k++)
				put_page(i + k, blank);
			i += n;
			continue;
		}
		for (u32 k = 0; k < n; k++) {
			rom_read_page(i + k, frame(used + k));
			look_for_save(frame(used + k));
			empty = empty && same(frame(used + k), ROM_PAGE);
		}
		for (u32 k = 0; k < n; k++)
			if (empty)
				put_page(i + k, blank);
			else
				give(i + k, used + k);
		i += n;
		used += empty ? 0 : n;
	}
	if (i == rom.pages)
		return used;

	rom.paged = true;
	for (u32 f = frames; f-- > used; )
		spare[nspare++] = f;
	for (u32 k = 0; k < i; k++)
		if (where[k] != NONE && same(frame(where[k]), ROM_PAGE)) {
			owner[where[k]] = NONE;
			spare[nspare++] = where[k];
			where[k] = NONE;
			put_page(k, blank);
		}
	/* Fill up; the last frame serves to look through the rest for the kind of save chip */
	for (; i < rom.pages && (nspare > 1 || rom.save_type == SAVE_NONE); i++) {
		u32 f = spare[nspare - 1];

		rom_read_page(i, frame(f));
		look_for_save(frame(f));
		if (same(frame(f), ROM_PAGE)) {
			put_page(i, blank);
		} else if (nspare > 1) {
			nspare--;
			give(i, f);
		}
	}
	return frames;
}
