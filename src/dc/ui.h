#pragma once
/* The menu's looks. It knows nothing of pads or files, so the PC can draw it too: tools/uishot.sh */
#include "core/gba.h"

struct game {
	char path[200];
	char name[60];		/* without the brackets */
	u32 size;
	bool picture;		/* there may be one for the menu */
};

enum { UI_FILES = 200, UI_FILE_ROWS = 9 };
struct ui_files {
	char vmu[4];			/* "A1" */
	int vmus, which, room;		/* how many there are, this one, its free blocks: -1 if it can't be read */
	int count, sel, top;
	bool ask;			/* delete the chosen one? */
	const char *said;		/* how that went, or NULL */
	struct ui_file {
		char name[13], title[33];
		u16 blocks;
		bool ours;
	} file[UI_FILES];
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
	float options;			/* the same for these */
	int option;			/* the chosen one, OPT_* */
	float saves;			/* and for the files on the VMUs */
	const struct ui_files *files;
	float preview;			/* how much of the chosen game's picture shows */
	const char *note;		/* a word at the top, or NULL */
	bool loading;
	float progress;
	const char *message;		/* in the window, when there is no game */
	int hour, minute;
};
enum { UI_ROWS = 11 };
extern const struct ui_size { const char *name; float sx, sy, left, top; bool smooth; } ui_sizes[];
extern int ui_size;			/* how big a game is outside the menu */
enum { UI_SIZES = 3 };
enum { SKIP_OFF, SKIP_AUTO, SKIP_1, SKIP_2, UI_SKIPS };
extern int ui_skip;			/* pictures not drawn, to keep a slow game at its speed */
enum { OPT_SIZE, OPT_SKIP, OPT_LOGO, OPT_SAVES, UI_OPTIONS };

int ui_start(void);
void ui_picture(const u16 *rows, int y, int n);	/* some of the preview, RGB565, while it doesn't show */
void ui_frame(const struct ui *u);	/* draws a whole frame, the stopped game in its window */
void ui_over_game(const struct ui *u);	/* the same, but around a running game: it draws the frame */
void ui_playing(void);			/* back to the game alone */
void ui_note(const char *what);		/* over the running game until told otherwise. NULL: nothing */
void ui_hint(u32 frames);		/* say how to get to the menu for so long */
