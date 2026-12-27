#include <arch/timer.h>
#include <ctype.h>
#include <dc/maple.h>
#include <dc/vmu_pkg.h>
#include <dc/vmufs.h>
#include <kos/net.h>
#include <kos/sem.h>
#include <kos/thread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <zlib.h>
#include "save.h"

enum { MOST = 240 * VMU_BLOCK_SIZE, QUIET = 60, PATIENCE = 1200 };	/* bytes; frames; frames */

/* In the VMU's file after KOS's header and the icon. The packed save follows */
struct head {
	char magic[4];
	u32 size, packed, crc;	/* of the save, unpacked but for packed */
	u32 count;		/* goes up with each write: of two VMUs, the later one counts */
};
#define FRONT (sizeof(vmu_hdr_t) + 512 + sizeof(struct head))

static char name[VMU_FILENAME_SIZE + 1], title[33];
static bool active;		/* the game has a save chip, and we may write */
static int port = -1, unit;	/* the VMU with this game's file */
static u32 count, last_crc;	/* of what is on it */

/* The game's side */
static bool pending;		/* there is something to write */
static bool writing;		/* the thread was given work, and we haven't looked at what came of it */
static bool failed;		/* it couldn't: not again until something changes, or someone asks */
static u32 quiet, waited;	/* frames since the last change, and since the first */
static volatile u32 changes;

/* Between the two */
static semaphore_t work = SEM_INITIALIZER(0);
static volatile bool busy;
static enum { DONE, CHANGED, FAILED } result;	/* the thread's, to read when not busy */
static char note[48];
static volatile u64 note_ends;	/* in ms; 0: nothing to say */

static void say(u32 ms, const char *what)
{
	note_ends = 0;
	snprintf(note, sizeof(note), "%s", what);
	printf("save: %s\n", note);
	note_ends = timer_ms_gettime64() + ms;
}

const char *save_note(void)
{
	return timer_ms_gettime64() < note_ends ? note : NULL;
}

static maple_device_t *vmu(int n) { return maple_enum_type(n, MAPLE_FUNC_MEMCARD); }

static bool has_file(maple_device_t *dev)
{
	vmu_dir_t *d;
	int n;
	bool found = false;

	if (vmufs_readdir(dev, &d, &n) < 0)
		return false;
	for (int i = 0; i < n; i++)
		found |= !strncmp(d[i].filename, name, VMU_FILENAME_SIZE);
	free(d);
	return found;
}

/* Where to write: where it was, or else a VMU that has the file, or else one with room */
static maple_device_t *find_place(int blocks)
{
	maple_device_t *dev = port < 0 ? NULL : maple_enum_dev(port, unit);

	if (dev && dev->info.functions & MAPLE_FUNC_MEMCARD)
		return dev;
	for (int i = 0; (dev = vmu(i)); i++)
		if (has_file(dev))
			return dev;
	for (int i = 0; (dev = vmu(i)); i++)
		if (vmufs_free_blocks(dev) >= blocks)
			return dev;
	return vmu(0);
}

static void icon(vmu_hdr_t *h, u8 *to)
{
	static const u16 colours[4] = { 0, 0xf43a, 0xfcdf, 0xff82 };	/* none, indigo, screen, orange */
	static const char *const rows[16] = {
		"                ", "                ", "  ############  ", " ############## ", "################", "###oooooooooo###",
		"# #oooooooooo#*#", "#  oooooooooo###", "# #oooooooooo*##", "###oooooooooo###", "###oooooooooo###",
		"################", " ############## ", "  ############  ", "                ", "                ",
	};

	memcpy(h->icon_pal, colours, sizeof(colours));
	for (int y = 0; y < 32; y++)
		for (int x = 0; x < 16; x++) {
			char c = rows[y / 2][x];

			to[y * 16 + x] = (c == '#' ? 1 : c == 'o' ? 2 : c == '*' ? 3 : 0) * 0x11;
		}
}

/* Returns the packed size, 0 if it doesn't fit */
static u32 pack(u8 *to, u32 room, u32 size)
{
	z_stream s = { .next_in = g.save, .avail_in = size, .next_out = to, .avail_out = room };
	bool ok;

	if (deflateInit(&s, 6) != Z_OK)
		return 0;
	ok = deflate(&s, Z_FINISH) == Z_STREAM_END;
	deflateEnd(&s);
	return ok ? s.total_out : 0;
}

static int write_file(u8 *file)
{
	u32 was = changes, size = save_size(), crc = crc32(0, g.save, size), all, blocks;
	vmu_hdr_t *h = (vmu_hdr_t *)file;
	struct head *mine = (struct head *)(file + sizeof(*h) + 512);
	maple_device_t *dev;
	char s[48];
	int r;

	if (crc == last_crc)
		return DONE;
	memset(file, 0, MOST);
	mine->packed = pack(file + FRONT, MOST - FRONT, size);
	/* The game went on meanwhile. If it wrote, we may have half of that */
	if (was != changes || *(volatile u8 *)&g.save_dirty)
		return CHANGED;
	if (!mine->packed) {
		say(6000, "Not saved: too big for a VMU");
		return FAILED;
	}
	memcpy(mine->magic, "GSV1", 4);
	mine->size = size;
	mine->crc = crc;
	mine->count = count + 1;
	memset(h->desc_short, ' ', sizeof(h->desc_short) + sizeof(h->desc_long));
	memcpy(h->desc_short, "GBA save", 8);
	memcpy(h->desc_long, title, strlen(title));
	strcpy(h->app_id, "GBA-DC");
	h->icon_cnt = 1;
	h->data_len = sizeof(*mine) + mine->packed;
	icon(h, file + sizeof(*h));
	all = FRONT + mine->packed;
	h->crc = net_crc16ccitt(file, all, 0);
	blocks = (all + VMU_BLOCK_SIZE - 1) / VMU_BLOCK_SIZE;

	dev = find_place(blocks);
	if (!dev) {
		say(6000, "Not saved: no VMU");
		return FAILED;
	}
	say(60000, "Saving: don't switch off");
	r = vmufs_write(dev, name, file, blocks * VMU_BLOCK_SIZE, VMUFS_OVERWRITE);
	if (r) {
		printf("save: vmufs_write says %d\n", r);
		snprintf(s, sizeof(s), r == -7 ? "Not saved: it needs %lu blocks" : "Not saved: the VMU failed", (unsigned long)blocks);
		say(6000, s);
		return FAILED;
	}
	port = dev->port;
	unit = dev->unit;
	count++;
	last_crc = crc;
	snprintf(s, sizeof(s), "Saved: VMU %c%d, %lu blocks", 'A' + port, unit, (unsigned long)blocks);
	say(2000, s);
	return DONE;
}

static void *writer(void *arg)
{
	for (;;) {
		u8 *file;

		sem_wait(&work);
		file = malloc(MOST);
		if (file) {
			result = write_file(file);
		} else {
			say(6000, "Not saved: no memory");
			result = FAILED;
		}
		free(file);
		busy = false;
	}
	return arg;
}

int save_start(void)
{
	return thd_create(true, writer, NULL) ? 0 : -1;
}

/* What the writer has done, and what the game has */
static void look(void)
{
	if (writing && !busy) {
		writing = false;
		if (result != DONE)
			pending = true;
		failed = result == FAILED;
	}
	if (g.save_dirty) {
		changes++;
		g.save_dirty = 0;
		if (!pending)
			waited = 0;
		pending = true;
		failed = false;
		quiet = 0;
	}
}

static void begin(void)
{
	if (!active || !pending || writing)
		return;
	pending = failed = false;
	writing = busy = true;
	sem_signal(&work);
}

void save_frame(void)
{
	look();
	if (!pending || writing || failed)
		return;
	quiet++;
	waited++;
	if (quiet > QUIET || waited > PATIENCE) {
		waited = 0;
		begin();
	}
}

void save_now(void)
{
	look();
	begin();
}

bool save_finish(void (*meanwhile)(void))
{
	for (bool tried = false;; tried = true) {
		while (busy)
			if (meanwhile)
				meanwhile();
			else
				thd_sleep(10);
		look();
		if (!active || !pending)
			return true;
		if (tried && failed)
			return false;
		begin();
	}
}

void save_deleted(const char *vmu_file)
{
	if (active && !strcmp(vmu_file, name)) {
		last_crc = ~last_crc;
		port = -1;
	}
}

/* The save in this file, if it is whole */
static const struct head *check(u8 *file, int len)
{
	const struct head *h;
	vmu_pkg_t p;

	if (vmu_pkg_parse(file, len, &p) || p.data_len < (int)sizeof(*h))
		return NULL;
	h = (const struct head *)p.data;
	if (memcmp(h->magic, "GSV1", 4) || h->size > sizeof(g.save) || h->packed > p.data_len - sizeof(*h))
		return NULL;
	return h;
}

static void name_it(const char *file_name)
{
	const u8 *rom_head = rom_page(0);
	const char *base = strrchr(file_name, '/'), *end;
	char code[5] = "";
	bool ok = true;

	base = base ? base + 1 : file_name;
	end = strrchr(base, '.');
	snprintf(title, sizeof(title), "%.*s", end ? (int)(end - base) : 32, base);
	for (int i = 0; i < 4; i++)
		ok &= isalnum(rom_head[0xac + i]) != 0;
	if (ok)
		memcpy(code, rom_head + 0xac, 4);
	else	/* homebrew */
		snprintf(code, sizeof(code), "%04lX", (unsigned long)crc32(0, (const u8 *)base, strlen(base)) & 0xffff);
	snprintf(name, sizeof(name), "GBA%s%02X", code, rom_head[0xbc]);
}

void save_load(const char *file_name)
{
	void *best = NULL;
	const struct head *h = NULL;
	bool damaged = false, unread = false;
	int i;

	pending = failed = false;
	quiet = waited = 0;
	port = -1;
	count = 0;
	note_ends = 0;
	active = g.save_type != SAVE_NONE;
	if (!active)
		return;
	name_it(file_name);
	last_crc = crc32(0, g.save, save_size());	/* a blank chip isn't worth a file */
	for (i = 0; vmu(i); i++) {
		maple_device_t *dev = vmu(i);
		const struct head *it;
		void *file = NULL;
		int len, r;

		for (int tries = 0; tries < 3; tries++)
			if ((r = vmufs_read(dev, name, &file, &len)) == 0 || r == -2)
				break;
		unread |= r == -3;
		if (r)
			continue;
		if (!(it = check(file, len))) {
			damaged = true;
			free(file);
		} else if (h && h->count >= it->count) {
			free(file);
		} else {
			free(best);
			best = file;
			h = it;
			port = dev->port;
			unit = dev->unit;
		}
	}
	if (h) {
		uLongf n = h->size;

		if (uncompress(g.save, &n, (const u8 *)(h + 1), h->packed) == Z_OK && n == h->size && crc32(0, g.save, n) == h->crc) {
			count = h->count;
			last_crc = h->crc;
			printf("save: %s from VMU %c%d, %lu bytes, number %lu\n", name, 'A' + port, unit,
			       (unsigned long)n, (unsigned long)count);
		} else {
			memset(g.save, 0xff, sizeof(g.save));
			port = -1;
			damaged = true;
			h = NULL;
		}
	}
	free(best);
	if (h)
		return;
	if (unread) {	/* it may be fine: don't write over it */
		active = false;
		say(8000, "Can't read the save. It won't be changed");
	} else if (damaged) {
		say(8000, "The save on the VMU is damaged");
	} else if (!i) {
		say(5000, "No VMU: progress won't be kept");
	} else {
		printf("save: no %s yet\n", name);
	}
}
