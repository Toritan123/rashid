/*
 * Rashid - run Intel (x86_64) macOS applications on Apple Silicon
 * Copyright 2026 Toritan123
 *
 * Licensed under the Apache License, Version 2.0 (the "License");
 * you may not use this file except in compliance with the License.
 * You may obtain a copy of the License at
 *
 *     http://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS,
 * WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 * See the License for the specific language governing permissions and
 * limitations under the License.
 */
// rashid - AArch64 instruction encoding
//
// Just enough of the encoding to write the block compiler, kept separate so
// it can be checked against the assembler rather than trusted. Every encoder
// here has a case in tests/emit_test.c that assembles the same instruction
// with clang and compares the bytes.
#ifndef RASHID_EMIT_H
#define RASHID_EMIT_H

#include <stdbool.h>
#include <stdint.h>

enum { A64_X0 = 0, A64_X1, A64_X2, A64_X3, A64_X4, A64_X5, A64_X6, A64_X7,
       A64_X8, A64_X9, A64_X10, A64_X11, A64_X12, A64_X13, A64_X14, A64_X15,
       A64_X16, A64_X17, A64_X18, A64_X19, A64_X20, A64_X21, A64_X22, A64_X23,
       A64_X24, A64_X25, A64_X26, A64_X27, A64_X28, A64_X29, A64_X30,
       A64_SP = 31, A64_ZR = 31 };

// ldr/str Xt, [Xn, #off]   off must be a multiple of 8, 0..32760
static inline uint32_t a64_ldr(int t, int n, uint32_t off) {
    return 0xF9400000u | ((off / 8) << 10) | ((uint32_t)n << 5) | (uint32_t)t;
}
static inline uint32_t a64_str(int t, int n, uint32_t off) {
    return 0xF9000000u | ((off / 8) << 10) | ((uint32_t)n << 5) | (uint32_t)t;
}

// str Xt, [sp, #-16]!   and   ldr Xt, [sp], #16
static inline uint32_t a64_push(int t) {
    return 0xF8000C00u | ((0x1F0u & 0x1FF) << 12) | (31u << 5) | (uint32_t)t;
}
static inline uint32_t a64_pop(int t) {
    return 0xF8400400u | ((16u & 0x1FF) << 12) | (31u << 5) | (uint32_t)t;
}

// movz/movk Xd, #imm16, lsl #(16*hw)
static inline uint32_t a64_movz(int d, uint16_t imm, int hw) {
    return 0xD2800000u | ((uint32_t)hw << 21) | ((uint32_t)imm << 5) | (uint32_t)d;
}
static inline uint32_t a64_movk(int d, uint16_t imm, int hw) {
    return 0xF2800000u | ((uint32_t)hw << 21) | ((uint32_t)imm << 5) | (uint32_t)d;
}

// mov Xd, Xm  (orr Xd, xzr, Xm)
static inline uint32_t a64_mov(int d, int m) {
    return 0xAA0003E0u | ((uint32_t)m << 16) | (uint32_t)d;
}

// Three-register arithmetic, 64-bit.
static inline uint32_t a64_add(int d, int n, int m) {
    return 0x8B000000u | ((uint32_t)m << 16) | ((uint32_t)n << 5) | (uint32_t)d;
}
static inline uint32_t a64_sub(int d, int n, int m) {
    return 0xCB000000u | ((uint32_t)m << 16) | ((uint32_t)n << 5) | (uint32_t)d;
}
static inline uint32_t a64_and(int d, int n, int m) {
    return 0x8A000000u | ((uint32_t)m << 16) | ((uint32_t)n << 5) | (uint32_t)d;
}
static inline uint32_t a64_orr(int d, int n, int m) {
    return 0xAA000000u | ((uint32_t)m << 16) | ((uint32_t)n << 5) | (uint32_t)d;
}
static inline uint32_t a64_eor(int d, int n, int m) {
    return 0xCA000000u | ((uint32_t)m << 16) | ((uint32_t)n << 5) | (uint32_t)d;
}

// The same operations on 32-bit registers, which is the whole reason they
// are here: a W-register result is zero-extended into the X register, which
// is exactly what a 32-bit x86 operation does to the upper half.
static inline uint32_t a64_add_w(int d, int n, int m) {
    return 0x0B000000u | ((uint32_t)m << 16) | ((uint32_t)n << 5) | (uint32_t)d;
}
static inline uint32_t a64_sub_w(int d, int n, int m) {
    return 0x4B000000u | ((uint32_t)m << 16) | ((uint32_t)n << 5) | (uint32_t)d;
}
static inline uint32_t a64_and_w(int d, int n, int m) {
    return 0x0A000000u | ((uint32_t)m << 16) | ((uint32_t)n << 5) | (uint32_t)d;
}
static inline uint32_t a64_orr_w(int d, int n, int m) {
    return 0x2A000000u | ((uint32_t)m << 16) | ((uint32_t)n << 5) | (uint32_t)d;
}
static inline uint32_t a64_eor_w(int d, int n, int m) {
    return 0x4A000000u | ((uint32_t)m << 16) | ((uint32_t)n << 5) | (uint32_t)d;
}
static inline uint32_t a64_mov_w(int d, int m) {
    return 0x2A0003E0u | ((uint32_t)m << 16) | (uint32_t)d;
}

// add Xd, Xn, #imm12
static inline uint32_t a64_add_imm(int d, int n, uint32_t imm) {
    return 0x91000000u | (imm << 10) | ((uint32_t)n << 5) | (uint32_t)d;
}
static inline uint32_t a64_sub_imm(int d, int n, uint32_t imm) {
    return 0xD1000000u | (imm << 10) | ((uint32_t)n << 5) | (uint32_t)d;
}

// add Xd, Xn, Xm, lsl #shift   - an index register times its scale
static inline uint32_t a64_add_shift(int d, int n, int m, int shift) {
    return 0x8B000000u | ((uint32_t)m << 16) | ((uint32_t)shift << 10) |
           ((uint32_t)n << 5) | (uint32_t)d;
}

// mul Xd, Xn, Xm  (madd with the zero register)
static inline uint32_t a64_mul(int d, int n, int m) {
    return 0x9B007C00u | ((uint32_t)m << 16) | ((uint32_t)n << 5) | (uint32_t)d;
}
static inline uint32_t a64_mul_w(int d, int n, int m) {
    return 0x1B007C00u | ((uint32_t)m << 16) | ((uint32_t)n << 5) | (uint32_t)d;
}

// ldrh / strh Wt, [Xn, #off]   (off a multiple of 2)
static inline uint32_t a64_ldrh(int t, int n, uint32_t off) {
    return 0x79400000u | ((off / 2) << 10) | ((uint32_t)n << 5) | (uint32_t)t;
}
static inline uint32_t a64_strh(int t, int n, uint32_t off) {
    return 0x79000000u | ((off / 2) << 10) | ((uint32_t)n << 5) | (uint32_t)t;
}

// nop - the placeholder a chained exit starts as
#define A64_NOP 0xD503201Fu

// b <pc + 4*imm26>
static inline uint32_t a64_b(int32_t imm26) {
    return 0x14000000u | ((uint32_t)imm26 & 0x3FFFFFFu);
}

// ldrb Wt, [Xn, #off]
static inline uint32_t a64_ldrb(int t, int n, uint32_t off) {
    return 0x39400000u | (off << 10) | ((uint32_t)n << 5) | (uint32_t)t;
}

// strb Wt, [Xn, #off]
static inline uint32_t a64_strb(int t, int n, uint32_t off) {
    return 0x39000000u | (off << 10) | ((uint32_t)n << 5) | (uint32_t)t;
}

// Bitfield moves, for the 8-bit register file: ah..bh live at bits 8..15 of
// another register, and a byte write leaves the rest of its register alone.
// ubfx Xd, Xn, #lsb, #width   and   bfi Xd, Xn, #lsb, #width
static inline uint32_t a64_ubfx(int d, int n, int lsb, int width) {
    return 0xD3400000u | ((uint32_t)lsb << 16) | ((uint32_t)(lsb + width - 1) << 10) |
           ((uint32_t)n << 5) | (uint32_t)d;
}
static inline uint32_t a64_bfi(int d, int n, int lsb, int width) {
    return 0xB3400000u | ((uint32_t)((64 - lsb) & 63) << 16) |
           ((uint32_t)(width - 1) << 10) | ((uint32_t)n << 5) | (uint32_t)d;
}

// Shifts by a constant, as the bitfield moves they are aliases of.
//   lsl/lsr/asr Xd|Wd, Xn|Wn, #s     (0 < s < width)
static inline uint32_t a64_lsl_imm(int d, int n, int s, bool w) {
    int bits = w ? 32 : 64;
    return (w ? 0x53000000u : 0xD3400000u) | ((uint32_t)((bits - s) % bits) << 16) |
           ((uint32_t)(bits - 1 - s) << 10) | ((uint32_t)n << 5) | (uint32_t)d;
}
static inline uint32_t a64_lsr_imm(int d, int n, int s, bool w) {
    return (w ? 0x53007C00u : 0xD340FC00u) | ((uint32_t)s << 16) | ((uint32_t)n << 5) | (uint32_t)d;
}
static inline uint32_t a64_asr_imm(int d, int n, int s, bool w) {
    return (w ? 0x13007C00u : 0x9340FC00u) | ((uint32_t)s << 16) | ((uint32_t)n << 5) | (uint32_t)d;
}

// Sign extension, in both destination widths, for movsx.
static inline uint32_t a64_sxt(int d, int n, int bits) {      // Xd <- sign(Wn)
    return 0x93400000u | ((uint32_t)(bits - 1) << 10) | ((uint32_t)n << 5) | (uint32_t)d;
}
static inline uint32_t a64_sxt_w(int d, int n, int bits) {    // Wd <- sign(Wn)
    return 0x13000000u | ((uint32_t)(bits - 1) << 10) | ((uint32_t)n << 5) | (uint32_t)d;
}

// cbz Wt, <pc + 4*imm19>   - imm19 is patched once the target is known
static inline uint32_t a64_cbz_w(int t, int32_t imm19) {
    return 0x34000000u | (((uint32_t)imm19 & 0x7FFFF) << 5) | (uint32_t)t;
}

// cmp Xn, #0
static inline uint32_t a64_cmp0(int n) {
    return 0xF100001Fu | ((uint32_t)n << 5);
}

// csel Xd, Xn, Xm, <cond>
enum { A64_EQ = 0, A64_NE = 1 };
static inline uint32_t a64_csel(int d, int n, int m, int cond) {
    return 0x9A800000u | ((uint32_t)m << 16) | ((uint32_t)cond << 12) |
           ((uint32_t)n << 5) | (uint32_t)d;
}

// bic Xd, Xn, Xm   (Xn AND NOT Xm)
static inline uint32_t a64_bic(int d, int n, int m) {
    return 0x8A200000u | ((uint32_t)m << 16) | ((uint32_t)n << 5) | (uint32_t)d;
}

// csetm Xd/Wd, cond: all ones if cond holds, else zero (csinv with the
// inverted condition)
static inline uint32_t a64_csetm(int d, int cond) {
    return 0xDA9F03E0u | ((uint32_t)(cond ^ 1) << 12) | (uint32_t)d;
}
static inline uint32_t a64_csetm_w(int d, int cond) {
    return 0x5A9F03E0u | ((uint32_t)(cond ^ 1) << 12) | (uint32_t)d;
}

// Flag-setting forms with the result discarded: cmn, cmp and tst.
//   adds/subs/ands  zr, Xn|Wn, Xm|Wm
static inline uint32_t a64_adds_zr(int n, int m, bool w) {
    return (w ? 0x2B00001Fu : 0xAB00001Fu) | ((uint32_t)m << 16) | ((uint32_t)n << 5);
}
static inline uint32_t a64_subs_zr(int n, int m, bool w) {
    return (w ? 0x6B00001Fu : 0xEB00001Fu) | ((uint32_t)m << 16) | ((uint32_t)n << 5);
}
static inline uint32_t a64_ands_zr(int n, int m, bool w) {
    return (w ? 0x6A00001Fu : 0xEA00001Fu) | ((uint32_t)m << 16) | ((uint32_t)n << 5);
}

// orr Xd, Xn, Xm, lsl #sh   and   eor Xd, Xn, Xm, lsr #sh
static inline uint32_t a64_orr_lsl(int d, int n, int m, int sh) {
    return 0xAA000000u | ((uint32_t)m << 16) | ((uint32_t)sh << 10) | ((uint32_t)n << 5) | (uint32_t)d;
}
static inline uint32_t a64_eor_lsr(int d, int n, int m, int sh) {
    return 0xCA400000u | ((uint32_t)m << 16) | ((uint32_t)sh << 10) | ((uint32_t)n << 5) | (uint32_t)d;
}

// eor Xd, Xn, #(1 << k) - a single-bit logical immediate is a one rotated
// right by 64 - k
static inline uint32_t a64_eor_bit(int d, int n, int k) {
    return 0xD2400000u | ((uint32_t)((64 - k) & 63) << 16) | ((uint32_t)n << 5) | (uint32_t)d;
}

enum { A64_CS = 2, A64_CC = 3 };

// cset Xd, cond: 1 if cond holds, else zero (csinc with the inverted condition)
static inline uint32_t a64_cset(int d, int cond) {
    return 0x9A9F07E0u | ((uint32_t)(cond ^ 1) << 12) | (uint32_t)d;
}

// --- floating point -----------------------------------------------------

// ldr / str Qt, [Xn, #off]   (off a multiple of 16) - whole XMM registers
static inline uint32_t a64_ldr_q(int t, int n, uint32_t off) {
    return 0x3DC00000u | ((off / 16) << 10) | ((uint32_t)n << 5) | (uint32_t)t;
}
static inline uint32_t a64_str_q(int t, int n, uint32_t off) {
    return 0x3D800000u | ((off / 16) << 10) | ((uint32_t)n << 5) | (uint32_t)t;
}

// and / bic / orr / eor  Vd.16b, Vn.16b, Vm.16b
enum { VOP_AND = 0x4E201C00, VOP_BIC = 0x4E601C00, VOP_ORR = 0x4EA01C00, VOP_EOR = 0x6E201C00 };
static inline uint32_t a64_vop(int op, int d, int n, int m) {
    return (uint32_t)op | ((uint32_t)m << 16) | ((uint32_t)n << 5) | (uint32_t)d;
}
// The same on the low 64 bits only (Vd.8b), which is a scalar double's lane.
static inline uint32_t a64_vop8(int op, int d, int n, int m) {
    return a64_vop(op, d, n, m) & ~0x40000000u;
}

// str Dt, [sp, #-16]!   and   ldr Dt, [sp], #16 - one register kept across
// a call, with sp staying 16-aligned
static inline uint32_t a64_push_d(int t) { return 0xFC1F0FE0u | (uint32_t)t; }
static inline uint32_t a64_pop_d(int t)  { return 0xFC4107E0u | (uint32_t)t; }

// fmov Dd, Dn   and   fmov Sd, Sn
static inline uint32_t a64_fmov_dd(int d, int n) { return 0x1E604000u | ((uint32_t)n << 5) | (uint32_t)d; }
static inline uint32_t a64_fmov_ss(int d, int n) { return 0x1E204000u | ((uint32_t)n << 5) | (uint32_t)d; }

// mov Vd.s[0], Vn.s[0] - a single's lane replaced, the rest of Vd kept
static inline uint32_t a64_ins_s0(int d, int n) { return 0x6E040400u | ((uint32_t)n << 5) | (uint32_t)d; }
// Guest XMM lanes live in rsd_cpu, so these load and store them directly.

// ldr/str Dt, [Xn, #off]   (off multiple of 8)   and   St / Wt (multiple of 4)
static inline uint32_t a64_ldr_d(int t, int n, uint32_t off) {
    return 0xFD400000u | ((off / 8) << 10) | ((uint32_t)n << 5) | (uint32_t)t;
}
static inline uint32_t a64_str_d(int t, int n, uint32_t off) {
    return 0xFD000000u | ((off / 8) << 10) | ((uint32_t)n << 5) | (uint32_t)t;
}
static inline uint32_t a64_ldr_s(int t, int n, uint32_t off) {
    return 0xBD400000u | ((off / 4) << 10) | ((uint32_t)n << 5) | (uint32_t)t;
}
static inline uint32_t a64_str_s(int t, int n, uint32_t off) {
    return 0xBD000000u | ((off / 4) << 10) | ((uint32_t)n << 5) | (uint32_t)t;
}
static inline uint32_t a64_ldr_w(int t, int n, uint32_t off) {
    return 0xB9400000u | ((off / 4) << 10) | ((uint32_t)n << 5) | (uint32_t)t;
}
static inline uint32_t a64_str_w(int t, int n, uint32_t off) {
    return 0xB9000000u | ((off / 4) << 10) | ((uint32_t)n << 5) | (uint32_t)t;
}

// Two-operand arithmetic, double (d) and single (s).
enum { FOP_MUL = 0x0800, FOP_DIV = 0x1800, FOP_ADD = 0x2800, FOP_SUB = 0x3800 };
static inline uint32_t a64_fop_d(int op, int d, int n, int m) {
    return 0x1E600000u | (uint32_t)op | ((uint32_t)m << 16) | ((uint32_t)n << 5) | (uint32_t)d;
}
static inline uint32_t a64_fop_s(int op, int d, int n, int m) {
    return 0x1E200000u | (uint32_t)op | ((uint32_t)m << 16) | ((uint32_t)n << 5) | (uint32_t)d;
}
static inline uint32_t a64_fsqrt_d(int d, int n) { return 0x1E61C000u | ((uint32_t)n << 5) | (uint32_t)d; }
static inline uint32_t a64_fsqrt_s(int d, int n) { return 0x1E21C000u | ((uint32_t)n << 5) | (uint32_t)d; }

static inline uint32_t a64_fcmp_d(int n, int m) { return 0x1E602000u | ((uint32_t)m << 16) | ((uint32_t)n << 5); }
static inline uint32_t a64_fcmp_s(int n, int m) { return 0x1E202000u | ((uint32_t)m << 16) | ((uint32_t)n << 5); }

enum { A64_MI = 4, A64_PL = 5, A64_VS = 6, A64_VC = 7, A64_HI = 8, A64_LS = 9, A64_GT = 12 };
static inline uint32_t a64_fcsel_d(int d, int n, int m, int cond) {
    return 0x1E600C00u | ((uint32_t)m << 16) | ((uint32_t)cond << 12) | ((uint32_t)n << 5) | (uint32_t)d;
}
static inline uint32_t a64_fcsel_s(int d, int n, int m, int cond) {
    return 0x1E200C00u | ((uint32_t)m << 16) | ((uint32_t)cond << 12) | ((uint32_t)n << 5) | (uint32_t)d;
}

// Bit copies between integer and floating-point registers.
static inline uint32_t a64_fmov_dx(int d, int n) { return 0x9E670000u | ((uint32_t)n << 5) | (uint32_t)d; }
static inline uint32_t a64_fmov_xd(int d, int n) { return 0x9E660000u | ((uint32_t)n << 5) | (uint32_t)d; }
static inline uint32_t a64_fmov_sw(int d, int n) { return 0x1E270000u | ((uint32_t)n << 5) | (uint32_t)d; }
static inline uint32_t a64_fmov_ws(int d, int n) { return 0x1E260000u | ((uint32_t)n << 5) | (uint32_t)d; }

// Signed integer to floating point, and between the two widths.
static inline uint32_t a64_scvtf_dx(int d, int n) { return 0x9E620000u | ((uint32_t)n << 5) | (uint32_t)d; }
static inline uint32_t a64_scvtf_dw(int d, int n) { return 0x1E620000u | ((uint32_t)n << 5) | (uint32_t)d; }
static inline uint32_t a64_scvtf_sx(int d, int n) { return 0x9E220000u | ((uint32_t)n << 5) | (uint32_t)d; }
static inline uint32_t a64_scvtf_sw(int d, int n) { return 0x1E220000u | ((uint32_t)n << 5) | (uint32_t)d; }
static inline uint32_t a64_fcvt_sd(int d, int n)  { return 0x1E624000u | ((uint32_t)n << 5) | (uint32_t)d; } // s <- d
static inline uint32_t a64_fcvt_ds(int d, int n)  { return 0x1E22C000u | ((uint32_t)n << 5) | (uint32_t)d; } // d <- s

// b.<cond> <pc + 4*imm19>
static inline uint32_t a64_bcond(int cond, int32_t imm19) {
    return 0x54000000u | (((uint32_t)imm19 & 0x7FFFF) << 5) | (uint32_t)cond;
}

static inline uint32_t a64_br(int n)  { return 0xD61F0000u | ((uint32_t)n << 5); }
// cbz Xt, <pc + 4*imm19>
static inline uint32_t a64_cbz_x(int t, int32_t imm19) {
    return 0xB4000000u | (((uint32_t)imm19 & 0x7FFFF) << 5) | (uint32_t)t;
}
static inline uint32_t a64_blr(int n) { return 0xD63F0000u | ((uint32_t)n << 5); }
static inline uint32_t a64_ret(void)  { return 0xD65F03C0u; }

#endif
