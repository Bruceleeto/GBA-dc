#pragma once
#include "ui.h"

/* The menu's list of what is on the VMUs. Not while a save is being written */
extern struct ui_files files;
void files_open(void);
bool files_keys(u32 keys);	/* once a frame, with what was pressed. False: closed */
