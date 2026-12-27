#include <dc/maple.h>
#include <dc/maple/vmu.h>
#include <dc/vmufs.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "files.h"
#include "pad.h"
#include "save.h"

struct ui_files files;
static u16 first[UI_FILES];	/* where each one's title is; 0: read, or it has none */

static maple_device_t *vmu(int n) { return maple_enum_type(n, MAPLE_FUNC_MEMCARD); }

static void look(int which)
{
	maple_device_t *dev;
	vmu_dir_t *d;
	int n = 0, sel = files.sel;

	files.count = 0;
	files.ask = false;
	for (files.vmus = 0; vmu(files.vmus); files.vmus++)
		;
	files.which = which = which < files.vmus ? which : 0;
	dev = vmu(which);
	if (!dev)
		return;
	snprintf(files.vmu, sizeof(files.vmu), "%c%d", 'A' + dev->port, dev->unit);
	files.room = vmufs_free_blocks(dev);
	if (files.room < 0 || vmufs_readdir(dev, &d, &n) < 0) {
		files.room = -1;
		return;
	}
	for (int i = 0; i < n && files.count < UI_FILES; i++) {
		struct ui_file *f = &files.file[files.count];

		if (d[i].filetype == VMU_FILE_NONE)
			continue;
		memcpy(f->name, d[i].filename, VMU_FILENAME_SIZE);
		f->name[VMU_FILENAME_SIZE] = 0;
		*f->title = 0;
		f->blocks = d[i].filesize;
		f->ours = false;
		first[files.count++] = d[i].filetype == VMU_FILE_DATA && !d[i].hdroff ? d[i].firstblk : 0;
	}
	free(d);
	files.sel = sel < files.count ? sel : files.count ? files.count - 1 : 0;
}

void files_open(void)
{
	files.sel = files.top = 0;
	files.said = NULL;
	look(files.which);
}

/* One title a frame, those on screen first: each takes the VMU a moment */
static void read_title(void)
{
	static u8 block[VMU_BLOCK_SIZE];
	maple_device_t *dev = vmu(files.which);
	int i = files.top, n;
	char *t;

	while (i < files.count && !first[i])
		i++;
	for (n = 0; i == files.count && n < files.count; n++)
		if (first[n])
			i = n;
	if (!dev || i >= files.count)
		return;
	if (vmu_block_read(dev, first[i], block) == 0) {
		t = files.file[i].title;
		memcpy(t, block + 16, 32);
		for (n = 0; n < 32 && t[n]; n++)
			if (t[n] < 32 || t[n] > 126) {	/* Japanese */
				n = 0;
				break;
			}
		while (n && t[n - 1] == ' ')
			n--;
		t[n] = 0;
		files.file[i].ours = !memcmp(block + 48, "GBA-DC", 7);
	}
	first[i] = 0;
}

static void delete(void)
{
	maple_device_t *dev = vmu(files.which);
	const struct ui_file *f = &files.file[files.sel];
	char on[4];
	vmu_dir_t *d;
	int n;
	bool there = false;

	if (dev)
		snprintf(on, sizeof(on), "%c%d", 'A' + dev->port, dev->unit);
	/* It may be another VMU by now */
	if (dev && !strcmp(on, files.vmu) && vmufs_readdir(dev, &d, &n) >= 0) {
		for (int i = 0; i < n; i++)
			there |= !strncmp(d[i].filename, f->name, VMU_FILENAME_SIZE) && d[i].filesize == f->blocks;
		free(d);
	}
	if (!there) {
		files.said = "That's not the same VMU any more";
	} else if (vmufs_delete(dev, f->name)) {
		files.said = "The VMU wouldn't delete it";
	} else {
		printf("files: %s deleted from %s\n", f->name, on);
		files.said = "Deleted";
		save_deleted(f->name);
	}
	look(files.which);
}

bool files_keys(u32 keys)
{
	if (files.ask) {
		if (keys & K_A)
			delete();
		else if (keys)
			files.ask = false;
	} else {
		if (keys)
			files.said = NULL;
		if (keys & (K_B | K_Y))
			return false;
		if (keys & (K_LEFT | K_RIGHT) && files.vmus > 1) {
			files.sel = files.top = 0;
			look((files.which + (keys & K_LEFT ? files.vmus - 1 : 1)) % files.vmus);
		} else if (keys & K_START) {
			look(files.which);
		} else if (keys & K_UP && files.sel) {
			files.sel--;
		} else if (keys & K_DOWN && files.sel + 1 < files.count) {
			files.sel++;
		} else if (keys & K_A && files.count) {
			files.ask = true;
		}
	}
	if (files.top > files.sel)
		files.top = files.sel;
	if (files.top < files.sel - UI_FILE_ROWS + 1)
		files.top = files.sel - UI_FILE_ROWS + 1;
	read_title();
	return true;
}
