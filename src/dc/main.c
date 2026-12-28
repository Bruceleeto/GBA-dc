#include <kos.h>
#include "core/gba.h"
#include "rom.h"
#include "ppu.h"
#include "prof.h"
#include "sound.h"
#include "save.h"
#include "menu.h"
#include "pad.h"
#include "ui.h"
#include "jit/jit.h"

KOS_INIT_FLAGS(INIT_DEFAULT);

/* To test paging with a small game: make ROM_FRAMES=n, in pages of 32 KB. 0: all the RAM there is */
#ifndef ROM_FRAMES
#define ROM_FRAMES 0
#endif

/* make ROM=Quake: straight into the first game with that in its name. Otherwise the menu */
#ifndef ROM_NAME
#define ROM_NAME ""
#endif

void gba_log(const char *text)
{
	printf("%s\n", text);
}

/* The TV's picture, and what it should have been drawn from: tools/shot.py compares them */
void take_shot(void)
{
	char pic[32], state[32];

	for (int n = 1; n < 100; n++) {
		file_t f;

		snprintf(pic, sizeof(pic), "/pc/shot%02d.ppm", n);
		snprintf(state, sizeof(state), "/pc/shot%02d.gfx", n);
		if ((f = fs_open(pic, O_RDONLY)) == FILEHND_INVALID)
			break;
		fs_close(f);
	}
	sound_pause();
	/* wait until the frame just sent is the one on screen */
	pvr_wait_ready();
	pvr_wait_render_done();
	vid_waitvbl();
	vid_waitvbl();
	if (vid_screen_shot(pic) || pvr_save(state))
		printf("shot: failed\n");
	else
		printf("shot: %s and %s, frame %lu\n", pic, state, (unsigned long)g.frames);
}

u32 pad_read(void)
{
	static const struct { u32 dc; u16 gba; } map[] = {
		{ CONT_A, K_A }, { CONT_B, K_B }, { CONT_Y, K_Y }, { CONT_START, K_START }, { CONT_X, K_X },
		{ CONT_DPAD_RIGHT, K_RIGHT }, { CONT_DPAD_LEFT, K_LEFT }, { CONT_DPAD_UP, K_UP }, { CONT_DPAD_DOWN, K_DOWN },
	};
	maple_device_t *dev = maple_enum_type(0, MAPLE_FUNC_CONTROLLER);
	cont_state_t *st = dev ? maple_dev_status(dev) : NULL;
	u32 keys = 0;

	if (!st)
		return 0;
	for (unsigned i = 0; i < sizeof(map) / sizeof(*map); i++)
		if (st->buttons & map[i].dc)
			keys |= map[i].gba;
	keys |= st->joyx > 64 ? K_RIGHT : st->joyx < -64 ? K_LEFT : 0;
	keys |= st->joyy > 64 ? K_DOWN : st->joyy < -64 ? K_UP : 0;
	keys |= (st->rtrig > 64 ? K_R : 0) | (st->ltrig > 64 ? K_L : 0);
	return keys;
}

/* Time spent drawing, to tell it from the rest */
static u64 draw_us;

static void draw_line(unsigned y)
{
	u64 t;

	if (y < 159) {
		pvr_line(y);
		return;
	}
	t = timer_us_gettime64();
	pvr_line(y);
	draw_us += timer_us_gettime64() - t;
}

static u64 since;	/* the last report */

static u32 since_frame, skipped;

static void clear_report(void)
{
	sound_times = (struct sound_times){ 0 };
	rom.returned = 0;
	rom_times = (struct rom_times){ 0 };
	pvr_times = (struct pvr_times){ 0 };
	jit_counts.stepped = 0;
	pvr_missing = 0;
	skipped = 0;
	draw_us = 0;
	pvr_waited = 0;
	since = timer_us_gettime64();
	since_frame = g.frames;
}

/* Since the last one: 60 frames, fewer after the menu or a screenshot */
static void report(void)
{
	u64 n = timer_us_gettime64();
	u32 frames = g.frames - since_frame, all, draw, wait;

	if (!frames)
		return;
	sound_settle();
	all = (n - since) / frames;
	draw = draw_us / frames;
	wait = pvr_waited / frames;

	printf("frame %lu: %.1f fps, %lu us a frame: video %lu, waiting for the PVR %lu, the rest %lu%s\n",
	       (unsigned long)g.frames, (double)(1e6f / all), (unsigned long)all,
	       (unsigned long)(draw - wait), (unsigned long)wait, (unsigned long)(all - draw), pvr_missing ? " *" : "");
	if (skipped)
		printf("    %lu of %lu frames not drawn\n", (unsigned long)skipped, (unsigned long)frames);
	printf("    %lu interpreted a frame; %lu blocks, %lu KB made, %lu resets, %lu purges\n",
	       (unsigned long)jit_counts.stepped / frames, (unsigned long)jit_counts.blocks,
	       (unsigned long)jit_counts.bytes / 1024, (unsigned long)jit_counts.resets,
	       (unsigned long)jit_counts.purges);
	printf("    PVR drawing %lu, longest %lu; longest CPU work %lu; late: %lu by the CPU, %lu by drawing\n",
	       (unsigned long)pvr_times.drawing / frames, (unsigned long)pvr_times.drawing_max,
	       (unsigned long)pvr_times.work_max, (unsigned long)pvr_times.late_work,
	       (unsigned long)pvr_times.late_drawing);
	printf("    sound %lu, longest %lu; %lu Hz and %lu Hz, %lu queued, %lu restarts; tones %u %u %u %u\n",
	       (unsigned long)sound_times.us / frames, (unsigned long)sound_times.longest,
	       (unsigned long)sound_rate(0), (unsigned long)sound_rate(1),
	       (unsigned long)sound_times.queued, (unsigned long)sound_times.restarts,
	       snd.tone[0].level, snd.tone[1].level, snd.tone[2].level, snd.tone[3].level);
	if (rom.paged)
		printf("    ROM pages: %lu read, longest %lu us, %lu us in all; %lu nearly dropped\n",
		       (unsigned long)rom_times.reads, (unsigned long)rom_times.longest,
		       (unsigned long)rom_times.all, (unsigned long)rom.returned);
	clear_report();
}

/* After a frame, with frame skip on: holds the game to one frame a vblank, which otherwise the wait
 * for the PVR does, and says whether to leave out the next picture */
static bool skip_next(void)
{
	static u32 due, in_a_row;
	u32 now = pvr_get_vbl_count();
	bool behind;

	due++;
	if (ui_skip == SKIP_OFF || (s32)(now - due) > 4 || (s32)(now - due) < -1)
		due = now;	/* too late to catch up, or back from the menu */
	while ((s32)(now - due) < 0) {
		thd_pass();
		now = pvr_get_vbl_count();
	}
	behind = now != due;
	if (ui_skip == SKIP_AUTO ? behind && in_a_row < 2 : in_a_row < (u32)(ui_skip == SKIP_1 ? 1 : ui_skip == SKIP_2 ? 2 : 0)) {
		in_a_row++;
		return true;
	}
	in_a_row = 0;
	return false;
}

int main(void)
{
	u32 was = 0, stale = 0xffff;	/* keys still down from the menu aren't the game's */
	bool open = true, skip = false;

	printf("gba-dc: Thumb and ARM recompiled, PVR video\n");
	if (pvr_start() || ui_start()) {
		printf("no room for the video textures\n");
		return 1;
	}
	if (save_start())
		printf("no saving\n");
	if (sound_start())
		printf("no sound\n");
	printf("vram: %lu KB free\n", (unsigned long)pvr_mem_available() / 1024);
	video_out = draw_line;
	if (menu_start(ROM_FRAMES))
		return 1;
	printf("X: menu. R + X: screenshot into build/pc. L + X: profile the next 10 seconds\n");
	if (*ROM_NAME && menu_boot(ROM_NAME)) {
		open = false;
		ui_hint(240);
		clear_report();
	}
	for (;;) {
		u32 keys = pad_read(), new = keys & ~was;

		if ((keys & K_QUIT) == K_QUIT)		/* back to the loader */
			break;
		if (open || (new & K_X && !(keys & (K_L | K_R)))) {
			bool first = open;

			if (!menu())
				break;
			if (first)
				ui_hint(240);
			open = false;
			was = stale = 0xffff;
			skip = false;
			clear_report();
			continue;
		}
		was = keys;
		stale &= keys;
		gba_keys(keys & ~stale & 0x3ff);
		if (new & K_X && keys & K_L)
			prof_start();
		pvr_skip = skip && !(new & K_X);	/* a screenshot needs this one */
		skipped += pvr_skip;
		gba_frame();
		sound_play();
		save_frame();
		ui_note(save_note());
		skip = skip_next();
		prof_frame();
		if (new & K_X && !(keys & K_L)) {
			sound_settle();
			take_shot();
			clear_report();
		}
		if (g.frames % 60 == 0)
			report();
	}
	sound_pause();
	save_finish(NULL);
	return 0;
}
