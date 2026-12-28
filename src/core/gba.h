#pragma once
/* The portable GBA: correct first. The Dreamcast's fast paths are checked against this. */
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

typedef uint8_t u8;
typedef uint16_t u16;
typedef uint32_t u32;
typedef uint64_t u64;
typedef int8_t s8;
typedef int16_t s16;
typedef int32_t s32;
typedef int64_t s64;

#define ROM_PAGE      0x8000u
#define ROM_MAX_PAGES 1024

struct rom {
	const u8 *page[ROM_MAX_PAGES];	/* NULL: ask rom_miss() */
	u32 size, pages, frames;
	bool paged;		/* it doesn't all fit: pages come and go */
	u8 save_type;
	u32 loaded, returned;	/* pages read again since the start; pages nearly dropped */
};
extern struct rom rom;
extern u32 rom_map[];		/* for the recompiler: rom.c */
/* memory: frames of 32 KB, at least 16. Returns how many it used. */
u32 rom_open(u32 size, u8 *memory, u32 frames);
const u8 *rom_miss(u32 page);
void rom_read_page(u32 page, u8 *to);	/* the platform's; pads the end with 0xff */
static inline const u8 *rom_page(u32 i) { return rom.page[i] ? rom.page[i] : rom_miss(i); }

enum { MODE_USR = 0x10, MODE_FIQ, MODE_IRQ, MODE_SVC, MODE_ABT = 0x17, MODE_UND = 0x1b, MODE_SYS = 0x1f };
enum {
	IRQ_VBLANK = 1, IRQ_HBLANK = 2, IRQ_VCOUNT = 4, IRQ_TIMER0 = 8, IRQ_SERIAL = 0x80,
	IRQ_DMA0 = 0x100, IRQ_KEYPAD = 0x1000,
};
enum { SAVE_NONE, SAVE_SRAM, SAVE_FLASH64, SAVE_FLASH128, SAVE_EEPROM };

/* Register offsets, as indices into io[] when halved */
enum {
	DISPCNT = 0x00, DISPSTAT = 0x04, VCOUNT = 0x06, BG0CNT = 0x08, BG0HOFS = 0x10, BG0VOFS = 0x12,
	BG2PA = 0x20, BG2X = 0x28, BG2Y = 0x2c, BG3PA = 0x30, WIN0H = 0x40, WIN0V = 0x44, WININ = 0x48,
	WINOUT = 0x4a, MOSAIC = 0x4c, BLDCNT = 0x50, BLDALPHA = 0x52, BLDY = 0x54,
	SOUNDCNT_H = 0x82, SOUNDCNT_X = 0x84, SOUNDBIAS = 0x88, FIFO_A = 0xa0, FIFO_B = 0xa4,
	DMA0SAD = 0xb0, TM0CNT_L = 0x100, SIODATA32 = 0x120, SIOCNT = 0x128, SIODATA8 = 0x12a,
	KEYINPUT = 0x130, KEYCNT = 0x132, RCNT = 0x134, IE = 0x200, IF = 0x202, WAITCNT = 0x204,
	IME = 0x208, POSTFLG = 0x300,
};
#define IO(reg) (g.io[(reg) >> 1])

struct timer {
	u32 start, count;	/* it read count at time start */
	u16 reload, cnt;
};

struct dma {
	u32 src, dst, latch;
};

struct fifo {
	s8 data[32];
	u8 head, count;
	s8 out;
};

struct gba {
	/* CPU. During an instruction r[15] reads as the GBA's does; pc is what runs next */
	u32 r[16];
	u32 pc;
	s32 left;		/* cycles to the deadline */
	u32 jit_nz, jit_c, jit_v;	/* flags as compiled code keeps them. It reaches r[8] to here */
	u8 n, z, c, v;		/* 0 or 1 */
	u8 thumb, irq_off, fiq_off, mode;
	u8 check;		/* look at events at the next edge */
	u8 edge;		/* the last instruction was one: see cpu_run */
	u8 waits_changed;
	u8 costs_changed;	/* for the recompiler: cost_s and cost_n were worked out again */
	u8 timers_changed;	/* timer_at is out of date */
	u8 halted, frame_done;
	u8 cost_s[2][16], cost_n[2][16];	/* [thumb][region]: cycles to fetch */
	u32 spsr[6], bank[6][2], fiq_regs[2][5];

	u32 deadline;		/* now = deadline - left */
	u32 video_at;		/* when a line next starts or enters hblank */
	u32 video_wake;		/* the first of those that anyone would notice */
	u32 timer_at;		/* when a timer next does something */
	u8 in_hblank;
	struct timer timer[4];
	struct dma dma[4];
	struct fifo fifo[2];
	s32 bg_ref[2][2];	/* affine position, stepped each line */
	u32 dma_bus, bios_bus;
	bool in_dma;
	u32 wait_pc;		/* IntrWait in progress at this SWI, or 0 */
	u8 booting;		/* a real BIOS is running, up to its jump into the game */

	u16 io[0x200] __attribute__((aligned(32)));
	u32 bios[0x200 / 4];
	u8 code_map[(0x8000 + 0x40000) >> 7];	/* RAM whose writes matter, IWRAM first. 1: compiled; 2: read by DMA each line */
	u8 iwram[0x8000] __attribute__((aligned(32)));
	u8 ewram[0x40000] __attribute__((aligned(32)));
	u8 vram[0x18000] __attribute__((aligned(32)));
	u8 vram_again[0x8000];	/* what is read past it: the last 32 KB */
	u16 pal[0x200], oam[0x200];
	u32 vram_stamp[0x18000 / 32];	/* video_time when each 32 bytes last changed */
	u32 vram_block[0x18000 / 2048];	/* the latest of each 2 KB */
	u32 pal_stamp;

	u8 save[0x20000];
	u8 save_type, save_dirty, flash_state, flash_bank, flash_id, flash_erase;
	u8 ee_address;		/* how many bits: 6 (512 bytes) or 14 (8 KB), 0 until known */
	u8 ee_got, ee_reads, ee_left;	/* bits of this command so far; it is a read; bits to send */
	u16 ee_block;
	u64 ee_data;
	u16 fb[160][240];
	u32 frames;
	bool debug_on;
	char debug[0x101];
};
extern struct gba g;

static inline u32 now(void) { return g.deadline - g.left; }
/* Look at events at the next edge */
static inline void poke(void) { g.check = 1; }

/* Platform */
void gba_log(const char *text);

/* gba.c */
void gba_reset(void);
void gba_frame(void);
void gba_keys(u16 pressed);	/* 1 = down, KEYINPUT's bit order */
void sched_run(void);
extern bool video_lazy;		/* do many lines at once, where it makes no difference. Needs the recompiler, which sees writes to RAM */
void video_sync(void);		/* before changing, or reading, what they depend on or change */
void video_look(void);		/* before reading DISPSTAT or VCOUNT */
void video_plan(void);		/* after changing DISPSTAT */
void irq_raise(u16 bits);

/* mem.c */
u32 save_size(void);		/* of g.save, 0 if the game has no save chip */
void eeprom_dma(u32 dst, u32 n);	/* its length tells the chip's size */

/* cpu.c */
/* Runs until events need looking at. That is only noticed at an edge: a backward or indirect
 * jump, an SWI, or a write to CPSR. Compiled code can't afford to look more often, and both
 * must notice at the same instruction. */
void cpu_run(void);
extern void (*cpu_exec)(void);	/* cpu_run, or the recompiler */
void cpu_step(void);
extern bool cpu_passed;		/* the next one's condition is known to hold, whatever the flags say */
static inline bool cpu_due(void) { return g.check || g.left <= 0; }
void cpu_jump(u32 addr);	/* and Thumb/ARM as g.thumb says */
void cpu_set_cpsr(u32 v);
void cpu_control(u32 v);
u32 cpu_cpsr(void);
u32 cpu_mrs(u32 op);
void cpu_msr(u32 op, u32 v);	/* the instruction, and what it writes */
void cpu_irq(void);
void cpu_swi(void);		/* into a real BIOS */
bool cpu_bios_irq(void);	/* the BIOS's way in or out of an interrupt, all at once. False: not there */

/* mem.c. Addresses are aligned down; reads zero-extend, never rotate */
u32 rd8(u32 a);
u32 rd16(u32 a);
u32 rd32(u32 a);
void wr8(u32 a, u32 v);
void wr16(u32 a, u32 v);
void wr32(u32 a, u32 v);
u32 fetch16(u32 a);
bool mem_copy(u32 dst, u32 src, u32 bytes, unsigned unit);	/* false: not a simple one, nothing done */
void vram_words(u32 off, const u32 *s, unsigned n);
u32 fetch32(u32 a);
extern void (*find_pc)(void);		/* makes g.r[15] right, if it may not be */
extern void (*code_written)(u32 off);	/* a write near compiled code; off from g.iwram */

/* io.c */
u32 io_read(u32 off);		/* halfword */
void io_write(u32 off, u16 v, u16 mask);
void io_update_waits(void);
void dma_trigger(unsigned timing);
bool hdma_quiet(void);		/* each line's DMA, if any, only changes how lines look */
void hdma_watch(void);		/* look out for writes to what it is going to read */
void hdma_wrote(u32 word, u32 n);	/* 32 words at most have been, from g.iwram */
void timer_events(void);
void timer_catch_up(void);	/* the samples nobody was woken for */
u32 timer_next(void);		/* cycles from now, or a lot */

/* sound.c */
#define SND_RING 4096u
struct tone {
	u32 clock, div;		/* periods a second = clock / div; for noise, samples */
	u32 shape;		/* changes when the waveform does */
	u8 level;		/* 0 to 120, where a stream at full volume is 255 */
	s8 pan;			/* -1 left, 0 both, 1 right */
};
extern struct sound {
	s8 ring[2][SND_RING];	/* what each FIFO played */
	u32 made[2];		/* samples so far */
	struct tone tone[4];	/* square, square, wave, noise */
	u8 wave[2][16];
	u32 wave_changes;
} snd;
void sound_sample(int i, s8 v);
u32 sound_rate(int i);
void sound_write(u32 off, u16 old, u16 mask);
void sound_off(void);
void sound_frame(void);
void sound_shape(int i, s8 *out, unsigned n);
void sound_noise(bool brief, s8 *out, unsigned n);

/* bios.c */
void bios_init(void);
extern const u8 *bios_rom;	/* the 16 KB of a real one, or NULL. Only its start-up is run: the calls stay ours */
extern bool bios_logo;		/* and only if this is set, when a game is reset */
bool bios_boots(void);		/* it can: it stops at a cartridge without the right header */
void bios_done(void);
void bios_swi(unsigned n, u32 swi_pc);

/* Who draws a line: the software renderer unless told otherwise. A renderer that caches
 * textures ends its frame with video_time++ and compares it with the stamps. */
extern void (*video_out)(unsigned y);
extern u32 video_time;
static inline void vram_touch(u32 off) { g.vram_block[off >> 11] = g.vram_stamp[off >> 5] = video_time; }

/* video.c */
void video_line(unsigned y);
