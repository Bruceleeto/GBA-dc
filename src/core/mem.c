/* The memory map, and the save chip. */
#include <string.h>
#include "gba.h"

#define LD16(p) (*(const u16 *)(p))
#define LD32(p) (*(const u32 *)(p))
#define ST16(p, v) (*(u16 *)(p) = (v))
#define ST32(p, v) (*(u32 *)(p) = (v))

static inline u32 vram_off(u32 a)
{
	a &= 0x1ffff;
	return a >= 0x18000 ? a - 0x8000 : a;
}

/* EEPROM sits at the end of the cartridge, all of the last 16 MB unless the ROM needs them */
static inline bool is_eeprom(u32 a)
{
	return a >> 24 == 13 && g.save_type == SAVE_EEPROM && (rom.size <= 0x1000000 || (a & 0xffffff) >= 0xffff00);
}
static u32 eeprom_read(void);

static inline u32 rom_read(u32 a, unsigned size)
{
	u32 off = a & 0x1ffffff;
	const u8 *p;

	if (is_eeprom(a))
		return eeprom_read();
	if (off >= rom.size) {	/* nobody drives the bus: the address stays on it */
		u32 lo = (off >> 1) & 0xffff, w = lo | ((lo & ~1u) + 1) << 16;

		if (size == 4)
			return (lo & ~1u) | (w & 0xffff0000);
		return size == 2 ? lo : (lo >> 8 * (off & 1)) & 0xff;
	}
	p = rom_page(off / ROM_PAGE) + off % ROM_PAGE;
	return size == 4 ? LD32(p) : size == 2 ? LD16(p) : *p;
}

/* What an address with nothing behind it reads: the last thing fetched */
static void know_pc(void) {}
void (*find_pc)(void) = know_pc;

static u32 open_bus(void)
{
	if (g.in_dma)
		return g.dma_bus;
	find_pc();
	if (!g.thumb)
		return fetch32(g.r[15]);
	return fetch16(g.r[15]) * 0x10001u;
}

/* ---- save chip ---- */

static u32 save_read(u32 a)
{
	a &= 0xffff;
	switch (g.save_type) {
	case SAVE_SRAM:
		return g.save[a & 0x7fff];
	case SAVE_FLASH64:
	case SAVE_FLASH128:
		if (g.flash_id && a < 2)
			return g.save_type == SAVE_FLASH64 ? (a ? 0x1b : 0x32) : (a ? 0x13 : 0x62);
		return g.save[g.flash_bank << 16 | a];
	}
	return 0xff;
}

static void save_write(u32 a, u8 v)
{
	enum { IDLE, GOT_AA, GOT_55, PROGRAM, BANK };
	u8 *p;

	a &= 0xffff;
	if (g.save_type == SAVE_SRAM) {
		g.save[a & 0x7fff] = v;
		g.save_dirty = 1;
		return;
	}
	if (g.save_type != SAVE_FLASH64 && g.save_type != SAVE_FLASH128)
		return;

	p = g.save + (g.flash_bank << 16);
	switch (g.flash_state) {
	case IDLE:
		if (a == 0x5555 && v == 0xaa)
			g.flash_state = GOT_AA;
		else if (v == 0xf0)
			g.flash_id = 0;
		break;
	case GOT_AA:
		g.flash_state = a == 0x2aaa && v == 0x55 ? GOT_55 : IDLE;
		break;
	case GOT_55:
		g.flash_state = IDLE;
		if (g.flash_erase && v == 0x30) {
			memset(p + (a & 0xf000), 0xff, 0x1000);
			g.save_dirty = 1;
		} else if (a == 0x5555) {
			if (g.flash_erase && v == 0x10) {
				memset(g.save, 0xff, sizeof(g.save));
				g.save_dirty = 1;
			} else if (v == 0x90) {
				g.flash_id = 1;
			} else if (v == 0xf0) {
				g.flash_id = 0;
			} else if (v == 0xa0) {
				g.flash_state = PROGRAM;
			} else if (v == 0xb0 && g.save_type == SAVE_FLASH128) {
				g.flash_state = BANK;
			}
		}
		g.flash_erase = a == 0x5555 && v == 0x80;
		break;
	case PROGRAM:
		p[a] &= v;	/* flash only clears bits */
		g.save_dirty = 1;
		g.flash_state = IDLE;
		break;
	case BANK:
		if (!a)
			g.flash_bank = v & 1;
		g.flash_state = IDLE;
		break;
	}
}

/* One bit at a time. In: 1, 1 to read or 0 to write, the address, 64 bits if writing, 0.
 * Out: four bits of nothing, then 64; or 1 for ready, which here it always is */
static void eeprom_write(u32 bit)
{
	unsigned address = g.ee_address ? g.ee_address : 14, n;

	bit &= 1;
	if (!g.ee_got) {
		if (!bit)
			return;
		g.ee_left = 0;
		g.ee_block = 0;
	}
	n = ++g.ee_got;
	if (n == 1)
		return;
	if (n == 2) {
		g.ee_reads = bit;
	} else if (n <= 2 + address) {
		g.ee_block = g.ee_block << 1 | bit;
	} else if (!g.ee_reads && n <= 2 + address + 64) {
		g.ee_data = g.ee_data << 1 | bit;
	} else {
		u8 *p = g.save + (g.ee_block & (address == 6 ? 0x3f : 0x3ff)) * 8;

		g.ee_got = 0;
		if (g.ee_reads) {
			for (int i = 0; i < 8; i++)
				g.ee_data = g.ee_data << 8 | p[i];
			g.ee_left = 68;
			return;
		}
		for (int i = 0; i < 8; i++)
			p[i] = g.ee_data >> (56 - 8 * i);
		g.save_dirty = 1;
	}
}

static u32 eeprom_read(void)
{
	if (!g.ee_left)
		return 1;
	return --g.ee_left < 64 ? g.ee_data >> g.ee_left & 1 : 0;
}

void eeprom_dma(u32 dst, u32 n)
{
	if (!is_eeprom(dst) || g.ee_address)
		return;
	if (n == 9 || n == 73)
		g.ee_address = 6;
	else if (n == 17 || n == 81)
		g.ee_address = 14;
}

u32 save_size(void)
{
	static const u32 sizes[] = { 0, 0x8000, 0x10000, 0x20000, 0x2000 };

	return g.save_type == SAVE_EEPROM && g.ee_address == 6 ? 0x200 : sizes[g.save_type];
}

/* ---- mGBA's debug console, for the test suite ---- */

static u32 debug_read(u32 a)
{
	return (a & 0xffffff) == 0xfff780 && g.debug_on ? 0x1dea : 0;
}

static bool debug_write(u32 a, u32 v, unsigned size)
{
	a &= 0xffffff;
	if (a >= 0xfff600 && a < 0xfff700) {
		memcpy(g.debug + (a - 0xfff600), &v, size);
	} else if (a == 0xfff700) {
		if (v & 0x100)
			gba_log(g.debug);
		memset(g.debug, 0, sizeof(g.debug));
	} else if (a == 0xfff780) {
		g.debug_on = v == 0xc0de;
	} else {
		return false;
	}
	return true;
}

/* ---- reads ---- */

static bool io_mapped(u32 a) { return (a & 0xffffff) < 0x400; }

static u32 other_read(u32 a, unsigned size)
{
	u32 v;

	switch (a >> 24) {
	case 0:
		if (a < 0x4000 && g.booting) {
			v = LD32(bios_rom + (a & ~3u));
			break;
		}
		if (a < 0x4000) {
			v = g.r[15] < 0x4000 && a < sizeof(g.bios) ? g.bios[a / 4] : g.bios_bus;
			break;
		}
		v = open_bus();
		break;
	case 4:
		if (io_mapped(a)) {
			if (size == 4)
				return io_read(a & 0x3fc) | io_read((a & 0x3fc) + 2) << 16;
			v = io_read(a & 0x3fe);
			return size == 2 ? v : (v >> 8 * (a & 1)) & 0xff;
		}
		if ((a & 0xfff000) == 0xfff000 && (v = debug_read(a)))
			return v;
		v = open_bus();
		break;
	default:
		v = open_bus();
	}
	v >>= 8 * (a & 3);
	return size == 4 ? v : size == 2 ? v & 0xffff : v & 0xff;
}

#define READ(name, size, LD)							\
u32 name(u32 a)									\
{										\
	if (a >> 25 == 7)	/* an 8-bit bus, so the exact address counts */	\
		return save_read(a) * (size == 4 ? 0x01010101u : size == 2 ? 0x101u : 1u); \
	a &= ~(size - 1u);							\
	switch (a >> 24) {							\
	case 2: return LD(g.ewram + (a & 0x3ffff));				\
	case 3: return LD(g.iwram + (a & 0x7fff));				\
	case 5: video_sync(); return LD((u8 *)g.pal + (a & 0x3ff));		\
	case 6: return LD(g.vram + vram_off(a));				\
	case 7: return LD((u8 *)g.oam + (a & 0x3ff));				\
	case 8: case 9: case 10: case 11: case 12: case 13:			\
		return rom_read(a, size);					\
	}									\
	return other_read(a, size);						\
}
#define LD8(p) (*(const u8 *)(p))
READ(rd8, 1, LD8)
READ(rd16, 2, LD16)
READ(rd32, 4, LD32)

u32 fetch16(u32 a)
{
	switch (a >> 24) {
	case 0:
		if (g.booting)
			return a < 0x4000 ? LD16(bios_rom + a) : 0;
		return a < sizeof(g.bios) ? LD16((u8 *)g.bios + a) : 0;
	case 2: return LD16(g.ewram + (a & 0x3fffe));
	case 3: return LD16(g.iwram + (a & 0x7ffe));
	case 5: return LD16((u8 *)g.pal + (a & 0x3fe));
	case 6: return LD16(g.vram + vram_off(a & ~1u));
	case 7: return LD16((u8 *)g.oam + (a & 0x3fe));
	case 8: case 9: case 10: case 11: case 12: case 13: return rom_read(a & ~1u, 2);
	}
	return 0;
}

u32 fetch32(u32 a) { return fetch16(a & ~3u) | fetch16((a & ~3u) + 2) << 16; }

/* ---- writes ---- */

static void no_code(u32 off) { (void)off; }
void (*code_written)(u32 off) = no_code;
static inline void ram_wrote(u32 off)
{
	if (g.code_map[off >> 7])
		code_written(off);
}

/* Games send the same tiles again and again; only a change is worth a redraw */
static void vram_write(u32 off, u32 v)
{
	if (LD16(g.vram + off) == v)
		return;
	ST16(g.vram + off, v);
	if (off >= 0x10000)
		ST16(g.vram + 0x8000 + off, v);
	vram_touch(off);
}

/* The same for a run of words, which must not go round the end */
void vram_words(u32 off, const u32 *s, unsigned n)
{
	for (; n; n--, s++, off += 4) {
		u32 v = *s;

		if (LD32(g.vram + off) == v)
			continue;
		ST32(g.vram + off, v);
		if (off >= 0x10000)
			ST32(g.vram + 0x8000 + off, v);
		vram_touch(off);
	}
}

static bool vram_copy(u32 dst, const u8 *s, u32 bytes)
{
	u32 off = vram_off(dst);

	if (off + bytes > 0x18000)
		return false;
	if ((off | (uintptr_t)s) & 2)
		for (u32 i = 0; i < bytes; i += 2)
			vram_write(off + i, LD16(s + i));
	else {
		vram_words(off, (const u32 *)s, bytes / 4);
		if (bytes & 2)
			vram_write(off + bytes - 2, LD16(s + bytes - 2));
	}
	return true;
}

static void pal_write(u32 a, u16 v)
{
	u32 i = (a & 0x3ff) >> 1;

	if (!i)			/* the backdrop: many a line */
		video_sync();
	g.pal[i] = v;
	g.pal_stamp = video_time;
}

void wr8(u32 a, u32 v)
{
	v &= 0xff;
	switch (a >> 24) {
	case 2: a &= 0x3ffff; g.ewram[a] = v; ram_wrote(0x8000 + a); break;
	case 3: a &= 0x7fff; g.iwram[a] = v; ram_wrote(a); break;
	case 4:
		if (io_mapped(a))
			io_write(a & 0x3fe, v * 0x101, a & 1 ? 0xff00 : 0xff);
		else
			debug_write(a, v, 1);
		break;
	/* No byte writes in video memory: the halfword gets it twice, sprites ignore it */
	case 5: pal_write(a, v * 0x101); break;
	case 6:
		a = vram_off(a & ~1u);
		if (a < ((IO(DISPCNT) & 7) >= 3 ? 0x14000 : 0x10000)) {
			vram_write(a, v * 0x101);
		}
		break;
	case 0xe: case 0xf: save_write(a, v); break;
	}
}

void wr16(u32 a, u32 v)
{
	if (a >> 25 == 7) {
		save_write(a, v >> 8 * (a & 1));
		return;
	}
	a &= ~1u;
	v &= 0xffff;
	switch (a >> 24) {
	case 2: a &= 0x3ffff; ST16(g.ewram + a, v); ram_wrote(0x8000 + a); break;
	case 3: a &= 0x7fff; ST16(g.iwram + a, v); ram_wrote(a); break;
	case 4:
		if (io_mapped(a))
			io_write(a & 0x3fe, v, 0xffff);
		else
			debug_write(a, v, 2);
		break;
	case 5: pal_write(a, v); break;
	case 6:
		vram_write(vram_off(a), v);
		break;
	case 7: g.oam[(a & 0x3ff) >> 1] = v; break;
	case 13:
		if (is_eeprom(a))
			eeprom_write(v);
		break;
	}
}

void wr32(u32 a, u32 v)
{
	if (a >> 25 == 7) {
		save_write(a, v >> 8 * (a & 3));
		return;
	}
	a &= ~3u;
	switch (a >> 24) {
	case 2: a &= 0x3ffff; ST32(g.ewram + a, v); ram_wrote(0x8000 + a); break;
	case 3: a &= 0x7fff; ST32(g.iwram + a, v); ram_wrote(a); break;
	case 4:
		if (io_mapped(a)) {
			io_write(a & 0x3fc, v, 0xffff);
			io_write((a & 0x3fc) + 2, v >> 16, 0xffff);
		} else {
			debug_write(a, v, 4);
		}
		break;
	case 6: vram_words(vram_off(a), &v, 1); break;
	case 5: case 7:
		wr16(a, v);
		wr16(a + 2, v >> 16);
		break;
	}
}

/* ---- DMA between plain memories ---- */

static u8 *plain(u32 a, u32 bytes, bool write)
{
	u32 off;

	switch (a >> 24) {
	case 2: off = a & 0x3ffff; return off + bytes <= sizeof(g.ewram) ? g.ewram + off : NULL;
	case 3: off = a & 0x7fff; return off + bytes <= sizeof(g.iwram) ? g.iwram + off : NULL;
	case 7: off = a & 0x3ff; return off + bytes <= sizeof(g.oam) ? (u8 *)g.oam + off : NULL;
	case 8: case 9: case 10: case 11: case 12: case 13:
		off = a & 0x1ffffff;
		if (write || is_eeprom(a) || off + bytes > rom.size)
			return NULL;
		else {
			u32 i = off / ROM_PAGE, n = (off + bytes - 1) / ROM_PAGE - i;
			const u8 *p = rom_page(i);

			if (n && (rom.paged || rom.page[i + n] != p + n * ROM_PAGE))
				return NULL;
			return (u8 *)p + off % ROM_PAGE;
		}
	}
	return NULL;
}

bool mem_copy(u32 dst, u32 src, u32 bytes, unsigned unit)
{
	const u8 *s = plain(src, bytes, false);
	u8 *d;

	if (s && dst >> 24 == 6)
		return vram_copy(dst, s, bytes);
	d = plain(dst, bytes, true);
	if (!s || !d)
		return false;
	if (dst >> 24 < 4) {
		u32 off = d - g.iwram;	/* EWRAM follows it */

		for (u32 k = off >> 7; k <= (off + bytes - 1) >> 7; k++)
			if (g.code_map[k])
				return false;
	}
	/* in the GBA's order: they may overlap */
	if (unit == 4)
		for (u32 i = 0; i < bytes; i += 4)
			ST32(d + i, LD32(s + i));
	else
		for (u32 i = 0; i < bytes; i += 2)
			ST16(d + i, LD16(s + i));
	return true;
}
