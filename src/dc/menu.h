#pragma once
#include "core/gba.h"

/* Finds the games, in /pc, /cd and roms/ in either, and a gba_bios.bin, and takes the RAM for one: at most that many 32 KB pages, 0 for all there is */
int menu_start(u32 most);
/* Runs until a game is to go on: the one that was stopped, or another, loaded and reset. False: quit */
bool menu(void);
bool menu_boot(const char *part_of_name);	/* straight into a game. False if there is none like that */
