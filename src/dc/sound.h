#pragma once
#include "core/gba.h"

int sound_start(void);
void sound_play(void);		/* after each frame */
void sound_pause(void);		/* before stopping for a while */
void sound_settle(void);	/* before using dcload */
extern struct sound_times { u32 us, longest, restarts, queued; } sound_times;
