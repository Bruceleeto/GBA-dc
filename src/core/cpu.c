/* ARM7TDMI interpreter. Cycle costs depend only on the instruction and where it runs from,
 * so that the recompiler can add them up when it compiles. */
#include "gba.h"

#define R g.r
#define SIGN(x) ((u32)(x) >> 31)

#ifdef STEP_HOOK
void flags_hook(void);	/* someone is about to look at all of them */
#else
#define flags_hook() ((void)0)
#endif

/* ---- modes and flags ---- */

static int bank_of(u32 mode)
{
	switch (mode & 0x1f) {
	case MODE_FIQ: return 1;
	case MODE_IRQ: return 2;
	case MODE_SVC: return 3;
	case MODE_ABT: return 4;
	case MODE_UND: return 5;
	}
	return 0;
}

static void set_mode(u32 mode)
{
	int from = bank_of(g.mode), to = bank_of(mode);

	g.mode = mode & 0x1f;
	if (from == to)
		return;
	if (from == 1 || to == 1)
		for (int i = 0; i < 5; i++) {
			g.fiq_regs[from == 1][i] = R[8 + i];
			R[8 + i] = g.fiq_regs[to == 1][i];
		}
	g.bank[from][0] = R[13];
	g.bank[from][1] = R[14];
	R[13] = g.bank[to][0];
	R[14] = g.bank[to][1];
}

u32 cpu_cpsr(void)
{
	return (u32)g.n << 31 | (u32)g.z << 30 | (u32)g.c << 29 | (u32)g.v << 28 |
	       g.irq_off << 7 | g.fiq_off << 6 | g.thumb << 5 | g.mode;
}

/* MSR CPSR_c. The caller sees to it being an edge */
void cpu_control(u32 v)
{
	if (g.mode == MODE_USR)
		return;
	if (g.irq_off && !(v & 0x80))
		poke();
	g.irq_off = v >> 7 & 1;
	g.fiq_off = v >> 6 & 1;
	set_mode(v);
}

void cpu_set_cpsr(u32 v)
{
	g.n = v >> 31;
	g.z = v >> 30 & 1;
	g.c = v >> 29 & 1;
	g.v = v >> 28 & 1;
	if (g.irq_off && !(v & 0x80))
		poke();
	g.irq_off = v >> 7 & 1;
	g.fiq_off = v >> 6 & 1;
	g.thumb = v >> 5 & 1;
	set_mode(v);
	g.edge = 1;
}

void cpu_jump(u32 addr)
{
	g.pc = addr & (g.thumb ? ~1u : ~3u);
	g.left -= g.cost_n[g.thumb][addr >> 24 & 15] + g.cost_s[g.thumb][addr >> 24 & 15];
	g.edge = 1;
	if (g.booting && addr >> 24 >= 8)
		bios_done();
}

/* To a fixed address: going forward is no edge */
static void branch(u32 addr, u32 at)
{
	cpu_jump(addr);
	g.edge = addr <= at;
}

static void exchange(u32 addr)
{
	g.thumb = addr & 1;
	cpu_jump(addr);
}

static void enter(u32 mode, u32 lr, u32 vector)
{
	u32 cpsr = cpu_cpsr();

	set_mode(mode);
	g.spsr[bank_of(mode)] = cpsr;
	R[14] = lr;
	g.irq_off = 1;
	g.thumb = 0;
	cpu_jump(vector);
}

void cpu_irq(void)
{
	flags_hook();
	enter(MODE_IRQ, g.pc + 4, 0x18);
}

void cpu_swi(void)
{
	flags_hook();
	enter(MODE_SVC, g.pc, 0x08);
}

static bool cond(u32 c)
{
	switch (c) {
	case 0x0: return g.z;
	case 0x1: return !g.z;
	case 0x2: return g.c;
	case 0x3: return !g.c;
	case 0x4: return g.n;
	case 0x5: return !g.n;
	case 0x6: return g.v;
	case 0x7: return !g.v;
	case 0x8: return g.c && !g.z;
	case 0x9: return !g.c || g.z;
	case 0xa: return g.n == g.v;
	case 0xb: return g.n != g.v;
	case 0xc: return !g.z && g.n == g.v;
	case 0xd: return g.z || g.n != g.v;
	case 0xe: return true;
	}
	return false;
}

static inline u32 nz(u32 r)
{
	g.n = SIGN(r);
	g.z = !r;
	return r;
}

static u32 adds(u32 a, u32 b, u32 carry)
{
	u64 t = (u64)a + b + carry;
	u32 r = t;

	g.c = t >> 32;
	g.v = SIGN(~(a ^ b) & (a ^ r));
	return nz(r);
}

static u32 subs(u32 a, u32 b, u32 carry) { return adds(a, ~b, carry); }

/* ---- shifter ---- */

/* By an amount from a register: 0 changes nothing, 32 and up are real. *c is updated. */
static u32 shift_reg(unsigned type, u32 v, u32 n, u8 *c)
{
	if (!n)
		return v;
	switch (type) {
	case 0:
		*c = n <= 32 ? v >> (32 - n) & 1 : 0;
		return n < 32 ? v << n : 0;
	case 1:
		*c = n <= 32 ? v >> (n - 1) & 1 : 0;
		return n < 32 ? v >> n : 0;
	case 2:
		if (n >= 32) {
			*c = SIGN(v);
			return (s32)v >> 31;
		}
		*c = v >> (n - 1) & 1;
		return (s32)v >> n;
	}
	n &= 31;
	if (n)
		v = v >> n | v << (32 - n);
	*c = SIGN(v);
	return v;
}

/* By a constant: 0 means 32, or RRX */
static u32 shift_imm(unsigned type, u32 v, u32 n, u8 *c)
{
	if (!n && type) {
		if (type == 3) {
			u32 r = v >> 1 | (u32)*c << 31;

			*c = v & 1;
			return r;
		}
		n = 32;
	}
	return shift_reg(type, v, n, c);
}

/* ---- loads that rotate ---- */

static u32 load32(u32 a)
{
	u32 v = rd32(a), n = 8 * (a & 3);

	return n ? v >> n | v << (32 - n) : v;
}

static u32 load16(u32 a)
{
	u32 v = rd16(a);

	return a & 1 ? v >> 8 | v << 24 : v;
}

static u32 load16s(u32 a) { return a & 1 ? (u32)(s8)rd8(a) : (u32)(s16)rd16(a); }

/* Load or store several. Returns the base's new value; pc is the stored r15. */
static void multiple(u32 rn, u32 list, bool load, bool up, bool pre, bool wback, bool user)
{
	u32 base = R[rn], n = __builtin_popcount(list), a, end;
	bool empty = !list, has_pc, first = true;
	int mode = g.mode;

	if (empty) {
		list = 0x8000;
		n = 16;
	}
	has_pc = list & 0x8000;
	end = up ? base + 4 * n : base - 4 * n;
	a = up ? base : end;
	if (pre == up)
		a += 4;
	g.left -= __builtin_popcount(list) + 1;

	if (user && !(load && has_pc))
		set_mode(MODE_USR);
	if (load && wback)
		R[rn] = end;	/* a loaded base wins */
	for (int i = 0; i < 16; i++) {
		if (!(list >> i & 1))
			continue;
		if (load) {
			u32 v = rd32(a);

			if (i == 15) {
				if (user)
					cpu_set_cpsr(g.spsr[bank_of(mode)]);
				cpu_jump(v);
			} else {
				R[i] = v;
			}
		} else {
			wr32(a, i == 15 ? R[15] + (g.thumb ? 2 : 4) : R[i]);
			if (first && wback)
				R[rn] = end;	/* a stored base is old only if first */
		}
		first = false;
		a += 4;
	}
	if (user && !(load && has_pc))
		set_mode(mode);
}

/* ---- ARM ---- */

static void arm_alu(u32 op)
{
	u32 rd = op >> 12 & 15, rn = op >> 16 & 15, code = op >> 21 & 15, a, b, r = 0;
	bool s = op >> 20 & 1, write = true;
	u8 c = g.c, v = g.v, oldc = g.c, n = g.n, z = g.z;

	if (op >> 25 & 1) {
		u32 rot = (op >> 8 & 15) * 2;

		a = R[rn];
		b = op & 0xff;
		if (rot) {
			b = b >> rot | b << (32 - rot);
			c = SIGN(b);
		}
	} else if (op >> 4 & 1) {
		R[15] += 4;	/* the extra cycle shows */
		a = R[rn];
		b = shift_reg(op >> 5 & 3, R[op & 15], R[op >> 8 & 15] & 0xff, &c);
		g.left--;
	} else {
		a = R[rn];
		b = shift_imm(op >> 5 & 3, R[op & 15], op >> 7 & 31, &c);
	}

	switch (code) {
	case 0x0: r = nz(a & b); g.c = c; break;
	case 0x1: r = nz(a ^ b); g.c = c; break;
	case 0x2: r = subs(a, b, 1); break;
	case 0x3: r = subs(b, a, 1); break;
	case 0x4: r = adds(a, b, 0); break;
	case 0x5: r = adds(a, b, oldc); break;
	case 0x6: r = subs(a, b, oldc); break;
	case 0x7: r = subs(b, a, oldc); break;
	case 0x8: nz(a & b); g.c = c; write = false; break;
	case 0x9: nz(a ^ b); g.c = c; write = false; break;
	case 0xa: subs(a, b, 1); write = false; break;
	case 0xb: adds(a, b, 0); write = false; break;
	case 0xc: r = nz(a | b); g.c = c; break;
	case 0xd: r = nz(b); g.c = c; break;
	case 0xe: r = nz(a & ~b); g.c = c; break;
	case 0xf: r = nz(~b); g.c = c; break;
	}
	if (!s) {
		g.n = n;
		g.z = z;
		g.c = oldc;
		g.v = v;
	}
	if (rd == 15 && s)
		cpu_set_cpsr(g.spsr[bank_of(g.mode)]);
	if (!write)
		return;
	if (rd == 15)
		cpu_jump(r);
	else
		R[rd] = r;
}

u32 cpu_mrs(u32 op)
{
	if (op >> 22 & 1)
		return g.spsr[bank_of(g.mode)];
	flags_hook();
	return cpu_cpsr();
}

static void arm_psr(u32 op)
{
	u32 v;

	if (!(op >> 21 & 1)) {
		R[op >> 12 & 15] = cpu_mrs(op);
		return;
	}
	if (op >> 25 & 1) {
		u32 rot = (op >> 8 & 15) * 2;

		v = op & 0xff;
		if (rot)
			v = v >> rot | v << (32 - rot);
	} else {
		v = R[op & 15];
	}
	cpu_msr(op, v);
}

void cpu_msr(u32 op, u32 v)
{
	u32 mask = 0, old;

	if (op >> 19 & 1)
		mask |= 0xf0000000;
	if ((op >> 16 & 1) && g.mode != MODE_USR)
		mask |= 0xff;
	if (op >> 22 & 1) {
		u32 *p = &g.spsr[bank_of(g.mode)];

		*p = (*p & ~mask) | (v & mask);
		return;
	}
	mask &= ~0x20u;
	old = cpu_cpsr();
	cpu_set_cpsr((old & ~mask) | (v & mask));
}

static void arm_multiply(u32 op)
{
	u32 rd = op >> 16 & 15, rn = op >> 12 & 15, m = R[op & 15], s = R[op >> 8 & 15];
	bool acc = op >> 21 & 1, set = op >> 20 & 1;

	g.left -= 2;
	if (op >> 23 & 1) {
		u64 r = op >> 22 & 1 ? (u64)((s64)(s32)m * (s32)s) : (u64)m * s;

		g.left--;
		if (acc)
			r += (u64)R[rd] << 32 | R[rn];
		R[rn] = r;
		R[rd] = r >> 32;
		if (set) {
			g.n = r >> 63;
			g.z = !r;
		}
		return;
	}
	R[rd] = m * s + (acc ? R[rn] : 0);
	if (set)
		nz(R[rd]);
}

static void arm_swap(u32 op)
{
	u32 a = R[op >> 16 & 15], m = R[op & 15], v;

	g.left -= 3;
	if (op >> 22 & 1) {
		v = rd8(a);
		wr8(a, m);
	} else {
		v = load32(a);
		wr32(a, m);
	}
	R[op >> 12 & 15] = v;
}

/* Where a single transfer goes, and what the base becomes */
static u32 transfer(u32 op, u32 off, u32 *wback)
{
	u32 base = R[op >> 16 & 15], a = op >> 23 & 1 ? base + off : base - off;
	bool pre = op >> 24 & 1;

	*wback = a;
	return pre ? a : base;
}

static bool writes_back(u32 op) { return !(op >> 24 & 1) || (op >> 21 & 1); }

static void loaded(u32 rd, u32 v)
{
	if (rd == 15)
		cpu_jump(v);
	else
		R[rd] = v;
}

static void arm_half(u32 op)
{
	u32 off = op >> 22 & 1 ? (op >> 4 & 0xf0) | (op & 15) : R[op & 15];
	u32 rd = op >> 12 & 15, rn = op >> 16 & 15, wb, v = 0, a = transfer(op, off, &wb);
	bool load = op >> 20 & 1;

	g.left -= load ? 2 : 1;
	if (load) {
		switch (op >> 5 & 3) {
		case 1: v = load16(a); break;
		case 2: v = (s8)rd8(a); break;
		case 3: v = load16s(a); break;
		}
	} else {
		wr16(a, rd == 15 ? R[15] + 4 : R[rd]);
	}
	if (writes_back(op))
		R[rn] = wb;
	if (load)
		loaded(rd, v);
}

static void arm_single(u32 op)
{
	u8 c = g.c;
	u32 off = op >> 25 & 1 ? shift_imm(op >> 5 & 3, R[op & 15], op >> 7 & 31, &c) : op & 0xfff;
	u32 rd = op >> 12 & 15, rn = op >> 16 & 15, wb, v = 0, a = transfer(op, off, &wb);
	bool load = op >> 20 & 1, byte = op >> 22 & 1;

	g.left -= load ? 2 : 1;
	if (load) {
		v = byte ? rd8(a) : load32(a);
	} else {
		v = rd == 15 ? R[15] + 4 : R[rd];
		if (byte)
			wr8(a, v);
		else
			wr32(a, v);
	}
	if (writes_back(op))
		R[rn] = wb;
	if (load)
		loaded(rd, v);
}

static void undefined(void) { enter(MODE_UND, g.pc, 0x04); }

bool cpu_passed;

static void arm_step(void)
{
	u32 at = g.pc, op = fetch32(at);

	g.left -= g.cost_s[0][at >> 24 & 15];
	R[15] = at + 8;
	g.pc = at + 4;
	if (at < 0x4000)
		g.bios_bus = fetch32(at + 8);
	if (op >> 28 != 14 && !cond(op >> 28) && !cpu_passed)
		return;

	switch (op >> 25 & 7) {
	case 0:
		if ((op & 0x0ffffff0) == 0x012fff10) {
			exchange(R[op & 15]);
		} else if ((op & 0x90) == 0x90) {
			if (op & 0x60)
				arm_half(op);
			else if (op >> 24 & 1)
				arm_swap(op);
			else
				arm_multiply(op);
		} else if ((op & 0x01900000) == 0x01000000) {
			arm_psr(op);
		} else {
			arm_alu(op);
		}
		break;
	case 1:
		if ((op & 0x01900000) == 0x01000000)
			arm_psr(op);
		else
			arm_alu(op);
		break;
	case 3:
		if (op & 0x10) {
			undefined();
			break;
		}
		/* fallthrough */
	case 2:
		arm_single(op);
		break;
	case 4:
		multiple(op >> 16 & 15, op & 0xffff, op >> 20 & 1, op >> 23 & 1, op >> 24 & 1,
			 op >> 21 & 1, op >> 22 & 1);
		break;
	case 5:
		if (op >> 24 & 1)
			R[14] = at + 4;
		branch(at + 8 + ((s32)(op << 8) >> 6), at);
		break;
	case 6:
		undefined();
		break;
	case 7:
		if (op >> 24 & 1) {
			bios_swi(op >> 16 & 0xff, at);
			g.edge = 1;
		} else {
			undefined();
		}
		break;
	}
}

/* ---- Thumb ---- */

static void thumb_alu(u32 op)
{
	u32 rd = op & 7, s = R[op >> 3 & 7], d = R[rd];

	switch (op >> 6 & 15) {
	case 0x0: R[rd] = nz(d & s); break;
	case 0x1: R[rd] = nz(d ^ s); break;
	case 0x2: g.left--; R[rd] = nz(shift_reg(0, d, s & 0xff, &g.c)); break;
	case 0x3: g.left--; R[rd] = nz(shift_reg(1, d, s & 0xff, &g.c)); break;
	case 0x4: g.left--; R[rd] = nz(shift_reg(2, d, s & 0xff, &g.c)); break;
	case 0x5: R[rd] = adds(d, s, g.c); break;
	case 0x6: R[rd] = subs(d, s, g.c); break;
	case 0x7: g.left--; R[rd] = nz(shift_reg(3, d, s & 0xff, &g.c)); break;
	case 0x8: nz(d & s); break;
	case 0x9: R[rd] = subs(0, s, 1); break;
	case 0xa: subs(d, s, 1); break;
	case 0xb: adds(d, s, 0); break;
	case 0xc: R[rd] = nz(d | s); break;
	case 0xd: g.left -= 2; R[rd] = nz(d * s); break;
	case 0xe: R[rd] = nz(d & ~s); break;
	case 0xf: R[rd] = nz(~s); break;
	}
}

static void thumb_high(u32 op)
{
	u32 rd = (op & 7) | (op >> 4 & 8), s = R[op >> 3 & 15];

	switch (op >> 8 & 3) {
	case 0: loaded(rd, R[rd] + s); break;
	case 1: subs(R[rd], s, 1); break;
	case 2: loaded(rd, s); break;
	case 3: exchange(s); break;
	}
}

static void thumb_step(void)
{
	u32 at = g.pc, op = fetch16(at), rd = op & 7, rb = op >> 3 & 7, a;

	g.left -= g.cost_s[1][at >> 24 & 15];
	R[15] = at + 4;
	g.pc = at + 2;

	switch (op >> 11) {
	case 0x00: case 0x01: case 0x02:
		R[rd] = nz(shift_imm(op >> 11, R[rb], op >> 6 & 31, &g.c));
		break;
	case 0x03:
		a = op >> 10 & 1 ? op >> 6 & 7 : R[op >> 6 & 7];
		R[rd] = op >> 9 & 1 ? subs(R[rb], a, 1) : adds(R[rb], a, 0);
		break;
	case 0x04: R[op >> 8 & 7] = nz(op & 0xff); break;
	case 0x05: subs(R[op >> 8 & 7], op & 0xff, 1); break;
	case 0x06: R[op >> 8 & 7] = adds(R[op >> 8 & 7], op & 0xff, 0); break;
	case 0x07: R[op >> 8 & 7] = subs(R[op >> 8 & 7], op & 0xff, 1); break;
	case 0x08:
		if (op >> 10 & 1)
			thumb_high(op);
		else
			thumb_alu(op);
		break;
	case 0x09:
		g.left -= 2;
		R[op >> 8 & 7] = rd32((R[15] & ~2u) + (op & 0xff) * 4);
		break;
	case 0x0a: case 0x0b:
		a = R[rb] + R[op >> 6 & 7];
		g.left -= op >> 9 & 7 && (op >> 9 & 7) != 1 && (op >> 9 & 7) != 2 ? 2 : 1;
		switch (op >> 9 & 7) {
		case 0: wr32(a, R[rd]); break;
		case 1: wr16(a, R[rd]); break;
		case 2: wr8(a, R[rd]); break;
		case 3: R[rd] = (s8)rd8(a); break;
		case 4: R[rd] = load32(a); break;
		case 5: R[rd] = load16(a); break;
		case 6: R[rd] = rd8(a); break;
		case 7: R[rd] = load16s(a); break;
		}
		break;
	case 0x0c: g.left--; wr32(R[rb] + (op >> 6 & 31) * 4, R[rd]); break;
	case 0x0d: g.left -= 2; R[rd] = load32(R[rb] + (op >> 6 & 31) * 4); break;
	case 0x0e: g.left--; wr8(R[rb] + (op >> 6 & 31), R[rd]); break;
	case 0x0f: g.left -= 2; R[rd] = rd8(R[rb] + (op >> 6 & 31)); break;
	case 0x10: g.left--; wr16(R[rb] + (op >> 6 & 31) * 2, R[rd]); break;
	case 0x11: g.left -= 2; R[rd] = load16(R[rb] + (op >> 6 & 31) * 2); break;
	case 0x12: g.left--; wr32(R[13] + (op & 0xff) * 4, R[op >> 8 & 7]); break;
	case 0x13: g.left -= 2; R[op >> 8 & 7] = load32(R[13] + (op & 0xff) * 4); break;
	case 0x14: R[op >> 8 & 7] = (R[15] & ~2u) + (op & 0xff) * 4; break;
	case 0x15: R[op >> 8 & 7] = R[13] + (op & 0xff) * 4; break;
	case 0x16:
		if ((op & 0xff00) == 0xb000)
			R[13] += op & 0x80 ? -(op & 0x7f) * 4 : (op & 0x7f) * 4;
		else if ((op & 0xfe00) == 0xb400)
			multiple(13, (op & 0xff) | (op >> 8 & 1) << 14, false, false, true, true, false);
		else
			undefined();
		break;
	case 0x17:
		if ((op & 0xfe00) == 0xbc00)
			multiple(13, (op & 0xff) | (op >> 8 & 1) << 15, true, true, false, true, false);
		else
			undefined();
		break;
	case 0x18: multiple(op >> 8 & 7, op & 0xff, false, true, false, true, false); break;
	case 0x19: multiple(op >> 8 & 7, op & 0xff, true, true, false, true, false); break;
	case 0x1a: case 0x1b:
		if ((op >> 8 & 15) == 15) {
			bios_swi(op & 0xff, at);
			g.edge = 1;
		} else if ((op >> 8 & 15) == 14) {
			undefined();
		} else if (cond(op >> 8 & 15)) {
			branch(R[15] + (s8)op * 2, at);
		}
		break;
	case 0x1c: branch(R[15] + ((s32)(op << 21) >> 20), at); break;
	case 0x1e: R[14] = R[15] + ((s32)(op << 21) >> 9); break;
	case 0x1f:
		a = R[14] + (op & 0x7ff) * 2;
		R[14] = (at + 2) | 1;
		branch(a & ~1u, at);
		break;
	default:
		undefined();
	}
}

#ifdef STEP_HOOK
void step_hook(void);	/* pc/stats.c, pc/jitcheck.c */
#else
#define step_hook() ((void)0)
#endif

/* What bios_init() put at 0x18 and 0x138, for games that take an interrupt every other line */
bool cpu_bios_irq(void)
{
	static const u8 order[] = { 0, 1, 2, 3, 12, 14 };
	u32 s = g.cost_s[0][0], a;

	if (g.thumb || g.mode != MODE_IRQ || (g.pc != 0x18 && g.pc != 0x138))
		return false;
	a = R[13];
	if (g.pc == 0x18) {
		a -= 24;
		for (int i = 0; i < 6; i++)
			wr32(a + 4 * i, R[order[i]]);
		R[13] = a;
		R[0] = 0x04000000;
		R[14] = 0x138;
		R[15] = 0x13c;
		g.bios_bus = g.bios[0x13c / 4];
		g.left -= 5 * s + g.cost_n[0][0] + s + 7 + 2;
		cpu_jump(rd32(0x03007ffc));
		return true;
	}
	R[15] = 0x140;
	for (int i = 0; i < 6; i++)
		R[order[i]] = rd32(a + 4 * i);
	R[13] = a + 24;
	R[15] = 0x144;
	g.bios_bus = g.bios[0x144 / 4];
	g.left -= 2 * s + 7;
	a = R[14] - 4;
	cpu_set_cpsr(g.spsr[bank_of(MODE_IRQ)]);
	cpu_jump(a);
	return true;
}

void cpu_step(void)
{
	step_hook();
	g.edge = 0;
	if (g.thumb)
		thumb_step();
	else
		arm_step();
}

void (*cpu_exec)(void) = cpu_run;

void cpu_run(void)
{
	do
		cpu_step();
	while (!g.edge || !cpu_due());
}
