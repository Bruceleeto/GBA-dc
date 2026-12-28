/* Reset, and what happens when. */
#include <string.h>
#include "gba.h"

enum { LINE = 1232, HBLANK_AT = 1006, LINES = 228 };

struct gba g;
void (*video_out)(unsigned y) = video_line;
u32 video_time = 1;

void irq_raise(u16 bits)
{
	IO(IF) |= bits;
	poke();
}

static void vcount_check(void)
{
	u16 *st = &IO(DISPSTAT);

	if (IO(VCOUNT) == *st >> 8) {
		if (*st & 0x20)		/* even if the line before matched too: F-Zero asks for 32, then 33 */
			irq_raise(IRQ_VCOUNT);
		*st |= 4;
	} else {
		*st &= ~4;
	}
}

static void latch_bg_ref(void)
{
	for (int i = 0; i < 2; i++)
		for (int j = 0; j < 2; j++) {
			const u16 *p = &IO(BG2X + i * 0x10 + j * 4);

			g.bg_ref[i][j] = (s32)((u32)(p[0] | p[1] << 16) << 4) >> 4;
		}
}

static bool in_event;

static void video_event(void)
{
	u16 *st = &IO(DISPSTAT), *vc = &IO(VCOUNT);

	if (!g.in_hblank) {
		g.in_hblank = 1;
		g.video_at += LINE - HBLANK_AT;
		*st |= 2;
		in_event = true;
		if (*vc < 160) {
			video_out(*vc);
			for (int i = 0; i < 2; i++) {
				g.bg_ref[i][0] += (s16)IO(BG2PA + i * 0x10 + 2);
				g.bg_ref[i][1] += (s16)IO(BG2PA + i * 0x10 + 6);
			}
		}
		if (*st & 0x10)
			irq_raise(IRQ_HBLANK);
		if (*vc < 160)
			dma_trigger(2);
		in_event = false;
		return;
	}
	g.in_hblank = 0;
	g.video_at += HBLANK_AT;
	*st &= ~2;
	if (++*vc == LINES)
		*vc = 0;
	if (*vc == 160) {
		*st |= 1;
		g.frames++;
		g.frame_done = 1;
		latch_bg_ref();
		if (*st & 8)
			irq_raise(IRQ_VBLANK);
		in_event = true;
		dma_trigger(1);
		in_event = false;
	} else if (*vc == LINES - 1) {
		*st &= ~1;
	}
	vcount_check();
}

/* Most line starts and hblanks change nothing but DISPSTAT and VCOUNT, or note how a line looks.
 * Those are caught up with later, all at once, and only the others are events: vblank, the last
 * line, which may draw the frame, and interrupts. Going out to C at every line costs the game
 * its place in the instruction cache. */
static bool minor(u32 vc, bool in, u16 st, bool quiet)
{
	if (!in)
		return !(st & 0x10) && (vc >= 160 || (quiet && vc != 159));
	if (++vc == LINES)
		vc = 0;
	return vc != 160 && !((st & 0x20) && vc == st >> 8);
}

bool video_lazy;

void video_sync(void)
{
	bool passed = false, quiet;

	if (in_event || (s32)(now() - g.video_at) < 0)
		return;
	quiet = hdma_quiet();
	while ((s32)(now() - g.video_at) >= 0 && minor(IO(VCOUNT), g.in_hblank, IO(DISPSTAT), quiet)) {
		passed |= g.video_at == g.video_wake;
		video_event();
	}
	if (passed)
		video_plan();
}

void video_plan(void)
{
	u32 at = g.video_at, vc = IO(VCOUNT);
	u16 st = IO(DISPSTAT);
	bool in = g.in_hblank, quiet = hdma_quiet();

	for (; minor(vc, in, st, quiet) && (video_lazy || in || vc >= 160); in = !in) {
		if (in && ++vc == LINES)
			vc = 0;
		at += in ? HBLANK_AT : LINE - HBLANK_AT;
	}
	g.video_wake = at;
	if (video_lazy)
		hdma_watch();
}

/* Someone may be waiting for a change, so make the next one an event */
void video_look(void)
{
	if (in_event)
		return;
	while (g.video_at != g.video_wake && (s32)(now() - g.video_at) >= 0)
		video_event();
	if (g.video_at != g.video_wake) {
		g.video_wake = g.video_at;
		poke();
	}
}

void sched_run(void)
{
	if (g.waits_changed) {
		g.waits_changed = 0;
		io_update_waits();
	}
	do {
		u32 t = now(), next;

		if ((s32)(t - g.video_wake) >= 0) {
			u32 wake = g.video_wake;
			bool last;

			do {
				last = g.video_at == wake;
				video_event();
			} while (!last);
			video_plan();
		}
		if (g.timers_changed || (s32)(now() - g.timer_at) >= 0) {
			g.timers_changed = 0;
			timer_events();
			g.timer_at = now() + timer_next();
		}
		t = now();	/* DMA takes time */
		next = g.timer_at - t;
		if ((s32)(g.video_wake - t) < (s32)next)
			next = g.video_wake - t;
		g.deadline = t + next;
		g.left = next;
	} while (g.left <= 0);

	if (IO(IE) & IO(IF)) {
		g.halted = 0;
		if ((IO(IME) & 1) && !g.irq_off)
			cpu_irq();
	}
}

void gba_frame(void)
{
	g.frame_done = 0;
	while (!g.frame_done) {
		if (g.halted)
			g.left = 0;	/* straight to the deadline */
		else
			cpu_exec();
		sched_run();
		g.check = 0;
	}
	timer_catch_up();
	sound_frame();
}

void gba_keys(u16 pressed)
{
	u16 cnt = IO(KEYCNT), sel = cnt & 0x3ff;

	IO(KEYINPUT) = ~pressed & 0x3ff;
	if ((cnt & 0x4000) && ((cnt & 0x8000) ? (pressed & sel) == sel : pressed & sel))
		irq_raise(IRQ_KEYPAD);
}

/* The state the BIOS leaves behind. The save chip keeps what is in it */
void gba_reset(void)
{
	memset(&g, 0, offsetof(struct gba, save));
	memset(&g.save_type, 0, sizeof(g) - offsetof(struct gba, save_type));
	memset(&snd, 0, sizeof(snd));
	sound_off();
	for (unsigned i = 0; i < sizeof(g.vram_stamp) / sizeof(*g.vram_stamp); i++)
		g.vram_stamp[i] = video_time;
	for (unsigned i = 0; i < sizeof(g.vram_block) / sizeof(*g.vram_block); i++)
		g.vram_block[i] = video_time;
	g.pal_stamp = video_time;
	g.save_type = rom.save_type;
	bios_init();
	IO(KEYINPUT) = 0x3ff;
	IO(SOUNDBIAS) = 0x200;
	IO(BG2PA) = IO(BG2PA + 6) = IO(BG3PA) = IO(BG3PA + 6) = 0x100;
	IO(POSTFLG) = 1;
	IO(RCNT) = 0x8000;
	io_update_waits();
	g.mode = MODE_SYS;
	g.bank[2][0] = 0x03007fa0;
	g.bank[3][0] = 0x03007fe0;
	g.r[13] = 0x03007f00;
	g.video_at = g.video_wake = HBLANK_AT;
	g.timers_changed = 1;
	if (bios_boots()) {
		g.booting = 1;
		g.mode = MODE_SVC;
		g.irq_off = g.fiq_off = 1;
		g.bank[2][0] = g.bank[3][0] = g.r[13] = 0;
		IO(POSTFLG) = IO(SOUNDBIAS) = IO(RCNT) = 0;
		IO(DISPCNT) = 0x80;
	}
	cpu_jump(g.booting ? 0 : 0x08000000);
	g.left = 0;
	g.deadline = 0;
	g.check = 0;
	sched_run();
}
