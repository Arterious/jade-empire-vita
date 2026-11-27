#ifndef JE_DC_INSN_H
#define JE_DC_INSN_H

/* Instruction encodings for directcall.c (also built on the PC by
 * tools/dctest, which checks them against the game library). */

#include <stdint.h>

static inline uint32_t arm_imm(uint32_t imm12) {
	uint32_t rot = ((imm12 >> 8) & 0xf) * 2, v = imm12 & 0xff;
	return rot ? (v >> rot) | (v << (32 - rot)) : v;
}

/* The GOT slot the 12-byte PLT stub at p jumps through, or 0. */
static inline uint32_t plt_stub_slot(uint32_t p) {
	const uint32_t *w = (const uint32_t *)p;
	if ((w[0] & 0xfffff000) != 0xe28fc000 || (w[1] & 0xfffff000) != 0xe28cc000 ||
	    (w[2] & 0xfffff000) != 0xe5bcf000)
		return 0;
	return p + 8 + arm_imm(w[0] & 0xfff) + arm_imm(w[1] & 0xfff) + (w[2] & 0xfff);
}

/* Thumb BL/BLX (immediate): the offset (S:I1:I2:imm10:imm11:0, which for
 * BLX with H = 0 is S:I1:I2:imm10H:imm10L:00). */
static inline int32_t thumb_call_offset(uint32_t hw1, uint32_t hw2) {
	uint32_t s = (hw1 >> 10) & 1, j1 = (hw2 >> 13) & 1, j2 = (hw2 >> 11) & 1;
	uint32_t i1 = (j1 ^ s) ^ 1, i2 = (j2 ^ s) ^ 1;
	uint32_t imm = (s << 24) | (i1 << 23) | (i2 << 22) | ((hw1 & 0x3ff) << 12) | ((hw2 & 0x7ff) << 1);
	return (int32_t)(imm << 7) >> 7;
}

/* A Thumb call at `site` to `target` (bit 0 set: Thumb, BL; clear: ARM,
 * BLX). 0 when out of range. */
static inline int thumb_call_encode(uint32_t site, uint32_t target, uint32_t *out) {
	int blx = (target & 1) == 0;
	uint32_t pc = site + 4;
	int32_t off;
	if (blx) {
		if (target & 3)
			return 0;
		off = (int32_t)(target - (pc & ~3u));
	} else {
		off = (int32_t)((target & ~1u) - pc);
	}
	if (off < -(1 << 24) || off >= (1 << 24))
		return 0;
	uint32_t u = (uint32_t)off;
	uint32_t s = (u >> 24) & 1, i1 = (u >> 23) & 1, i2 = (u >> 22) & 1;
	uint32_t j1 = (i1 ^ 1) ^ s, j2 = (i2 ^ 1) ^ s;
	uint32_t hw1 = 0xf000 | (s << 10) | ((u >> 12) & 0x3ff);
	uint32_t hw2 = (blx ? 0xc000u : 0xd000u) | (j1 << 13) | (j2 << 11) | ((u >> 1) & 0x7ff);
	if (blx)
		hw2 &= ~1u;
	*out = hw1 | (hw2 << 16);
	return 1;
}

/* An ARM call at `site` with the condition of the BL there (w). */
static inline int arm_call_encode(uint32_t site, uint32_t w, uint32_t target, uint32_t *out) {
	int32_t off;
	if (target & 1) {
		/* BLX (immediate) has no condition */
		if ((w >> 28) != 0xe)
			return 0;
		off = (int32_t)((target & ~1u) - (site + 8));
		if (off < -(1 << 25) || off >= (1 << 25))
			return 0;
		*out = 0xfa000000u | (((uint32_t)off >> 1) & 1) << 24 | (((uint32_t)off >> 2) & 0xffffff);
	} else {
		off = (int32_t)(target - (site + 8));
		if ((target & 3) || off < -(1 << 25) || off >= (1 << 25))
			return 0;
		*out = (w & 0xf0000000u) | 0x0b000000u | (((uint32_t)off >> 2) & 0xffffff);
	}
	return 1;
}

/* The original call at `site` (to the slot's stub), for putting it back. */
static inline int original_call(uint32_t site, uint32_t stub, int thumb, uint32_t *out) {
	if (thumb)
		return thumb_call_encode(site, stub, out);     /* stub is ARM: BLX */
	/* a BL with its condition; only unconditional BLs became BLX */
	uint32_t w = *(const uint32_t *)site;
	uint32_t cond = (w >> 28) == 0xf ? 0xe0000000u : (w & 0xf0000000u);
	return arm_call_encode(site, cond | 0x0b000000u, stub, out);
}

#endif
