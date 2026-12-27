#pragma once
#include "core/gba.h"

/* Saves on a VMU, one file a game. Writing takes seconds, so a thread does it while the game runs */
int save_start(void);
void save_load(const char *file_name);	/* after gba_reset, with nothing being written */
void save_frame(void);		/* after each: once the game stops changing its save, write it */
void save_now(void);		/* if there is anything to write, start */
bool save_finish(void (*meanwhile)(void));	/* and wait. False: it couldn't be written */
void save_deleted(const char *vmu_file);	/* someone did: write it again when the game next saves */
const char *save_note(void);	/* what to tell the player at the moment, or NULL */
