#pragma once
#include "core/gba.h"

/* The first controller. The low ten bits are the GBA's keys: A B Y=Select Start, d-pad (or stick), R L */
enum { K_A = 1, K_B = 2, K_Y = 4, K_START = 8, K_RIGHT = 16, K_LEFT = 32, K_UP = 64, K_DOWN = 128, K_R = 256, K_L = 512,
       K_X = 1024, K_QUIT = K_A | K_B | K_Y | K_START | K_L | K_R };
u32 pad_read(void);
void take_shot(void);
