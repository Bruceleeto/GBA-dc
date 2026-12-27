#pragma once
/* The menu's looks. It knows nothing of pads or files, so the PC can draw it too: tools/uishot.sh */
#include "core/gba.h"

struct game {
	char path[200];
	char name[60];		/* without the brackets */
	u32 size;
};

struct ui {
	const struct game *games;
	int count, sel, playing;	/* playing: -1 if none */
	int top;			/* first row shown */
	float open;			/* 0: the game fills the screen. 1: it sits in its window */
	u32 frame, sel_frame;		/* now, and when sel last changed */
	const char *region, *code;	/* of the selected one, or NULL until known */
	bool fits;
	float controls;			/* 1: the list of buttons is up, over the rest */
	bool loading;
	float progress;
	const char *message;		/* in the window, when there is no game */
	int hour, minute;
};
enum { UI_ROWS = 11 };
extern const struct ui_size { const char *name; float sx, sy, left, top; bool smooth; } ui_sizes[];
extern int ui_size;			/* how big a game is outside the menu */
enum { UI_SIZES = 3 };

int ui_start(void);
void ui_frame(const struct ui *u);	/* draws a whole frame, the stopped game in its window */
void ui_over_game(const struct ui *u);	/* the same, but around a running game: it draws the frame */
void ui_playing(void);			/* back to the game alone */
void ui_hint(u32 frames);		/* say how to get to the menu for so long */
