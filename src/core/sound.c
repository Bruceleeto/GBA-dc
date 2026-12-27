/* What the GBA's sound hardware is doing. Nothing is mixed here: whoever plays it takes the two
 * sample streams as they are, and the pitch, level and shape of the four tones once a frame. */
#include <string.h>
#include "gba.h"

struct sound snd __attribute__((aligned(32)));

static struct {
	bool on, timed, up;
	u8 env, env_step, env_left, sweep_left;
	u16 length;
	u32 freq;
} ch[4];
static u32 ticks;

static const u8 REG_ENV[4] = { 0x62, 0x68, 0x72, 0x78 }, REG_CTL[4] = { 0x64, 0x6c, 0x74, 0x7c };

void sound_sample(int i, s8 v)
{
	snd.ring[i][snd.made[i]++ & (SND_RING - 1)] = v;
}

/* Samples a second, 0 if the stream is off */
u32 sound_rate(int i)
{
	static const u8 shift[4] = { 0, 6, 8, 10 };
	u16 h = IO(SOUNDCNT_H) >> 4 * i;
	const struct timer *t = &g.timer[h >> 10 & 1];

	if (!(IO(SOUNDCNT_X) & 0x80) || !(h & 0x300) || !(t->cnt & 0x80))
		return 0;
	return 16777216 / ((0x10000u - t->reload) << shift[t->cnt & 3]);
}

static void start(int i)
{
	u16 env = IO(REG_ENV[i]);

	ch[i].on = i == 2 ? IO(0x70) & 0x80 : env & 0xf800;
	ch[i].env = env >> 12;
	ch[i].up = env & 0x800;
	ch[i].env_step = ch[i].env_left = env >> 8 & 7;
	if (!ch[i].length)
		ch[i].length = i == 2 ? 256 : 64;
	ch[i].freq = IO(REG_CTL[i]) & 0x7ff;
	ch[i].sweep_left = IO(0x60) >> 4 & 7;
}

/* IO(off) has just been written */
void sound_write(u32 off, u16 old, u16 mask)
{
	if (off >= 0x90) {	/* the bank that isn't playing */
		memcpy(&snd.wave[!(IO(0x70) & 0x40)][off - 0x90], &IO(off), 2);
		snd.wave_changes++;
		return;
	}
	if (off == 0x70) {
		if ((old ^ IO(0x70)) & 0x40)
			memcpy(&IO(0x90), snd.wave[!(IO(0x70) & 0x40)], 16);
		if ((old ^ IO(0x70)) & 0x60)
			snd.wave_changes++;
		if (!(IO(0x70) & 0x80))
			ch[2].on = false;
		return;
	}
	for (int i = 0; i < 4; i++) {
		if (off == REG_ENV[i]) {
			if (mask & 0xff)
				ch[i].length = i == 2 ? 256 - (IO(off) & 0xff) : 64 - (IO(off) & 0x3f);
			if (i != 2 && !(IO(off) & 0xf800))
				ch[i].on = false;
		}
		if (off == REG_CTL[i]) {
			ch[i].freq = IO(off) & 0x7ff;
			ch[i].timed = IO(off) & 0x4000;
			if (IO(off) & mask & 0x8000)
				start(i);
		}
	}
}

void sound_off(void)
{
	memset(ch, 0, sizeof(ch));
}

static void sweep(void)
{
	u16 s = IO(0x60);
	u32 d;

	if (!(s & 0x70) || !ch[0].sweep_left || --ch[0].sweep_left)
		return;
	ch[0].sweep_left = s >> 4 & 7;
	if (!(s & 7))
		return;
	d = ch[0].freq >> (s & 7);
	if (s & 8)
		ch[0].freq -= d;
	else if ((ch[0].freq += d) > 0x7ff)
		ch[0].on = false;
	if (ch[0].on)
		IO(0x64) = (IO(0x64) & ~0x7ff) | ch[0].freq;
}

/* A 256th of a second */
static void tick(void)
{
	static u8 n;

	n++;
	for (int i = 0; i < 4; i++) {
		if (ch[i].timed && ch[i].length && !--ch[i].length)
			ch[i].on = false;
		if (!(n & 3) && i != 2 && ch[i].env_step && !--ch[i].env_left) {
			ch[i].env_left = ch[i].env_step;
			if (ch[i].up ? ch[i].env < 15 : ch[i].env > 0)
				ch[i].env += ch[i].up ? 1 : -1;
		}
	}
	if (!(n & 1))
		sweep();
}

/* Once a frame. The hardware's own steps are 64 to 256 a second, so this is close to enough */
void sound_frame(void)
{
	u16 l = IO(0x80), status = 0;
	unsigned quieter = IO(SOUNDCNT_H) & 2 ? 0 : 2 - (IO(SOUNDCNT_H) & 1);

	for (ticks += 280896; ticks >= 65536; ticks -= 65536)
		tick();
	for (int i = 0; i < 4; i++) {
		struct tone *t = &snd.tone[i];
		u32 right = l >> (8 + i) & 1 ? (l & 7) + 1 : 0, left = l >> (12 + i) & 1 ? (l >> 4 & 7) + 1 : 0;
		u32 loud = left > right ? left : right, env = ch[i].env;

		status |= ch[i].on << i;
		if (i == 2) {
			static const u8 vol[4] = { 0, 60, 30, 15 };	/* quarters of 15 */
			u16 v = IO(0x72);

			env = v & 0x8000 ? 45u : vol[v >> 13 & 3];
		} else
			env *= 4;
		/* at its loudest a tone swings 240 where a stream swings 1024 */
		t->level = ch[i].on ? (env * loud / 4) >> quieter : 0;
		t->pan = left && right ? 0 : left ? -1 : 1;
		if (i < 2) {
			t->clock = 131072;
			t->div = 2048 - ch[i].freq;
			t->shape = IO(REG_ENV[i]) >> 6 & 3;
		} else if (i == 2) {
			t->clock = IO(0x70) & 0x20 ? 32768 : 65536;
			t->div = 2048 - ch[i].freq;
			t->shape = snd.wave_changes;
		} else {
			u16 c = IO(0x7c);

			t->clock = 1048576 >> ((c >> 4 & 15) + 1);
			t->div = c & 7 ? 2 * (c & 7) : 1;
			t->shape = c >> 3 & 1;
		}
	}
	if (IO(SOUNDCNT_X) & 0x80)
		IO(SOUNDCNT_X) = 0x80 | status;
}

/* One period of tone 0 to 2 in n samples */
void sound_shape(int i, s8 *out, unsigned n)
{
	if (i < 2) {
		static const u8 eighths[4] = { 1, 2, 4, 6 };
		unsigned d = eighths[snd.tone[i].shape];

		for (unsigned k = 0; k < n; k++)	/* no DC, or level changes click */
			out[k] = k * 8 / n < d ? (int)(126 * (8 - d) / 8) : -(int)(126 * d / 8);
	} else {
		unsigned bank = IO(0x70) >> 6 & 1, len = IO(0x70) & 0x20 ? 64 : 32;
		int sum = 0, v[64];

		for (unsigned k = 0; k < len; k++) {
			u8 b = snd.wave[(bank + (k >> 5)) & 1][k >> 1 & 15];

			sum += v[k] = k & 1 ? b & 15 : b >> 4;
		}
		for (unsigned k = 0; k < n; k++)
			out[k] = (v[k * len / n] * (int)len - sum) * 126 / 15 / (int)len;
	}
}

/* The whole sequence: 32767 samples, or 127 */
void sound_noise(bool brief, s8 *out, unsigned n)
{
	u32 x = brief ? 0x40 : 0x4000;

	while (n--) {
		bool bit = x & 1;

		x >>= 1;
		if (bit)
			x ^= brief ? 0x60 : 0x6000;
		*out++ = bit ? 63 : -63;
	}
}
