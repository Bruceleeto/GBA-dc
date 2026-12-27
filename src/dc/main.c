#include <kos.h>
#include "core/gba.h"
#include "rom.h"
#include "ppu.h"
#include "prof.h"
#include "sound.h"
#include "jit/jit.h"

KOS_INIT_FLAGS(INIT_DEFAULT);

/* To test paging with a small game: make ROM_FRAMES=n, in pages of 32 KB. 0: all the RAM there is */
#ifndef ROM_FRAMES
#define ROM_FRAMES 0
#endif

void gba_log(const char *text)
{
	printf("%s\n", text);
}

static bool x_down, l_down;

/* The TV's picture, and what it should have been drawn from: tools/shot.py compares them */
static void take_shot(void)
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

static u16 read_pad(void)
{
	static const struct { u32 dc; u16 gba; } map[] = {
		{ CONT_A, 1 << 0 }, { CONT_B, 1 << 1 }, { CONT_Y, 1 << 2 }, { CONT_START, 1 << 3 },
		{ CONT_DPAD_RIGHT, 1 << 4 }, { CONT_DPAD_LEFT, 1 << 5 }, { CONT_DPAD_UP, 1 << 6 },
		{ CONT_DPAD_DOWN, 1 << 7 },
	};
	maple_device_t *dev = maple_enum_type(0, MAPLE_FUNC_CONTROLLER);
	cont_state_t *st = dev ? maple_dev_status(dev) : NULL;
	u16 keys = 0;

	if (!st)
		return 0;
	for (unsigned i = 0; i < sizeof(map) / sizeof(*map); i++)
		if (st->buttons & map[i].dc)
			keys |= map[i].gba;
	x_down = st->buttons & CONT_X;
	l_down = st->ltrig > 64;
	if (st->rtrig > 64)
		keys |= 1 << 8;
	if (st->ltrig > 64)
		keys |= 1 << 9;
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

int main(void)
{
	bool x_was = false;
	u64 t;

	printf("gba-dc: Thumb and ARM recompiled, PVR video\n");
	if (rom_load("/pc", ROM_FRAMES) && rom_load("/cd", ROM_FRAMES))
		return 1;
	if (pvr_start()) {
		printf("no room for the video textures\n");
		return 1;
	}
	if (sound_start())
		printf("no sound\n");
	printf("vram: %lu KB free\n", (unsigned long)pvr_mem_available() / 1024);
	printf("X: screenshot into build/pc. L + X: profile the next 10 seconds\n");
	video_out = draw_line;
	gba_reset();
	jit_start();
	t = timer_us_gettime64();
	for (;;) {
		u16 keys = read_pad();

		if ((keys & 0x30f) == 0x30f)	/* A B Y Start L R: back to the loader */
			break;
		gba_keys(keys);
		if (x_down && l_down)
			prof_start();
		gba_frame();
		sound_play();
		prof_frame();
		if (x_down && !l_down && !x_was)
			take_shot();
		x_was = x_down;
		if (g.frames % 60 == 0) {
			u64 n = timer_us_gettime64();
			u32 all = (n - t) / 60, draw = draw_us / 60, wait = pvr_waited / 60;

			printf("frame %lu: %.1f fps, %lu us a frame: video %lu, waiting for the PVR %lu, the rest %lu%s\n",
			       (unsigned long)g.frames, (double)(1e6f / all), (unsigned long)all,
			       (unsigned long)(draw - wait), (unsigned long)wait, (unsigned long)(all - draw), pvr_missing ? " *" : "");
			printf("    %lu interpreted a frame; %lu blocks, %lu KB made, %lu resets, %lu purges\n",
			       (unsigned long)jit_counts.stepped / 60, (unsigned long)jit_counts.blocks,
			       (unsigned long)jit_counts.bytes / 1024, (unsigned long)jit_counts.resets,
			       (unsigned long)jit_counts.purges);
			printf("    PVR drawing %lu, longest %lu; longest CPU work %lu; late: %lu by the CPU, %lu by drawing\n",
			       (unsigned long)pvr_times.drawing / 60, (unsigned long)pvr_times.drawing_max,
			       (unsigned long)pvr_times.work_max, (unsigned long)pvr_times.late_work,
			       (unsigned long)pvr_times.late_drawing);
			printf("    sound %lu, longest %lu; %lu Hz and %lu Hz, %lu queued, %lu restarts; tones %u %u %u %u\n",
			       (unsigned long)sound_times.us / 60, (unsigned long)sound_times.longest,
			       (unsigned long)sound_rate(0), (unsigned long)sound_rate(1),
			       (unsigned long)sound_times.queued, (unsigned long)sound_times.restarts,
			       snd.tone[0].level, snd.tone[1].level, snd.tone[2].level, snd.tone[3].level);
			sound_times = (struct sound_times){ 0 };
			if (rom.paged)
				printf("    ROM pages: %lu read, longest %lu us, %lu us in all; %lu nearly dropped\n",
				       (unsigned long)rom_times.reads, (unsigned long)rom_times.longest,
				       (unsigned long)rom_times.all, (unsigned long)rom.returned);
			rom.returned = 0;
			rom_times = (struct rom_times){ 0 };
			pvr_times = (struct pvr_times){ 0 };
			jit_counts.stepped = 0;
			pvr_missing = 0;
			draw_us = 0;
			pvr_waited = 0;
			t = timer_us_gettime64();
		}
	}
	return 0;
}
