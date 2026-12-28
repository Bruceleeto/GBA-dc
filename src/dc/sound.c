/* GBA sound on the AICA: nothing is mixed on the SH-4. Each sample stream is a voice looping over
 * a ring in sound RAM that we stay ahead of; each tone is a voice looping over its waveform. */
#include <stdlib.h>
#include <kos.h>
#include <dc/spu.h>
#include <dc/sound/sound.h>
#include <dc/sound/aica_comm.h>
#include "sound.h"

#define RING	32768u		/* in sound RAM, samples */
#define SHAPE	128u
#define TOP	88200u		/* the fastest PCM voice */

struct sound_times sound_times;

static struct stream {
	u32 ram, sent, at;	/* samples taken from snd.ring; where the next goes */
	u32 rate, vol, pan;
	u32 times;		/* each sample is there this often */
	s32 ahead;		/* smoothed, 1/16 samples */
	bool running;
} streams[2];

static struct voice {
	u32 ram[2];
	u32 shape, n, rate, vol, pan;
	u8 use;
	bool started;
} voices[4];

static void command(int ch, u32 what, u32 ram, u32 length, u32 rate, u32 vol, u32 pan)
{
	AICA_CMDSTR_CHANNEL(tmp, cmd, chan);

	memset(tmp, 0, sizeof(tmp));
	cmd->cmd = AICA_CMD_CHAN;
	cmd->size = AICA_CMDSTR_CHANNEL_SIZE;
	cmd->cmd_id = ch;
	chan->cmd = what;
	chan->base = ram;
	chan->type = AICA_SM_8BIT;
	chan->length = chan->loopend = length;
	chan->loop = 1;
	chan->freq = rate;
	chan->vol = vol;
	chan->pan = pan;
	snd_sh4_to_aica(tmp, cmd->size);
}

static u32 pan_of(int side)
{
	return side < 0 ? 0 : side > 0 ? 255 : 128;
}

/* Sound RAM is slow to write: the frame's pieces are gathered here and DMA takes them, one after another */
#define LUMP	4096u
static u8 held[2 * LUMP] __attribute__((aligned(32)));
static u8 silence[LUMP] __attribute__((aligned(32)));
static struct piece { const void *from; u32 to, n; } pieces[12];
static u32 filled, npieces, piece;
static volatile bool sending;
static bool direct;	/* this frame goes the slow way: the DMA is still busy with the last */

static void send_next(void *unused)
{
	(void)unused;
	while (piece < npieces) {
		const struct piece *p = &pieces[piece++];

		if (!spu_dma_transfer((void *)p->from, p->to, p->n, 0, send_next, NULL))
			return;
		spu_memload_sq(p->to, (void *)p->from, p->n);
	}
	sending = false;
}

static void send_all(void)
{
	if (direct || !npieces)
		return;
	dcache_purge_range((uintptr_t)held, filled);
	sending = true;
	piece = 0;
	send_next(NULL);
}

/* Before dcload, which uses the same bus without asking: wait for the DMA, but not for ever */
void sound_settle(void)
{
	u64 t = timer_us_gettime64();

	while (sending && timer_us_gettime64() - t < 5000)
		;
}

static void load(u32 to, const void *from, u32 n)
{
	if (direct || npieces == sizeof(pieces) / sizeof(*pieces))
		spu_memload_sq(to, (void *)from, n);
	else
		pieces[npieces++] = (struct piece){ from, to, n };
}

/* The GBA holds each sample until the next; the AICA draws a line between them, which dulls what is
 * played as slowly as games do. Sent several times over, a sample is held there too, but for a short
 * slope. n is a multiple of 32, and n * times at most LUMP */
static void load_held(u32 to, const s8 *from, u32 n, u32 times)
{
	static u32 spare[LUMP / 4] __attribute__((aligned(32)));
	bool room = !direct && filled + n * times <= sizeof(held);
	u32 *h = room ? (u32 *)(held + filled) : spare;

	if (times == 4)
		for (u32 k = 0; k < n; k++)
			h[k] = (u8)from[k] * 0x01010101u;
	else if (times == 2)
		for (u32 k = 0; k < n; k += 2)
			h[k / 2] = (u8)from[k] * 0x0101u | (u8)from[k + 1] * 0x01010000u;
	else
		memcpy(h, from, n);
	if (room) {
		filled += n * times;
		load(to, h, n * times);
	} else {
		spu_memload_sq(to, h, n * times);
	}
}

static void play_stream(int i)
{
	struct stream *s = &streams[i];
	u16 h = IO(SOUNDCNT_H) >> 4 * i;
	u32 rate = sound_rate(i), vol, pan, made = snd.made[i], change = 0;
	u32 times = rate <= TOP / 4 ? 4 : rate <= TOP / 2 ? 2 : 1;
	s32 target, ahead, bend;

	rate *= times;
	target = rate / 20;
	vol = !rate || made == s->sent ? 0 : IO(SOUNDCNT_H) >> (2 + i) & 1 ? 255 : 128;
	pan = pan_of((h >> 8 & 1) - (h >> 9 & 1));
	if (!vol) {
		s->running = false;
		s->sent = made & ~31u;
	} else {
		if (times != s->times) {	/* what is queued would play at the wrong speed */
			s->times = times;
			s->running = false;
		}
		ahead = (s->at - snd_get_pos(i)) & (RING - 1);
		if (!s->running || ahead > (s32)RING / 2) {	/* it caught up with us, or is starting */
			if (s->running)
				sound_times.restarts++;
			spu_memset_sq(s->ram, 0, RING);
			s->at = (snd_get_pos(i) + target + 127) & (RING - 128);	/* 32 samples, 4 times */
			s->ahead = target * 16;
			s->running = true;
			if (made - s->sent > SND_RING / 2)
				s->sent = (made - 512) & ~31u;
		}
		while (made - s->sent >= 32) {
			u32 n = (made - s->sent) & ~31u, from = s->sent & (SND_RING - 1);
			u32 was = s->at;

			if (n > SND_RING - from)
				n = SND_RING - from;
			if (n * times > RING - s->at)
				n = (RING - s->at) / times;
			if (n * times > LUMP)
				n = LUMP / times;
			load_held(s->ram + s->at, snd.ring[i] + from, n, times);
			s->sent += n;
			s->at = (s->at + n * times) & (RING - 1);
			if ((s->at ^ was) & -LUMP)	/* if we fall behind: silence, not an echo */
				load(s->ram + ((s->at + RING / 2) & (RING - LUMP)), silence, LUMP);
		}
		/* The TV is 1/400 faster than a GBA, and frames can be late: lean on the pitch, slowly and by
		 * 1/2% at most, or 2% if it is about to run dry */
		ahead = ((s->at - snd_get_pos(i)) & (RING - 1)) + (made - s->sent) * times;
		s->ahead += (ahead * 16 - s->ahead) / 32;
		ahead = s->ahead / 16 - target;
		if (ahead > target)
			ahead = target;
		bend = (s32)(rate / 200) * ahead / target;
		if (ahead < -target / 2)
			bend += (s32)(rate * 3 / 100) * (ahead + target / 2) / target;
		rate += rate / 400 + bend;
		if (labs((s32)(rate - s->rate)) > (s32)(rate / 2000))
			change |= AICA_CH_UPDATE_SET_FREQ;
		sound_times.queued = s->ahead / 16 / times;
	}
	if (vol != s->vol)
		change |= AICA_CH_UPDATE_SET_VOL;
	if (pan != s->pan)
		change |= AICA_CH_UPDATE_SET_PAN;
	if (!change)
		return;
	command(i, AICA_CH_CMD_UPDATE | change, 0, 0, rate, vol, pan);
	if (change & AICA_CH_UPDATE_SET_FREQ)
		s->rate = rate;
	s->vol = vol;
	s->pan = pan;
}

static void play_tone(int i)
{
	struct voice *v = &voices[i];
	const struct tone *t = &snd.tone[i];
	u32 vol = t->level, pan = pan_of(t->pan), n = SHAPE, rate, change = 0;

	if (!vol && !v->vol)
		return;
	if (i < 3) {	/* shorter periods for higher notes */
		while (n > 8 && t->clock / t->div * n > TOP / 2)
			n /= 2;
		rate = t->clock * n / t->div;
		if (rate > TOP)
			vol = 0, rate = TOP;	/* past hearing */
	} else {
		rate = t->clock / t->div;
		while (rate > TOP / 2)
			rate /= 2;
	}
	if (vol && (!v->started || v->shape != t->shape || v->n != n)) {
		u32 ram = v->ram[i < 3 ? v->use ^= 1 : t->shape], length = i < 3 ? SHAPE : t->shape ? 127 * 8 : 32767;

		if (i < 3) {
			s8 s[SHAPE + 32] __attribute__((aligned(32)));

			sound_shape(i, s, n);
			for (u32 k = n; k < sizeof(s); k++)
				s[k] = s[k - n];
			spu_memload_sq(ram, s, sizeof(s));
		}
		command(2 + i, AICA_CH_CMD_START, ram, length, rate, vol, pan);
		v->started = true;
		v->shape = t->shape;
		v->n = n;
	} else {
		if (rate != v->rate)
			change |= AICA_CH_UPDATE_SET_FREQ;
		if (vol != v->vol)
			change |= AICA_CH_UPDATE_SET_VOL;
		if (pan != v->pan)
			change |= AICA_CH_UPDATE_SET_PAN;
		if (!change)
			return;
		command(2 + i, AICA_CH_CMD_UPDATE | change, 0, 0, rate, vol, pan);
	}
	v->rate = rate;
	v->vol = vol;
	v->pan = pan;
}

void sound_play(void)
{
	u64 t = timer_us_gettime64();

	direct = sending;
	if (!direct)
		filled = npieces = 0;
	for (int i = 0; i < 2; i++)
		play_stream(i);
	for (int i = 0; i < 4; i++)
		play_tone(i);
	send_all();
	t = timer_us_gettime64() - t;
	sound_times.us += t;
	if (t > sound_times.longest)
		sound_times.longest = t;
}

void sound_pause(void)
{
	sound_settle();
	for (int i = 0; i < 6; i++)
		command(i, AICA_CH_CMD_UPDATE | AICA_CH_UPDATE_SET_VOL, 0, 0, 0, 0, 0);
	for (int i = 0; i < 2; i++)
		streams[i].vol = 0, streams[i].running = false;
	for (int i = 0; i < 4; i++)
		voices[i].vol = 0;
}

int sound_start(void)
{
	static s8 noise[32768] __attribute__((aligned(32)));
	u32 ram;

	dcache_purge_range((uintptr_t)silence, sizeof(silence));
	if (snd_init() < 0 || !(ram = snd_mem_malloc(2 * RING + 64 + 6 * (SHAPE + 32) + 2 * 32768)))
		return -1;
	for (int i = 0; i < 2; i++, ram += RING + 32) {
		streams[i].ram = ram;
		streams[i].rate = 16384;
		spu_memset_sq(ram, 0, RING + 32);
		command(i, AICA_CH_CMD_START, ram, RING, 16384, 0, 128);
	}
	for (int i = 0; i < 6; i++, ram += SHAPE + 32)
		voices[i / 2].ram[i & 1] = ram;
	for (int i = 0; i < 2; i++, ram += 32768) {
		voices[3].ram[i] = ram;
		sound_noise(i, noise, sizeof(noise));
		spu_memload_sq(ram, noise, sizeof(noise));
	}
	return 0;
}
