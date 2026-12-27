/* The sound as a WAV, mixed the plain way, to check src/core/sound.c by */
#include <stdio.h>
#include <string.h>
#include "core/gba.h"
#include "wav.h"

#define RATE 32768
static FILE *f;
static u32 total;

void wav_open(const char *path)
{
	static const u8 none[44];

	if ((f = fopen(path, "wb")))
		fwrite(none, 1, 44, f);
}

void wav_frame(void)
{
	static u32 from[2], left_over;
	static double at[4];
	static s8 noise[2][32767];
	s8 shape[3][128];
	u32 n = (left_over += 280896) / 512;

	if (!f)
		return;
	left_over %= 512;
	if (!noise[0][0]) {
		sound_noise(false, noise[0], 32767);
		sound_noise(true, noise[1], 32767);
	}
	for (int i = 0; i < 3; i++)
		sound_shape(i, shape[i], 128);
	for (u32 k = 0; k < n; k++) {
		int out[2] = { 0, 0 };

		for (int i = 0; i < 2; i++) {
			u32 made = snd.made[i] - from[i];
			u16 h = IO(SOUNDCNT_H);
			int v = made ? snd.ring[i][(from[i] + made * k / n) & (SND_RING - 1)] * (h >> (2 + i) & 1 ? 4 : 2) : 0;

			out[0] += h >> (9 + 4 * i) & 1 ? v : 0;
			out[1] += h >> (8 + 4 * i) & 1 ? v : 0;
		}
		for (int i = 0; i < 4; i++) {
			struct tone *t = &snd.tone[i];
			int v;

			at[i] += (double)t->clock / t->div / RATE;
			at[i] -= (int)(at[i] / (i < 3 ? 1 : 32767)) * (i < 3 ? 1 : 32767);
			v = (i < 3 ? shape[i][(int)(at[i] * 128) & 127] : noise[t->shape][(int)at[i] % 32767]) * t->level * 4 / 255;
			out[0] += t->pan <= 0 ? v : 0;
			out[1] += t->pan >= 0 ? v : 0;
		}
		for (int s = 0; s < 2; s++) {
			s16 v = (out[s] < -512 ? -512 : out[s] > 511 ? 511 : out[s]) * 64;

			fwrite(&v, 2, 1, f);
		}
	}
	total += n * 4;
	from[0] = snd.made[0];
	from[1] = snd.made[1];
}

void wav_close(void)
{
	u32 h[11] = { 0x46464952, total + 36, 0x45564157, 0x20746d66, 16, 0x00020001, RATE, RATE * 4, 0x00100004, 0x61746164, total };

	if (!f)
		return;
	rewind(f);
	fwrite(h, 4, 11, f);
	fclose(f);
}
