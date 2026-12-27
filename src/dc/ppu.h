#pragma once
/* GBA video on the PVR. Also builds on the PC against libpvr: make pvrcheck */
#include "core/gba.h"

int pvr_start(void);

/* Where the picture goes on the TV. Anyone may draw over it: pvr_over is called for the opaque
 * list, after the game's, and for the translucent one. The game is at z = 5000. */
#include "ui.h"
extern struct ui_size pvr_view;
extern void (*pvr_over)(bool translucent);
void pvr_show(bool game);	/* the last frame again, or only what is over it */

/* All that the last frame was drawn from: what each line looked like, then VRAM, palette, OAM */
struct line {
	u16 io[0x2c];	/* DISPCNT to BLDY */
	s32 ref[2][2];
};
int pvr_save(const char *path);
/* Why frames miss a vblank. Times in microseconds, since last cleared */
struct pvr_times {
	u32 drawing, drawing_max;	/* the PVR drawing a frame */
	u32 work_max;			/* the CPU, from one wait to the next */
	u32 late_work, late_drawing;	/* frames where the CPU, or drawing + our video time, took over a vblank */
};
extern struct pvr_times pvr_times;

extern bool pvr_skip;		/* leave the picture as it is. To be set between frames */
void pvr_line(unsigned y);	/* a video_out: notes the line, draws the frame after the last */
extern u32 pvr_waited;		/* us spent waiting for the PVR; the caller clears it */
extern unsigned pvr_missing;	/* effects asked for that it can't do yet: PVR_MISS_* */
enum { PVR_MISS_MOSAIC = 1, PVR_MISS_OBJ_WINDOW = 2, PVR_MISS_MIXED_BLEND = 4, PVR_MISS_VRAM = 8 };
