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
#include "cpu.h"
#include "jit.h"

#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include <errno.h>
#include <math.h>
#include <unistd.h>
#include <sys/mman.h>

#define GUEST_STACK_SIZE (1u << 20)

static const char *rname[16] = {
    "rax","rcx","rdx","rbx","rsp","rbp","rsi","rdi",
    "r8","r9","r10","r11","r12","r13","r14","r15"
};

// ---------------------------------------------------------------- memory
// Guest addresses are offsets into the guest address space, never host
// pointers. Every access is bounds- and permission-checked, so a wild guest
// pointer stops the guest instead of corrupting rashid.

static void memfault(rsd_cpu *c, uint64_t a, const char *what) {
    if (!c->fault) {
        c->fault = what;
        c->fault_rip = c->cur_rip;
        c->fault_addr = a;
        c->fault_has_addr = true;
    }
    c->running = false;
}

// Once imports are thunked, the guest legitimately holds addresses rashid
// never handed out: what malloc returned, objects the frameworks created,
// strings inside a dylib. Those have to be readable and writable, so data
// accesses outside the tracked regions are allowed through to the host MMU
// and only the clearly impossible are refused.
//
// Execution stays strict. The guest must never run off into native arm64
// code, which it would try to decode as x86.
#define RSD_MIN_VALID 0x1000ull                 // the null page
#define RSD_MAX_VALID 0x0001000000000000ull     // beyond any user address

static bool access_ok(const rsd_cpu *c, uint64_t a, uint64_t n, int prot) {
    if (rsd_as_ok(c->as, a, n, prot)) return true;
    if (rsd_as_mapped(c->as, a, n)) return false;   // ours, but not permitted
    // a must be checked against the ceiling before it is subtracted from it:
    // with a above RSD_MAX_VALID the subtraction wraps, the bound becomes
    // enormous, and a wild pointer is waved through to crash the host.
    return a >= RSD_MIN_VALID && a < RSD_MAX_VALID && n <= RSD_MAX_VALID - a;
}

static const char *why(const rsd_cpu *c, uint64_t a, uint64_t n, const char *act) {
    (void)act;
    if (rsd_as_mapped(c->as, a, n)) return "guest memory protection";
    if (a < RSD_MIN_VALID) return "null pointer";
    return "not a usable address";
}

// Record a guest memory write while a compiled block is being checked. Every
// store has to come through here, whatever its width: a 16-byte SSE store that
// bypassed this once let a wrong comparison mask go unnoticed, because the
// register holding it was overwritten before the block ended and the memory
// holding it was never compared.
static void log_write(rsd_cpu *c, uint64_t a, const void *h, uint64_t v, int size) {
    struct rsd_writelog *w = c->wlog;
    if (!w) return;
    if (w->n >= RSD_WLOG_MAX) { w->overflow = true; return; }
    uint64_t old = 0;
    memcpy(&old, h, (size_t)size);
    int span = rsd_as_ok(c->as, a, 16, RSD_PROT_R) ? 16 : size;
    w->e[w->n].span = span;
    memcpy(w->e[w->n].before, h, (size_t)span);
    w->e[w->n].addr = a;  w->e[w->n].size = size;
    w->e[w->n].old = old; w->e[w->n].val = v & (size == 8 ? ~0ull
                                         : ((1ull << (size * 8)) - 1));
    w->n++;
}

static uint64_t ld(rsd_cpu *c, uint64_t a, int size) {
    if (!access_ok(c, a, (uint64_t)size, RSD_PROT_R)) {
        memfault(c, a, why(c, a, (uint64_t)size, "read"));
        return 0;
    }
    const void *h = rsd_g2h(c->as, a);
    switch (size) {
    case 1: return *(const uint8_t  *)h;
    case 2: return *(const uint16_t *)h;
    case 4: return *(const uint32_t *)h;
    default:return *(const uint64_t *)h;
    }
}

static void st(rsd_cpu *c, uint64_t a, uint64_t v, int size) {
    if (!access_ok(c, a, (uint64_t)size, RSD_PROT_W)) {
        memfault(c, a, why(c, a, (uint64_t)size, "write"));
        return;
    }
    void *h = rsd_g2h(c->as, a);
    log_write(c, a, h, v, size);
    switch (size) {
    case 1: *(uint8_t  *)h = (uint8_t)v;  break;
    case 2: *(uint16_t *)h = (uint16_t)v; break;
    case 4: *(uint32_t *)h = (uint32_t)v; break;
    default:*(uint64_t *)h = v;           break;
    }
}

static inline uint64_t trunc_sz(uint64_t v, int size) {
    switch (size) {
    case 1: return v & 0xff;
    case 2: return v & 0xffff;
    case 4: return v & 0xffffffffu;
    default:return v;
    }
}
static inline int64_t sext(uint64_t v, int size) {
    switch (size) {
    case 1: return (int8_t)v;
    case 2: return (int16_t)v;
    case 4: return (int32_t)v;
    default:return (int64_t)v;
    }
}

// ------------------------------------------------------------- registers
// Writes to a 32-bit register zero-extend; 8/16-bit writes preserve the rest.
static void setreg(rsd_cpu *c, int r, uint64_t v, int size) {
    switch (size) {
    case 1: c->r[r] = (c->r[r] & ~0xffull)   | (v & 0xff);   break;
    case 2: c->r[r] = (c->r[r] & ~0xffffull) | (v & 0xffff); break;
    case 4: c->r[r] = v & 0xffffffffu;                       break;
    default:c->r[r] = v;                                     break;
    }
}
static uint64_t getreg(const rsd_cpu *c, int r, int size) {
    return trunc_sz(c->r[r], size);
}

// 8-bit register file differs depending on whether a REX prefix is present:
// without REX, indices 4..7 name ah/ch/dh/bh.
static uint64_t getreg8(const rsd_cpu *c, int r, bool rex) {
    if (!rex && r >= 4 && r < 8) return (c->r[r - 4] >> 8) & 0xff;
    return c->r[r] & 0xff;
}
static void setreg8(rsd_cpu *c, int r, uint64_t v, bool rex) {
    if (!rex && r >= 4 && r < 8) {
        c->r[r - 4] = (c->r[r - 4] & ~0xff00ull) | ((v & 0xff) << 8);
        return;
    }
    c->r[r] = (c->r[r] & ~0xffull) | (v & 0xff);
}

// ----------------------------------------------------------------- flags
static void set_pzs(rsd_cpu *c, uint64_t res, int size) {
    res = trunc_sz(res, size);
    c->flags &= ~(F_ZF | F_SF | F_PF);
    if (!res) c->flags |= F_ZF;
    if (res >> (size * 8 - 1)) c->flags |= F_SF;
    if (!(__builtin_popcount(res & 0xff) & 1)) c->flags |= F_PF;
}
static void flags_logic(rsd_cpu *c, uint64_t res, int size) {
    c->flags &= ~(F_CF | F_OF);
    set_pzs(c, res, size);
}
static void flags_add(rsd_cpu *c, uint64_t a, uint64_t b, uint64_t res, int size) {
    a = trunc_sz(a, size); b = trunc_sz(b, size);
    uint64_t r = trunc_sz(res, size);
    uint64_t sign = 1ull << (size * 8 - 1);
    c->flags &= ~(F_CF | F_OF | F_AF);
    if (r < a) c->flags |= F_CF;
    if (~(a ^ b) & (a ^ r) & sign) c->flags |= F_OF;
    if ((a ^ b ^ r) & 0x10) c->flags |= F_AF;
    set_pzs(c, r, size);
}
static void flags_sub(rsd_cpu *c, uint64_t a, uint64_t b, uint64_t res, int size) {
    a = trunc_sz(a, size); b = trunc_sz(b, size);
    uint64_t r = trunc_sz(res, size);
    uint64_t sign = 1ull << (size * 8 - 1);
    c->flags &= ~(F_CF | F_OF | F_AF);
    if (a < b) c->flags |= F_CF;
    if ((a ^ b) & (a ^ r) & sign) c->flags |= F_OF;
    if ((a ^ b ^ r) & 0x10) c->flags |= F_AF;
    set_pzs(c, r, size);
}

// ADC and SBB fold the carry in, which also changes how CF comes out: with a
// carry in, a result equal to the first operand still means it wrapped.
static void flags_adc(rsd_cpu *c, uint64_t a, uint64_t b, uint64_t cf,
                      uint64_t res, int size) {
    a = trunc_sz(a, size); b = trunc_sz(b, size);
    uint64_t r = trunc_sz(res, size);
    uint64_t sign = 1ull << (size * 8 - 1);
    c->flags &= ~(F_CF | F_OF | F_AF);
    if (r < a || (cf && r == a)) c->flags |= F_CF;
    if (~(a ^ b) & (a ^ r) & sign) c->flags |= F_OF;
    if ((a ^ b ^ r) & 0x10) c->flags |= F_AF;
    set_pzs(c, r, size);
}

static void flags_sbb(rsd_cpu *c, uint64_t a, uint64_t b, uint64_t cf,
                      uint64_t res, int size) {
    a = trunc_sz(a, size); b = trunc_sz(b, size);
    uint64_t r = trunc_sz(res, size);
    uint64_t sign = 1ull << (size * 8 - 1);
    c->flags &= ~(F_CF | F_OF | F_AF);
    if (a < b || (cf && a == b)) c->flags |= F_CF;
    if ((a ^ b) & (a ^ r) & sign) c->flags |= F_OF;
    if ((a ^ b ^ r) & 0x10) c->flags |= F_AF;
    set_pzs(c, r, size);
}

static bool cond(const rsd_cpu *c, int cc) {
    bool cf = c->flags & F_CF, zf = c->flags & F_ZF;
    bool sf = !!(c->flags & F_SF), of = !!(c->flags & F_OF), pf = c->flags & F_PF;
    switch (cc >> 1) {
    case 0: return (cc & 1) ? !of : of;                       // o / no
    case 1: return (cc & 1) ? !cf : cf;                       // b / ae
    case 2: return (cc & 1) ? !zf : zf;                       // e / ne
    case 3: return (cc & 1) ? !(cf || zf) : (cf || zf);       // be / a
    case 4: return (cc & 1) ? !sf : sf;                       // s / ns
    case 5: return (cc & 1) ? !pf : pf;                       // p / np
    case 6: return (cc & 1) ? (sf == of) : (sf != of);        // l / ge
    default:return (cc & 1) ? (!zf && sf == of) : (zf || sf != of); // le / g
    }
}

// ---------------------------------------------------------------- decode
typedef struct {
    bool     is_reg;
    int      reg;    // register index when is_reg
    uint64_t addr;   // effective address otherwise
    uint64_t seg;    // segment base to add on access (LEA ignores it)
} opnd;

typedef struct {
    rsd_cpu *c;
    uint8_t *p;      // host cursor into the guest's code page
    uint8_t *p0;     // where this instruction started (host)
    uint64_t rip0;   // where this instruction started (guest)
    uint8_t  rex;
    bool     has_rex;
    int      opsize; // 1/2/4/8
    bool     addr32;
    uint64_t seg_base;
    uint8_t  mand;   // mandatory SSE prefix: 0, 0x66, 0xF2 or 0xF3
} dec;

static uint8_t  fetch8 (dec *d) { return *d->p++; }
static uint16_t fetch16(dec *d) { uint16_t v; memcpy(&v, d->p, 2); d->p += 2; return v; }
static uint32_t fetch32(dec *d) { uint32_t v; memcpy(&v, d->p, 4); d->p += 4; return v; }
static uint64_t fetch64(dec *d) { uint64_t v; memcpy(&v, d->p, 8); d->p += 8; return v; }

// Guest address just past the bytes consumed so far.
static uint64_t dec_rip(const dec *d) { return d->rip0 + (uint64_t)(d->p - d->p0); }

// Decodes ModRM (+SIB, +displacement). Returns the reg field; fills *rm.
static int modrm(dec *d, opnd *rm) {
    uint8_t m   = fetch8(d);
    int mod     = m >> 6;
    int reg     = ((m >> 3) & 7) | ((d->rex & 4) ? 8 : 0);
    int rm_bits = m & 7;

    if (mod == 3) {
        rm->is_reg = true;
        rm->reg    = rm_bits | ((d->rex & 1) ? 8 : 0);
        rm->seg    = 0;
        return reg;
    }

    rm->is_reg = false;
    rm->seg    = d->seg_base;
    uint64_t addr = 0;

    if (rm_bits == 4) { // SIB
        uint8_t sib = fetch8(d);
        int scale = sib >> 6;
        int index = ((sib >> 3) & 7) | ((d->rex & 2) ? 8 : 0);
        int base  = (sib & 7) | ((d->rex & 1) ? 8 : 0);

        if (index != RSP) addr += d->c->r[index] << scale; // index==4 means none
        if ((sib & 7) == 5 && mod == 0) addr += (int64_t)(int32_t)fetch32(d);
        else                            addr += d->c->r[base];
    } else if (rm_bits == 5 && mod == 0) {
        // RIP-relative: displacement is from the end of the instruction, so
        // it is resolved by the caller after all immediates are consumed.
        int32_t disp = (int32_t)fetch32(d);
        rm->addr = (uint64_t)disp;   // marker; fixed up below
        rm->reg  = -1;               // signals "rip-relative pending"
        return reg;
    } else {
        addr = d->c->r[rm_bits | ((d->rex & 1) ? 8 : 0)];
    }

    if (mod == 1)      addr += (int64_t)(int8_t)fetch8(d);
    else if (mod == 2) addr += (int64_t)(int32_t)fetch32(d);

    rm->addr = addr;
    rm->reg  = -2; // ordinary memory operand
    return reg;
}

// Resolve a pending RIP-relative operand once the instruction length is known.
// Call this only after every immediate has been fetched: the displacement is
// measured from the end of the entire instruction, immediates included.
static void fixup_rip(dec *d, opnd *rm) {
    if (!rm->is_reg && rm->reg == -1)
        rm->addr = dec_rip(d) + (int64_t)(int32_t)rm->addr;
}

static uint64_t rd(rsd_cpu *c, const opnd *o, int size, bool has_rex) {
    if (o->is_reg) return size == 1 ? getreg8(c, o->reg, has_rex)
                                    : getreg(c, o->reg, size);
    return ld(c, o->addr + o->seg, size);
}
static void wr(rsd_cpu *c, const opnd *o, uint64_t v, int size, bool has_rex) {
    if (o->is_reg) { if (size == 1) setreg8(c, o->reg, v, has_rex);
                     else           setreg(c, o->reg, v, size); return; }
    st(c, o->addr + o->seg, v, size);
}

static void push(rsd_cpu *c, uint64_t v) { c->r[RSP] -= 8; st(c, c->r[RSP], v, 8); }
static uint64_t pop(rsd_cpu *c) { uint64_t v = ld(c, c->r[RSP], 8); c->r[RSP] += 8; return v; }

// --------------------------------------------------------------- syscall
// macOS encodes the syscall class in the high byte of the number: 1 = Mach
// trap, 2 = BSD, 3 = machine-dependent. Args are in rdi/rsi/rdx/r10/r8/r9,
// and errors come back as CF set with errno in rax.
#define SYSCALL_CLASS(n)  (((n) >> 24) & 0xff)
#define SYSCALL_NUMBER(n) ((n) & 0xffffff)
#define CLASS_MACH 1
#define CLASS_BSD  2
#define CLASS_MDEP 3

static void syscall_ret(rsd_cpu *c, int64_t ret) {
    if (ret < 0) { c->flags |= F_CF;  c->r[RAX] = (uint64_t)(-ret); }
    else         { c->flags &= ~F_CF; c->r[RAX] = (uint64_t)ret; }
}

static void unimplemented_syscall(rsd_cpu *c, uint64_t klass, uint64_t n) {
    static const char *names[] = { "?", "mach", "bsd", "mdep" };
    c->fault = "unimplemented syscall";
    c->fault_rip = c->rip;
    c->running = false;
    fprintf(stderr, "rashid: unimplemented %s syscall %llu (rax=0x%llx) at 0x%llx\n",
            klass < 4 ? names[klass] : "?", n, c->r[RAX], c->rip);
}

static void do_syscall(rsd_cpu *c) {
    uint64_t klass = SYSCALL_CLASS(c->r[RAX]);
    uint64_t n     = SYSCALL_NUMBER(c->r[RAX]);
    uint64_t a0 = c->r[RDI], a1 = c->r[RSI], a2 = c->r[RDX];

    if (klass == CLASS_MDEP) {
        switch (n) {
        case 3:  // thread_fast_set_cthread_self: rdi is the new %gs base.
                 // This is how a thread's TSD block is installed; everything
                 // from pthread_getspecific to malloc's per-thread caches
                 // reads through it.
            c->gs_base = a0;
            syscall_ret(c, 0);
            return;
        default:
            unimplemented_syscall(c, klass, n);
            return;
        }
    }

    if (klass != CLASS_BSD) {
        unimplemented_syscall(c, klass, n);
        return;
    }

    int64_t ret;
    switch (n) {
    case 1: // exit
        c->running = false;
        c->exit_code = (int)a0;
        return;
    case 3:
        if (!access_ok(c, a1, a2, RSD_PROT_W)) {
            memfault(c, a1, "read() buffer is not writable"); return;
        }
        ret = read((int)a0, rsd_g2h(c->as, a1), (size_t)a2);
        break;
    case 4:
        if (!access_ok(c, a1, a2, RSD_PROT_R)) {
            memfault(c, a1, "write() buffer is not readable"); return;
        }
        ret = write((int)a0, rsd_g2h(c->as, a1), (size_t)a2);
        break;
    case 6: ret = close((int)a0); break;

    case 73:  // munmap
        ret = rsd_as_unmap(c->as, a0, a1);
        break;
    case 74:  // mprotect
        ret = rsd_as_protect(c->as, a0, a1, (int)(a2 & 7));
        break;
    case 75:  // madvise - advisory only, nothing to do
        ret = 0;
        break;
    case 197: {  // mmap
        uint64_t flags = c->r[R10];
        int fd = (int)c->r[R8];
        if (!(flags & 0x1000) && fd >= 0) {   // MAP_ANON
            // File-backed guest mappings are not needed yet: rashid loads
            // images itself rather than running the guest's dyld.
            unimplemented_syscall(c, klass, n);
            return;
        }
        uint64_t got = rsd_as_map(c->as, a0, a1, (int)(a2 & 7), (flags & 0x10) != 0);
        if (!got) { syscall_ret(c, -ENOMEM); return; }
        c->flags &= ~F_CF;
        c->r[RAX] = got;
        return;
    }
    default:
        unimplemented_syscall(c, klass, n);
        return;
    }
    syscall_ret(c, ret);
}


// ------------------------------------------------------- shared with the JIT
// Compiled code calls these rather than reimplementing them. Flags and memory
// permissions are where an interpreter and a compiler most easily drift
// apart, so there is only one copy of each.

// Compiled code's loads and stores. When one succeeds, its region is noted
// so the next access there can be made in line; the check that decides it
// is in rsd_as_ok, the same one the interpreter makes.
uint64_t rsd_i_ld(rsd_cpu *c, uint64_t a, uint64_t size) {
    uint64_t v = ld(c, a, (int)size);
    if (!c->fault) rsd_as_note(c->as, a, RSD_PROT_R);
    return v;
}
void rsd_i_st(rsd_cpu *c, uint64_t a, uint64_t v, uint64_t size) {
    st(c, a, v, (int)size);
    if (!c->fault) rsd_as_note(c->as, a, RSD_PROT_W);
}
// An in-line store about to happen, logged while blocks are being checked,
// since it does not pass through st().
void rsd_i_wlog(rsd_cpu *c, uint64_t a, uint64_t v, uint64_t size) {
    log_write(c, a, rsd_g2h(c->as, a), v, (int)size);
}
void rsd_i_flags_add(rsd_cpu *c, uint64_t a, uint64_t b, uint64_t r, uint64_t size) {
    flags_add(c, a, b, r, (int)size);
}
void rsd_i_flags_sub(rsd_cpu *c, uint64_t a, uint64_t b, uint64_t r, uint64_t size) {
    flags_sub(c, a, b, r, (int)size);
}
void rsd_i_flags_logic(rsd_cpu *c, uint64_t r, uint64_t size) {
    flags_logic(c, r, (int)size);
}
// inc and dec set flags like add and sub, except that CF is left alone.
void rsd_i_flags_inc(rsd_cpu *c, uint64_t a, uint64_t r, uint64_t size) {
    uint32_t cf = c->flags & F_CF;
    flags_add(c, a, 1, r, (int)size);
    c->flags = (c->flags & ~F_CF) | cf;
}
void rsd_i_flags_dec(rsd_cpu *c, uint64_t a, uint64_t r, uint64_t size) {
    uint32_t cf = c->flags & F_CF;
    flags_sub(c, a, 1, r, (int)size);
    c->flags = (c->flags & ~F_CF) | cf;
}
// Shifts. The count is masked by the caller, which also skips the call when
// it comes out zero: a shift by zero changes nothing, not even a flag.
//
// CF is the last bit shifted out, which is the part a naive translation
// drops. OF is architecturally defined only for a count of one; it is
// computed the same way for any count here, as the hardware does, and the
// test masks it off where the manual calls it undefined. AF is undefined
// and left alone.
uint64_t rsd_i_shift(rsd_cpu *c, uint64_t a, uint64_t cnt, uint64_t size, uint64_t ext) {
    int sz = (int)size, w = sz * 8;
    uint64_t ta = trunc_sz(a, sz), r, cf, of;
    if (ext == 4 || ext == 6) {                              // shl / sal
        r  = ta << cnt;
        cf = cnt <= (uint64_t)w ? (ta >> (w - cnt)) & 1 : 0;
        of = ((trunc_sz(r, sz) >> (w - 1)) & 1) ^ cf;
    } else if (ext == 5) {                                   // shr
        r  = ta >> cnt;
        cf = cnt <= (uint64_t)w ? (ta >> (cnt - 1)) & 1 : 0;
        of = (ta >> (w - 1)) & 1;
    } else {                                                 // sar
        // A byte or word count is masked to 31, so it can exceed the
        // operand: an arithmetic shift then stops at all-sign-bits.
        int64_t sa = sext(a, sz);
        int sh = cnt >= (uint64_t)w ? w - 1 : (int)cnt;
        int cb = cnt - 1 >= (uint64_t)w ? w - 1 : (int)(cnt - 1);
        r  = (uint64_t)(sa >> sh);
        cf = (uint64_t)(sa >> cb) & 1;
        of = 0;
    }
    uint64_t res = trunc_sz(r, sz);
    c->flags &= ~(F_CF | F_OF);
    if (cf) c->flags |= F_CF;
    if (of) c->flags |= F_OF;
    set_pzs(c, res, sz);
    return res;
}

uint64_t rsd_i_cond(rsd_cpu *c, uint64_t cc) {
    return cond(c, (int)cc) ? 1 : 0;
}

// ----------------------------------------------------------------- thunks
// Enter a native arm64 function on the guest's behalf. The two integer
// conventions line up almost exactly - System V's rdi, rsi, rdx, rcx, r8, r9
// become AAPCS64's x0..x5 - and floating-point arguments sit in xmm0-7 on one
// side and v0-v7 on the other.
//
// This generic form covers a function taking at most six integer and eight
// floating-point arguments and returning a scalar. It does not yet cover
// arguments passed on the stack, structs passed or returned by value, or
// variadic functions, which on macOS arm64 take every variadic argument on
// the stack rather than in registers.
// A scalar comes back in x0 or d0; a 16-byte struct in x0:x1 or d0:d1. Which
// pair the signature meant is not known here, so all four are written. rax,
// rdx, xmm0 and xmm1 are all caller-saved in System V, so a correct guest
// cannot observe the ones it did not ask for. Then return to the caller.
static void finish_native_call(rsd_cpu *c, const uint64_t ret[4]) {
    c->r[RAX] = ret[0];
    c->r[RDX] = ret[1];
    c->xmm[0].q[0] = ret[2];
    c->xmm[1].q[0] = ret[3];
    c->rip = pop(c);
}

static void call_native(rsd_cpu *c, void *fn, int cbarg, bool objcrecv) {
    uint64_t x[8] = { c->r[RDI], c->r[RSI], c->r[RDX],
                      c->r[RCX], c->r[R8],  c->r[R9], 0, 0 };
    if (cbarg >= 0 && cbarg < 6)
        x[cbarg] = rsd_callback_for(x[cbarg]);
    if (objcrecv)
        x[0] = rsd_objc_real_class(x[0]);
    double d[8];
    for (int i = 0; i < 8; i++) d[i] = c->xmm[i].lf[0];

    uint64_t ret[4] = { 0 };
    rsd_call_native(fn, x, d, NULL, 0, ret);
    finish_native_call(c, ret);
}

// Reading arguments back out of the layout System V put them in: integers
// fill rdi, rsi, rdx, rcx, r8, r9 and floating-point values fill xmm0-7,
// each sequence independently, and whatever does not fit goes on the stack in
// declaration order.
typedef struct {
    rsd_cpu *c;
    int      gp, sse;
    uint64_t stack;
} sysv_reader;

static uint64_t sysv_int(sysv_reader *a) {
    static const int order[6] = { RDI, RSI, RDX, RCX, R8, R9 };
    if (a->gp < 6) return a->c->r[order[a->gp++]];
    uint64_t v = ld(a->c, a->stack, 8);
    a->stack += 8;
    return v;
}

static uint64_t sysv_sse(sysv_reader *a) {
    if (a->sse < 8) return a->c->xmm[a->sse++].q[0];
    uint64_t v = ld(a->c, a->stack, 8);
    a->stack += 8;
    return v;
}

// Walk a format string, collecting one 8-byte slot per variadic argument.
// Returns the number of slots, or -1 for something that cannot be forwarded.
static int marshal_format(rsd_cpu *c, uint64_t fmt, bool scan,
                          sysv_reader *a, uint64_t *slots, int max) {
    int n = 0;
    uint64_t p = fmt;
    for (;;) {
        uint64_t ch = ld(c, p++, 1);
        if (!c->running) return -1;
        if (!ch) break;
        if (ch != '%') continue;

        bool star = false, long_double = false;
        uint64_t conv = 0;
        for (;;) {
            ch = ld(c, p++, 1);
            if (!c->running || !ch) break;
            if (ch == '*') { star = true; continue; }
            if (ch == 'L') { long_double = true; continue; }
            // @ is an NSString conversion and takes an object pointer.
            if (strchr("diouxXcspnfFeEgGaA@%", (int)ch)) { conv = ch; break; }
            // flags, field width, precision and length modifiers: skipped,
            // since none of them changes how many arguments are consumed.
        }
        if (!conv || conv == '%') continue;
        if (long_double) return -1;          // 80-bit x87, not supported

        // In printf a * takes an extra width argument; in scanf it means the
        // conversion is not assigned anywhere and takes none.
        if (star) {
            if (scan) continue;
            if (n >= max) return -1;
            slots[n++] = sysv_int(a);
        }
        if (n >= max) return -1;
        bool fp = !scan && strchr("fFeEgGaA", (int)conv) != NULL;
        slots[n++] = fp ? sysv_sse(a) : sysv_int(a);
    }
    return n;
}

// macOS arm64 passes every variadic argument on the stack, one 8-byte slot
// each, while System V passes the first few in registers. Bridging the two
// means knowing how many arguments there are, which the format string says.
static void call_native_variadic(rsd_cpu *c, void *fn, const rsd_vaspec *sp,
                                 bool objcrecv) {
    sysv_reader a = { c, 0, 0, c->r[RSP] + 8 };   // past the return address

    uint64_t x[8] = { 0 };
    double   d[8] = { 0 };
    int nfixed = sp->nfixed, fmt_index = sp->fmt;

    if (sp->objc) {
        // objc_msgSend itself is not variadic - the compiler emits each call
        // with its real signature. Only a handful of methods take an
        // ellipsis, and which one this is depends on the selector in rsi.
        nfixed = rsd_objc_variadic_sel(c->r[RSI]);
        if (!nfixed) { call_native(c, fn, -1, objcrecv); return; }
        fmt_index = nfixed - 1;
    }

    for (int i = 0; i < nfixed && i < 8; i++)
        x[i] = sysv_int(&a);
    if (objcrecv) x[0] = rsd_objc_real_class(x[0]);

    uint64_t fmt = x[fmt_index];
    if (sp->nsformat) {
        const char *cs = rsd_objc_cstring(fmt);
        if (!cs) {
            c->fault = "cannot read the format string of a variadic call";
            c->fault_rip = c->cur_rip;
            c->running = false;
            return;
        }
        fmt = (uint64_t)(uintptr_t)cs;
    }

    uint64_t slots[64];
    int n = marshal_format(c, fmt, sp->scan, &a, slots, 64);
    if (n < 0) {
        if (!c->fault) {
            c->fault = "cannot forward this variadic call";
            c->fault_rip = c->cur_rip;
            c->running = false;
        }
        return;
    }

    uint64_t ret[4] = { 0 };
    rsd_call_native(fn, x, d, slots, (uint64_t)n * 8, ret);
    finish_native_call(c, ret);
}

// ------------------------------------------------------------------- SSE
// Converting floating point to an integer. A value that is NaN or does not
// fit becomes the "integer indefinite" value, 0x80000000 or
// 0x8000000000000000. A C cast gives something else on arm64 - it saturates,
// and NaN becomes 0 - and the difference is observable: (int)3e9 would come
// out as the low 32 bits of 3000000000. Shared with the JIT.
uint64_t rsd_i_cvt2si(rsd_cpu *c, uint64_t bits, uint64_t fsize,
                      uint64_t nearest, uint64_t isize) {
    (void)c;
    double v;
    if (fsize == 8) { memcpy(&v, &bits, 8); }
    else            { uint32_t b32 = (uint32_t)bits; float f; memcpy(&f, &b32, 4); v = f; }
    double r = nearest ? nearbyint(v) : trunc(v);
    if (isize == 4) {
        if (!(r >= -2147483648.0 && r <= 2147483647.0)) return 0x80000000u;
        return (uint32_t)(int32_t)r;
    }
    if (!(r >= -9223372036854775808.0 && r < 9223372036854775808.0))
        return 0x8000000000000000ull;
    return (uint64_t)(int64_t)r;
}

// NaN results. For arithmetic, x86 SSE returns the first operand if it is a
// NaN, else the second, quieted either way - and when neither is, but the
// operation itself is invalid (0/0, sqrt(-1), inf-inf), it returns a NaN with
// the sign bit set. arm64 returns that default NaN with the sign bit clear,
// so without this every generated NaN would differ in one bit. Shared with
// the JIT, which calls these only when a result is actually NaN.
uint64_t rsd_i_nan_d(uint64_t r, uint64_t first, uint64_t second, uint64_t unary) {
    double v, f, s;
    memcpy(&v, &r, 8);
    if (!isnan(v)) return r;
    memcpy(&f, &first, 8);
    if (isnan(f)) return first | 0x0008000000000000ull;
    memcpy(&s, &second, 8);
    if (!unary && isnan(s)) return second | 0x0008000000000000ull;
    return 0xFFF8000000000000ull;
}

uint64_t rsd_i_nan_s(uint64_t r, uint64_t first, uint64_t second, uint64_t unary) {
    uint32_t r32 = (uint32_t)r, f32 = (uint32_t)first, s32 = (uint32_t)second;
    float v, f, s;
    memcpy(&v, &r32, 4);
    if (!isnan(v)) return r32;
    memcpy(&f, &f32, 4);
    if (isnan(f)) return f32 | 0x00400000u;
    memcpy(&s, &s32, 4);
    if (!unary && isnan(s)) return s32 | 0x00400000u;
    return 0xFFC00000u;
}

static double x86_nan_d(uint8_t op2, double r, double first, double second) {
    if (op2 == 0x5D || op2 == 0x5F) return r;          // min/max never create one
    uint64_t rb, fb, sb;
    memcpy(&rb, &r, 8); memcpy(&fb, &first, 8); memcpy(&sb, &second, 8);
    bool unary = (op2 == 0x51);
    uint64_t out = rsd_i_nan_d(rb, unary ? sb : fb, sb, unary);
    memcpy(&r, &out, 8);
    return r;
}

static float x86_nan_s(uint8_t op2, float r, float first, float second) {
    if (op2 == 0x5D || op2 == 0x5F) return r;
    uint32_t rb, fb, sb;
    memcpy(&rb, &r, 4); memcpy(&fb, &first, 4); memcpy(&sb, &second, 4);
    bool unary = (op2 == 0x51);
    uint32_t out = (uint32_t)rsd_i_nan_s(rb, unary ? sb : fb, sb, unary);
    memcpy(&r, &out, 4);
    return r;
}

// Measured against compiler-generated x86_64 code, SIMD use is overwhelmingly
// 16-byte moves and scalar double arithmetic - movups and movaps alone are
// three quarters of it, and packed integer SSE barely appears. XMM support is
// unavoidable in any case: the x86_64 ABI passes floating-point arguments in
// xmm0-7 and returns in xmm0.
//
// The mandatory prefix selects the variant of a 0F opcode:
//   none = packed single, 66 = packed double / integer,
//   F3   = scalar single, F2 = scalar double.

static void ld128(rsd_cpu *c, uint64_t a, rsd_xmm *o) {
    if (!access_ok(c, a, 16, RSD_PROT_R)) {
        memfault(c, a, why(c, a, 16, "read"));
        memset(o, 0, sizeof *o);
        return;
    }
    memcpy(o, rsd_g2h(c->as, a), 16);
}

static void st128(rsd_cpu *c, uint64_t a, const rsd_xmm *v) {
    if (!access_ok(c, a, 16, RSD_PROT_W)) {
        memfault(c, a, why(c, a, 16, "write"));
        return;
    }
    void *h = rsd_g2h(c->as, a);
    log_write(c, a,     h,                   v->q[0], 8);
    log_write(c, a + 8, (const char *)h + 8, v->q[1], 8);
    memcpy(h, v, 16);
}

static void xrd(rsd_cpu *c, const opnd *o, rsd_xmm *out) {
    if (o->is_reg) *out = c->xmm[o->reg];
    else           ld128(c, o->addr + o->seg, out);
}

static void xwr(rsd_cpu *c, const opnd *o, const rsd_xmm *v) {
    if (o->is_reg) c->xmm[o->reg] = *v;
    else           st128(c, o->addr + o->seg, v);
}

// Scalar operand: `bytes` from a register's low lane or from memory.
static uint64_t xrd_lo(rsd_cpu *c, const opnd *o, int bytes) {
    if (o->is_reg) return bytes == 4 ? c->xmm[o->reg].d[0] : c->xmm[o->reg].q[0];
    return ld(c, o->addr + o->seg, bytes);
}

// COMISD/UCOMISD: unordered sets ZF, PF and CF together; OF, AF and SF clear.
static void comis(rsd_cpu *c, double a, double b) {
    c->flags &= ~(F_OF | F_AF | F_SF | F_ZF | F_PF | F_CF);
    if (isnan(a) || isnan(b)) c->flags |= F_ZF | F_PF | F_CF;
    else if (a < b)           c->flags |= F_CF;
    else if (a == b)          c->flags |= F_ZF;
}

// CMPPS/CMPPD/CMPSS/CMPSD predicates. C's == on floating point compiles to
// these rather than to ucomis, so they turn up in ordinary code constantly.
static bool fcmp(uint8_t pred, double x, double y) {
    bool un = isnan(x) || isnan(y);
    switch (pred & 7) {
    case 0: return !un && x == y;      // EQ  (ordered)
    case 1: return !un && x <  y;      // LT
    case 2: return !un && x <= y;      // LE
    case 3: return un;                 // UNORD
    case 4: return un || x != y;       // NEQ (unordered)
    case 5: return un || !(x <  y);    // NLT
    case 6: return un || !(x <= y);    // NLE
    default: return !un;               // ORD
    }
}

static double fbin(uint8_t op2, double x, double y) {
    switch (op2) {
    case 0x58: return x + y;
    case 0x59: return x * y;
    case 0x5C: return x - y;
    case 0x5E: return x / y;
    // MIN/MAX return the second operand when the inputs are unordered or
    // equal, which is why these are not written as fmin/fmax.
    case 0x5D: return x < y ? x : y;
    default:   return x > y ? x : y;
    }
}

// Returns true if the opcode was handled. Must not consume any bytes when it
// returns false, so unknown opcodes fall through to the caller untouched.
static bool sse_exec(rsd_cpu *c, dec *d, uint8_t op2, uint64_t start) {
    opnd rm;
    int reg;
    rsd_xmm a, b;

    switch (op2) {

    // ---- 16-byte and scalar moves ----
    case 0x10: case 0x11:            // movups/movss/movupd/movsd
    case 0x28: case 0x29: {          // movaps/movapd
        bool store = (op2 & 1);      // .11 and .29 write the r/m operand
        reg = modrm(d, &rm);
        fixup_rip(d, &rm);
        c->rip = dec_rip(d);
        opnd ro = { .is_reg = true, .reg = reg };
        opnd *dst = store ? &rm : &ro, *src = store ? &ro : &rm;

        if (op2 <= 0x11 && (d->mand == 0xF3 || d->mand == 0xF2)) {
            int n = (d->mand == 0xF3) ? 4 : 8;   // movss / movsd
            uint64_t v = xrd_lo(c, src, n);
            if (dst->is_reg) {
                if (src->is_reg) {
                    // register to register keeps the rest of the destination
                    if (n == 4) c->xmm[dst->reg].d[0] = (uint32_t)v;
                    else        c->xmm[dst->reg].q[0] = v;
                } else {
                    memset(&c->xmm[dst->reg], 0, sizeof(rsd_xmm));
                    if (n == 4) c->xmm[dst->reg].d[0] = (uint32_t)v;
                    else        c->xmm[dst->reg].q[0] = v;
                }
            } else {
                st(c, dst->addr + dst->seg, v, n);
            }
            return true;
        }
        xrd(c, src, &a);
        xwr(c, dst, &a);
        return true;
    }

    case 0x6F: case 0x7F: {          // movdqa (66) / movdqu (F3)
        if (d->mand != 0x66 && d->mand != 0xF3) return false;
        bool store = (op2 == 0x7F);
        reg = modrm(d, &rm);
        fixup_rip(d, &rm);
        c->rip = dec_rip(d);
        opnd ro = { .is_reg = true, .reg = reg };
        xrd(c, store ? &ro : &rm, &a);
        xwr(c, store ? &rm : &ro, &a);
        return true;
    }

    case 0x6E: {                     // movd/movq xmm, r/m
        if (d->mand != 0x66) return false;
        reg = modrm(d, &rm);
        fixup_rip(d, &rm);
        c->rip = dec_rip(d);
        int n = (d->rex & 8) ? 8 : 4;
        uint64_t v = rm.is_reg ? getreg(c, rm.reg, n) : ld(c, rm.addr + rm.seg, n);
        memset(&c->xmm[reg], 0, sizeof(rsd_xmm));
        c->xmm[reg].q[0] = v;
        return true;
    }

    case 0x7E: {                     // movd/movq r/m, xmm (66) or movq xmm (F3)
        reg = modrm(d, &rm);
        fixup_rip(d, &rm);
        c->rip = dec_rip(d);
        if (d->mand == 0xF3) {       // movq xmm, xmm/m64 - zeroes the top half
            uint64_t v = xrd_lo(c, &rm, 8);
            memset(&c->xmm[reg], 0, sizeof(rsd_xmm));
            c->xmm[reg].q[0] = v;
            return true;
        }
        if (d->mand != 0x66) return false;
        int n = (d->rex & 8) ? 8 : 4;
        uint64_t v = c->xmm[reg].q[0];
        if (rm.is_reg) setreg(c, rm.reg, v, n);
        else           st(c, rm.addr + rm.seg, v, n);
        return true;
    }

    case 0xD6: {                     // movq xmm/m64, xmm
        if (d->mand != 0x66) return false;
        reg = modrm(d, &rm);
        fixup_rip(d, &rm);
        c->rip = dec_rip(d);
        if (rm.is_reg) {
            memset(&c->xmm[rm.reg], 0, sizeof(rsd_xmm));
            c->xmm[rm.reg].q[0] = c->xmm[reg].q[0];
        } else {
            st(c, rm.addr + rm.seg, c->xmm[reg].q[0], 8);
        }
        return true;
    }

    // ---- SSE4.1 variable blends, with xmm0 as the implicit mask ----
    // Apple's toolchain targets penryn by default, so ordinary x86_64 macOS
    // code may use SSE4.1. clang chose blendvpd for the branchless select in
    // tests/bench.c's flt loop once code elsewhere in the file changed.
    case 0x38: {
        uint8_t op3 = fetch8(d);
        if (d->mand != 0x66 || (op3 != 0x10 && op3 != 0x14 && op3 != 0x15)) return false;
        reg = modrm(d, &rm);
        fixup_rip(d, &rm);
        c->rip = dec_rip(d);
        xrd(c, &rm, &b);
        a = c->xmm[reg];
        rsd_xmm m = c->xmm[0];
        if (op3 == 0x15)                                       // blendvpd
            for (int i = 0; i < 2; i++)  { if (m.q[i] >> 63) a.q[i] = b.q[i]; }
        else if (op3 == 0x14)                                  // blendvps
            for (int i = 0; i < 4; i++)  { if (m.d[i] >> 31) a.d[i] = b.d[i]; }
        else                                                   // pblendvb
            for (int i = 0; i < 16; i++) { if (m.b[i] & 0x80) a.b[i] = b.b[i]; }
        c->xmm[reg] = a;
        return true;
    }

    // ---- bitwise: 128 bits regardless of the prefix ----
    case 0x54: case 0x55: case 0x56: case 0x57:   // and/andn/or/xor ps,pd
    case 0xDB: case 0xEB: case 0xEF: {            // pand/por/pxor
        if (op2 >= 0xDB && d->mand != 0x66) return false;
        reg = modrm(d, &rm);
        fixup_rip(d, &rm);
        c->rip = dec_rip(d);
        xrd(c, &rm, &b);
        a = c->xmm[reg];
        for (int i = 0; i < 2; i++) {
            switch (op2) {
            case 0x54: case 0xDB: a.q[i] &= b.q[i]; break;
            case 0x55:            a.q[i] = ~a.q[i] & b.q[i]; break;
            case 0x56: case 0xEB: a.q[i] |= b.q[i]; break;
            default:              a.q[i] ^= b.q[i]; break;
            }
        }
        c->xmm[reg] = a;
        return true;
    }

    // ---- arithmetic ----
    case 0x51: case 0x58: case 0x59:
    case 0x5C: case 0x5D: case 0x5E: case 0x5F: {
        reg = modrm(d, &rm);
        fixup_rip(d, &rm);
        c->rip = dec_rip(d);
        a = c->xmm[reg];
        if (d->mand == 0xF2) {                      // scalar double
            union { uint64_t u; double f; } s;
            s.u = xrd_lo(c, &rm, 8);
            double r = (op2 == 0x51) ? sqrt(s.f) : fbin(op2, a.lf[0], s.f);
            a.lf[0] = x86_nan_d(op2, r, a.lf[0], s.f);
        } else if (d->mand == 0xF3) {               // scalar single
            union { uint32_t u; float f; } s;
            s.u = (uint32_t)xrd_lo(c, &rm, 4);
            float r = (op2 == 0x51) ? sqrtf(s.f) : (float)fbin(op2, a.f[0], s.f);
            a.f[0] = x86_nan_s(op2, r, a.f[0], s.f);
        } else if (d->mand == 0x66) {               // packed double
            xrd(c, &rm, &b);
            for (int i = 0; i < 2; i++) {
                double r = (op2 == 0x51) ? sqrt(b.lf[i]) : fbin(op2, a.lf[i], b.lf[i]);
                a.lf[i] = x86_nan_d(op2, r, a.lf[i], b.lf[i]);
            }
        } else {                                    // packed single
            xrd(c, &rm, &b);
            for (int i = 0; i < 4; i++) {
                float r = (op2 == 0x51) ? sqrtf(b.f[i]) : (float)fbin(op2, a.f[i], b.f[i]);
                a.f[i] = x86_nan_s(op2, r, a.f[i], b.f[i]);
            }
        }
        c->xmm[reg] = a;
        return true;
    }

    // ---- compare ----
    case 0x2E: case 0x2F: {          // ucomiss/ucomisd, comiss/comisd
        reg = modrm(d, &rm);
        fixup_rip(d, &rm);
        c->rip = dec_rip(d);
        if (d->mand == 0x66) {
            union { uint64_t u; double f; } s;
            s.u = xrd_lo(c, &rm, 8);
            comis(c, c->xmm[reg].lf[0], s.f);
        } else {
            union { uint32_t u; float f; } s;
            s.u = (uint32_t)xrd_lo(c, &rm, 4);
            comis(c, (double)c->xmm[reg].f[0], (double)s.f);
        }
        return true;
    }

    // ---- conversions ----
    case 0x2A: {                     // cvtsi2ss / cvtsi2sd
        if (d->mand != 0xF2 && d->mand != 0xF3) return false;
        reg = modrm(d, &rm);
        fixup_rip(d, &rm);
        c->rip = dec_rip(d);
        int n = (d->rex & 8) ? 8 : 4;
        int64_t v = (int64_t)sext(rm.is_reg ? getreg(c, rm.reg, n)
                                            : ld(c, rm.addr + rm.seg, n), n);
        if (d->mand == 0xF2) c->xmm[reg].lf[0] = (double)v;
        else                 c->xmm[reg].f[0]  = (float)v;
        return true;
    }

    case 0x2C: case 0x2D: {          // cvt(t)ss2si / cvt(t)sd2si
        if (d->mand != 0xF2 && d->mand != 0xF3) return false;
        reg = modrm(d, &rm);
        fixup_rip(d, &rm);
        c->rip = dec_rip(d);
        int fsize = (d->mand == 0xF2) ? 8 : 4;
        uint64_t bits = xrd_lo(c, &rm, fsize);
        int n = (d->rex & 8) ? 8 : 4;
        // 2C truncates, 2D rounds to nearest even (the default rounding mode).
        setreg(c, reg, rsd_i_cvt2si(c, bits, (uint64_t)fsize, op2 == 0x2D, (uint64_t)n), n);
        return true;
    }

    case 0x5A: {                     // cvtss2sd / cvtsd2ss
        if (d->mand != 0xF2 && d->mand != 0xF3) return false;
        reg = modrm(d, &rm);
        fixup_rip(d, &rm);
        c->rip = dec_rip(d);
        if (d->mand == 0xF3) {       // single -> double
            union { uint32_t u; float f; } s;
            s.u = (uint32_t)xrd_lo(c, &rm, 4);
            c->xmm[reg].lf[0] = (double)s.f;
        } else {                     // double -> single
            union { uint64_t u; double f; } s;
            s.u = xrd_lo(c, &rm, 8);
            c->xmm[reg].f[0] = (float)s.f;
        }
        return true;
    }

    // ---- packed integer compare and mask ----
    case 0x74: case 0x76: {          // pcmpeqb / pcmpeqd
        if (d->mand != 0x66) return false;
        reg = modrm(d, &rm);
        fixup_rip(d, &rm);
        c->rip = dec_rip(d);
        xrd(c, &rm, &b);
        a = c->xmm[reg];
        if (op2 == 0x74) for (int i = 0; i < 16; i++) a.b[i] = a.b[i] == b.b[i] ? 0xff : 0;
        else             for (int i = 0; i < 4;  i++) a.d[i] = a.d[i] == b.d[i] ? 0xffffffffu : 0;
        c->xmm[reg] = a;
        return true;
    }

    case 0xD7: {                     // pmovmskb
        if (d->mand != 0x66) return false;
        reg = modrm(d, &rm);
        fixup_rip(d, &rm);
        c->rip = dec_rip(d);
        if (!rm.is_reg) return false;
        uint64_t m = 0;
        for (int i = 0; i < 16; i++)
            if (c->xmm[rm.reg].b[i] & 0x80) m |= 1ull << i;
        setreg(c, reg, m, 8);
        return true;
    }

    case 0x70: {                     // pshufd
        if (d->mand != 0x66) return false;
        reg = modrm(d, &rm);
        uint8_t imm = fetch8(d);
        fixup_rip(d, &rm);
        c->rip = dec_rip(d);
        xrd(c, &rm, &b);
        for (int i = 0; i < 4; i++) a.d[i] = b.d[(imm >> (2 * i)) & 3];
        c->xmm[reg] = a;
        return true;
    }

    // ---- interleave lanes ----
    // unpckl/unpckh: pd and punpck*qdq on 64-bit lanes, ps on 32-bit ones.
    // _mm_set_pd and friends compile to these, so they turn up in ordinary
    // floating-point code, not just vector code.
    case 0x14: case 0x15:            // unpcklp[sd] / unpckhp[sd]
    case 0x6C: case 0x6D: {          // punpcklqdq / punpckhqdq
        if ((op2 == 0x6C || op2 == 0x6D) && d->mand != 0x66) return false;
        if (d->mand == 0xF2 || d->mand == 0xF3) return false;
        reg = modrm(d, &rm);
        fixup_rip(d, &rm);
        c->rip = dec_rip(d);
        xrd(c, &rm, &b);
        a = c->xmm[reg];
        bool high = (op2 == 0x15 || op2 == 0x6D);
        if (d->mand == 0x66) {                       // 64-bit lanes
            if (high) { a.q[0] = a.q[1]; a.q[1] = b.q[1]; }
            else      {                  a.q[1] = b.q[0]; }
        } else {                                     // 32-bit lanes (ps)
            rsd_xmm r;
            if (high) { r.d[0] = a.d[2]; r.d[1] = b.d[2]; r.d[2] = a.d[3]; r.d[3] = b.d[3]; }
            else      { r.d[0] = a.d[0]; r.d[1] = b.d[0]; r.d[2] = a.d[1]; r.d[3] = b.d[1]; }
            a = r;
        }
        c->xmm[reg] = a;
        return true;
    }

    case 0xC2: {                     // cmpps / cmppd / cmpss / cmpsd
        reg = modrm(d, &rm);
        uint8_t imm = fetch8(d);
        fixup_rip(d, &rm);
        c->rip = dec_rip(d);
        a = c->xmm[reg];
        if (d->mand == 0xF2) {                      // scalar double
            union { uint64_t u; double f; } t;
            t.u = xrd_lo(c, &rm, 8);
            a.q[0] = fcmp(imm, a.lf[0], t.f) ? ~0ull : 0;
        } else if (d->mand == 0xF3) {               // scalar single
            union { uint32_t u; float f; } t;
            t.u = (uint32_t)xrd_lo(c, &rm, 4);
            a.d[0] = fcmp(imm, (double)a.f[0], (double)t.f) ? 0xffffffffu : 0;
        } else if (d->mand == 0x66) {               // packed double
            xrd(c, &rm, &b);
            for (int i = 0; i < 2; i++)
                a.q[i] = fcmp(imm, a.lf[i], b.lf[i]) ? ~0ull : 0;
        } else {                                    // packed single
            xrd(c, &rm, &b);
            for (int i = 0; i < 4; i++)
                a.d[i] = fcmp(imm, (double)a.f[i], (double)b.f[i]) ? 0xffffffffu : 0;
        }
        c->xmm[reg] = a;
        return true;
    }

    case 0xC5: {                     // pextrw
        if (d->mand != 0x66) return false;
        reg = modrm(d, &rm);
        uint8_t imm = fetch8(d);
        fixup_rip(d, &rm);
        c->rip = dec_rip(d);
        if (!rm.is_reg) return false;
        setreg(c, reg, c->xmm[rm.reg].w[imm & 7], 8);
        return true;
    }

    default:
        return false;
    }
    (void)start;
}

// SSE pieces the JIT calls, defined here so they sit next to what they wrap.
void rsd_i_ld128(rsd_cpu *c, uint64_t a, uint64_t *out) {
    rsd_xmm v;
    ld128(c, a, &v);
    memcpy(out, &v, 16);
}
void rsd_i_st128(rsd_cpu *c, uint64_t a, const uint64_t *in) {
    rsd_xmm v;
    memcpy(&v, in, 16);
    st128(c, a, &v);
}
void rsd_i_comisd(rsd_cpu *c, uint64_t a, uint64_t b) {
    double x, y;
    memcpy(&x, &a, 8); memcpy(&y, &b, 8);
    comis(c, x, y);
}
void rsd_i_comiss(rsd_cpu *c, uint64_t a, uint64_t b) {
    uint32_t a32 = (uint32_t)a, b32 = (uint32_t)b;
    float x, y;
    memcpy(&x, &a32, 4); memcpy(&y, &b32, 4);
    comis(c, (double)x, (double)y);
}
// ------------------------------------------------------------------ core
// The interpreter is single-threaded, and a callback always happens inside a
// native call that the interpreter itself made, so the running machine can be
// found from here.
static rsd_cpu *g_cpu;

static void step(rsd_cpu *c);

// Entered from trampoline.S when native code calls a guest function.
void rsd_guest_call(uint64_t index, rsd_callframe *f) {
    rsd_cpu *c = g_cpu;
    uint64_t target = rsd_callback_target(index);
    if (!c || !target) { f->x[0] = 0; return; }

    uint64_t saved_r[16], saved_rip = c->rip;
    uint32_t saved_flags = c->flags;
    rsd_xmm  saved_x[16];
    memcpy(saved_r, c->r, sizeof saved_r);
    memcpy(saved_x, c->xmm, sizeof saved_x);

    static const int order[6] = { RDI, RSI, RDX, RCX, R8, R9 };
    for (int i = 0; i < 6; i++) c->r[order[i]] = f->x[i];
    for (int i = 0; i < 8; i++) c->xmm[i].q[0] = f->d[i];

    // The guest's own stack is untouched during a native call, so the frame
    // goes below it, clear of the red zone.
    uint64_t sp = ((saved_r[RSP] - 256) & ~15ull) - 8;
    st(c, sp, RSD_CALLBACK_MAGIC, 8);
    c->r[RSP] = sp;
    c->rip = target;
    c->running = true;

    while (c->running) {
        step(c);
        c->icount++;
    }

    f->x[0] = c->r[RAX];
    f->x[1] = c->r[RDX];
    f->d[0] = c->xmm[0].q[0];
    f->d[1] = c->xmm[1].q[0];

    // A fault inside a callback cannot unwind out of the native frame in
    // between, so it is carried back and stops the outer run instead.
    bool faulted = c->fault != NULL;
    memcpy(c->r, saved_r, sizeof saved_r);
    memcpy(c->xmm, saved_x, sizeof saved_x);
    c->rip = saved_rip;
    c->flags = saved_flags;
    c->running = !faulted;
}

// The guest has arrived at one of rashid's import stubs: make the native call
// it stands for, which also pops the return address into rip. Returns false
// if rip is not a stub. Both engines come here.
static bool run_import(rsd_cpu *c) {
    int imp = rsd_stub_index(c->stubs, c->rip);
    if (imp < 0) return false;
    if (c->stubs->fns && c->stubs->fns[imp]) {
        const rsd_vaspec *sp = c->stubs->va ? c->stubs->va[imp] : NULL;
        int cb = c->stubs->cbarg ? c->stubs->cbarg[imp] : -1;
        bool rc = c->stubs->objcrecv && c->stubs->objcrecv[imp];
        if (sp) call_native_variadic(c, c->stubs->fns[imp], sp, rc);
        else    call_native(c, c->stubs->fns[imp], cb, rc);
        return true;
    }
    c->fault = "call into an import that has no thunk yet";
    c->fault_rip = c->rip;
    c->fault_import = imp;
    c->running = false;
    return true;
}

// Compiled code that jumps or calls through memory - which is how every
// import is reached, through a jmp in __stubs - hands its target here, so
// the native call is made without going back to the dispatcher and the
// interpreter first. Returns where to continue. The stub counts as one
// instruction, as it does when interpreted. Under -J the call is left to the
// interpreter: a block is run twice to be checked, and native code cannot be
// run twice.
uint64_t rsd_i_import(rsd_cpu *c, uint64_t target) {
    if (c->jit_check || rsd_stub_index(c->stubs, target) < 0) return target;
    c->rip = target;
    c->icount++;
    run_import(c);
    return c->rip;
}

static void step(rsd_cpu *c) {
    // These two land on addresses that are deliberately not ordinary guest
    // code, so they are recognised before the executable-memory check.
    if (c->rip == RSD_CALLBACK_MAGIC) {        // a guest callback finished
        c->running = false;
        return;
    }
    if (c->rip == RSD_RETURN_MAGIC) {          // main() returned
        c->running = false;
        c->exit_code = (int)(c->r[RAX] & 0xff);
        return;
    }

    if (run_import(c)) return;

    if (!rsd_as_ok(c->as, c->rip, 1, RSD_PROT_X)) {
        memfault(c, c->rip, why(c, c->rip, 1, "execute"));
        return;
    }

    uint8_t *host = rsd_g2h(c->as, c->rip);
    dec d = { .c = c, .p = host, .p0 = host, .rip0 = c->rip, .opsize = 4 };
    uint64_t start = c->rip;
    c->cur_rip = start;   // ADVANCE() moves c->rip early, so faults use this

    // --- prefixes ---
    for (;;) {
        uint8_t b = *d.p;
        // 66/F2/F3 are operand-size or rep prefixes for general-purpose
        // instructions and variant selectors for SSE ones; record both roles.
        if (b == 0x66)      { d.opsize = 2; d.mand = 0x66; d.p++; }
        else if (b == 0x67) { d.addr32 = true; d.p++; }
        else if (b == 0xF2 || b == 0xF3) { d.mand = b; d.p++; }
        // In 64-bit mode cs/ds/es/ss overrides are ignored.
        else if (b == 0x2E || b == 0x36 || b == 0x3E || b == 0x26) { d.p++; }
        else if (b == 0x64) { d.seg_base = c->fs_base; d.p++; }
        else if (b == 0x65) { d.seg_base = c->gs_base; d.p++; }
        else break;
    }
    if ((*d.p & 0xF0) == 0x40) {
        d.rex = *d.p++; d.has_rex = true;
        if (d.rex & 8) d.opsize = 8;
    }

    uint8_t op = fetch8(&d);
    opnd rm; int reg;
    int sz = d.opsize;

#define ADVANCE() do { c->rip = dec_rip(&d); } while (0)
#define ALU(name, calc, flagfn)                                              \
    do {                                                                     \
        uint64_t a = rd(c, &rm, sz, d.has_rex);                              \
        uint64_t b = src;                                                    \
        uint64_t r = (calc);                                                 \
        flagfn;                                                              \
        if (!store_none) wr(c, &rm, r, sz, d.has_rex);                       \
    } while (0)

    switch (op) {

    // ---- ALU: op r/m, r  and  op r, r/m ----
    case 0x00: case 0x01: case 0x08: case 0x09: case 0x20: case 0x21:
    case 0x28: case 0x29: case 0x30: case 0x31: case 0x38: case 0x39:
    case 0x02: case 0x03: case 0x0A: case 0x0B: case 0x22: case 0x23:
    case 0x2A: case 0x2B: case 0x32: case 0x33: case 0x3A: case 0x3B:
    case 0x10: case 0x11: case 0x12: case 0x13:
    case 0x18: case 0x19: case 0x1A: case 0x1B:
    case 0x84: case 0x85: case 0x88: case 0x89: case 0x8A: case 0x8B: {
        bool byte = !(op & 1);
        if (op == 0x84) byte = true;
        if (op == 0x88 || op == 0x8A) byte = true;
        if (byte) sz = 1;
        bool to_reg = (op & 2) && op != 0x84 && op != 0x85;
        reg = modrm(&d, &rm);
        fixup_rip(&d, &rm);
        ADVANCE();

        opnd ro = { .is_reg = true, .reg = reg };
        opnd *dst = to_reg ? &ro : &rm;
        opnd *src_o = to_reg ? &rm : &ro;
        uint64_t a = rd(c, dst, sz, d.has_rex);
        uint64_t b = rd(c, src_o, sz, d.has_rex);
        uint64_t r;

        switch (op & ~3) {
        case 0x00: r = a + b; flags_add(c, a, b, r, sz); wr(c, dst, r, sz, d.has_rex); break;
        case 0x10: { uint64_t cf = (c->flags & F_CF) ? 1 : 0;
                     r = a + b + cf; flags_adc(c, a, b, cf, r, sz);
                     wr(c, dst, r, sz, d.has_rex); break; }
        case 0x18: { uint64_t cf = (c->flags & F_CF) ? 1 : 0;
                     r = a - b - cf; flags_sbb(c, a, b, cf, r, sz);
                     wr(c, dst, r, sz, d.has_rex); break; }
        case 0x08: r = a | b; flags_logic(c, r, sz);     wr(c, dst, r, sz, d.has_rex); break;
        case 0x20: r = a & b; flags_logic(c, r, sz);     wr(c, dst, r, sz, d.has_rex); break;
        case 0x28: r = a - b; flags_sub(c, a, b, r, sz); wr(c, dst, r, sz, d.has_rex); break;
        case 0x30: r = a ^ b; flags_logic(c, r, sz);     wr(c, dst, r, sz, d.has_rex); break;
        case 0x38: r = a - b; flags_sub(c, a, b, r, sz); break;   // cmp
        default:
            if (op == 0x84 || op == 0x85) { r = a & b; flags_logic(c, r, sz); }
            else /* mov */                { wr(c, dst, b, sz, d.has_rex); }
            break;
        }
        return;
    }

    // ---- ALU: op eAX, imm ----
    case 0x04: case 0x05: case 0x0C: case 0x0D: case 0x24: case 0x25:
    case 0x2C: case 0x2D: case 0x34: case 0x35: case 0x3C: case 0x3D:
    case 0x14: case 0x15: case 0x1C: case 0x1D: {
        bool byte = !(op & 1);
        if (byte) sz = 1;
        // With a 0x66 prefix the immediate is 16 bits, not 32.
        uint64_t b = byte ? fetch8(&d)
                   : sz == 2 ? fetch16(&d)
                   : (uint64_t)(int64_t)(int32_t)fetch32(&d);
        ADVANCE();
        uint64_t a = getreg(c, RAX, sz), r;
        switch (op & ~7) {
        case 0x00: r = a + b; flags_add(c, a, b, r, sz); setreg(c, RAX, r, sz); break;
        case 0x10: { uint64_t cf = (c->flags & F_CF) ? 1 : 0;
                     r = a + b + cf; flags_adc(c, a, b, cf, r, sz);
                     setreg(c, RAX, r, sz); break; }
        case 0x18: { uint64_t cf = (c->flags & F_CF) ? 1 : 0;
                     r = a - b - cf; flags_sbb(c, a, b, cf, r, sz);
                     setreg(c, RAX, r, sz); break; }
        case 0x08: r = a | b; flags_logic(c, r, sz);     setreg(c, RAX, r, sz); break;
        case 0x20: r = a & b; flags_logic(c, r, sz);     setreg(c, RAX, r, sz); break;
        case 0x28: r = a - b; flags_sub(c, a, b, r, sz); setreg(c, RAX, r, sz); break;
        case 0x30: r = a ^ b; flags_logic(c, r, sz);     setreg(c, RAX, r, sz); break;
        default:   r = a - b; flags_sub(c, a, b, r, sz); break; // cmp
        }
        return;
    }

    // ---- test al/ax/eax/rax, imm ----
    case 0xA8: case 0xA9: {
        if (op == 0xA8) sz = 1;
        uint64_t b = (op == 0xA8) ? fetch8(&d)
                   : sz == 2 ? fetch16(&d)
                   : (uint64_t)(int64_t)(int32_t)fetch32(&d);
        ADVANCE();
        flags_logic(c, getreg(c, RAX, sz) & b, sz);
        return;
    }

    // ---- push/pop reg ----
    case 0x50: case 0x51: case 0x52: case 0x53:
    case 0x54: case 0x55: case 0x56: case 0x57:
        ADVANCE();
        push(c, c->r[(op & 7) | ((d.rex & 1) ? 8 : 0)]);
        return;
    case 0x58: case 0x59: case 0x5A: case 0x5B:
    case 0x5C: case 0x5D: case 0x5E: case 0x5F:
        ADVANCE();
        c->r[(op & 7) | ((d.rex & 1) ? 8 : 0)] = pop(c);
        return;

    case 0x63: { // movsxd r64, r/m32
        reg = modrm(&d, &rm); fixup_rip(&d, &rm); ADVANCE();
        setreg(c, reg, (uint64_t)(int64_t)(int32_t)rd(c, &rm, 4, d.has_rex), sz);
        return;
    }

    case 0x68: { uint64_t v = (uint64_t)(int64_t)(int32_t)fetch32(&d); ADVANCE(); push(c, v); return; }
    case 0x6A: { uint64_t v = (uint64_t)(int64_t)(int8_t)fetch8(&d);   ADVANCE(); push(c, v); return; }

    case 0x69: case 0x6B: { // imul r, r/m, imm
        reg = modrm(&d, &rm);
        uint64_t imm = (op == 0x6B) ? (uint64_t)(int64_t)(int8_t)fetch8(&d)
                                    : (uint64_t)(int64_t)(int32_t)fetch32(&d);
        fixup_rip(&d, &rm);
        ADVANCE();
        int64_t r = sext(rd(c, &rm, sz, d.has_rex), sz) * (int64_t)imm;
        setreg(c, reg, (uint64_t)r, sz);
        flags_logic(c, (uint64_t)r, sz);
        return;
    }

    // ---- jcc rel8 ----
    case 0x70: case 0x71: case 0x72: case 0x73: case 0x74: case 0x75:
    case 0x76: case 0x77: case 0x78: case 0x79: case 0x7A: case 0x7B:
    case 0x7C: case 0x7D: case 0x7E: case 0x7F: {
        int8_t rel = (int8_t)fetch8(&d);
        ADVANCE();
        if (cond(c, op & 0xF)) c->rip += (int64_t)rel;
        return;
    }

    // ---- grp1: op r/m, imm ----
    case 0x80: case 0x81: case 0x83: {
        if (op == 0x80) sz = 1;
        int ext = modrm(&d, &rm);
        ext &= 7;
        uint64_t b = (op == 0x81) ? (uint64_t)(int64_t)(int32_t)fetch32(&d)
                                  : (uint64_t)(int64_t)(int8_t)fetch8(&d);
        fixup_rip(&d, &rm);
        ADVANCE();
        uint64_t a = rd(c, &rm, sz, d.has_rex), r;
        switch (ext) {
        case 0: r = a + b; flags_add(c, a, b, r, sz); wr(c, &rm, r, sz, d.has_rex); break;
        case 1: r = a | b; flags_logic(c, r, sz);     wr(c, &rm, r, sz, d.has_rex); break;
        case 4: r = a & b; flags_logic(c, r, sz);     wr(c, &rm, r, sz, d.has_rex); break;
        case 5: r = a - b; flags_sub(c, a, b, r, sz); wr(c, &rm, r, sz, d.has_rex); break;
        case 6: r = a ^ b; flags_logic(c, r, sz);     wr(c, &rm, r, sz, d.has_rex); break;
        case 7: r = a - b; flags_sub(c, a, b, r, sz); break;    // cmp
        case 2: { uint64_t cf = (c->flags & F_CF) ? 1 : 0;
                  r = a + b + cf; flags_adc(c, a, b, cf, r, sz);
                  wr(c, &rm, r, sz, d.has_rex); break; }
        default: { uint64_t cf = (c->flags & F_CF) ? 1 : 0;   // 3 = sbb
                  r = a - b - cf; flags_sbb(c, a, b, cf, r, sz);
                  wr(c, &rm, r, sz, d.has_rex); break; }
        }
        return;
    }

    case 0x87: { // xchg r/m, r
        reg = modrm(&d, &rm); fixup_rip(&d, &rm); ADVANCE();
        opnd ro = { .is_reg = true, .reg = reg };
        uint64_t a = rd(c, &rm, sz, d.has_rex), b = rd(c, &ro, sz, d.has_rex);
        wr(c, &rm, b, sz, d.has_rex); wr(c, &ro, a, sz, d.has_rex);
        return;
    }

    case 0x8D: { // lea
        reg = modrm(&d, &rm); fixup_rip(&d, &rm); ADVANCE();
        if (rm.is_reg) { c->fault = "lea with register operand"; c->fault_rip = start;
                         c->running = false; return; }
        setreg(c, reg, rm.addr, sz);
        return;
    }

    case 0x8F: { modrm(&d, &rm); fixup_rip(&d, &rm); ADVANCE();
                 wr(c, &rm, pop(c), 8, d.has_rex); return; }

    case 0x90: ADVANCE(); return; // nop

    // pushfq / popfq. c->flags already uses the architectural bit positions,
    // so only the reserved bits and the flags rashid does not model have to
    // be forced: bit 1 reads as one, and interrupts are always enabled.
    case 0x9C: ADVANCE(); push(c, c->flags); return;
    case 0x9D: ADVANCE();
               c->flags = (uint32_t)(pop(c) & (F_CF | F_PF | F_AF | F_ZF | F_SF | F_OF)) | 0x202;
               return;

    case 0x98: // cwde / cdqe
        ADVANCE();
        setreg(c, RAX, (uint64_t)sext(getreg(c, RAX, sz / 2), sz / 2), sz);
        return;
    case 0x99: // cdq / cqo
        ADVANCE();
        setreg(c, RDX, sext(getreg(c, RAX, sz), sz) < 0 ? ~0ull : 0, sz);
        return;

    // ---- mov r, imm ----
    case 0xB0: case 0xB1: case 0xB2: case 0xB3:
    case 0xB4: case 0xB5: case 0xB6: case 0xB7: {
        uint64_t v = fetch8(&d); ADVANCE();
        setreg8(c, (op & 7) | ((d.rex & 1) ? 8 : 0), v, d.has_rex);
        return;
    }
    case 0xB8: case 0xB9: case 0xBA: case 0xBB:
    case 0xBC: case 0xBD: case 0xBE: case 0xBF: {
        uint64_t v = (sz == 8) ? fetch64(&d) : (sz == 2 ? fetch16(&d) : fetch32(&d));
        ADVANCE();
        setreg(c, (op & 7) | ((d.rex & 1) ? 8 : 0), v, sz);
        return;
    }

    // ---- shifts ----
    case 0xC0: case 0xC1: case 0xD0: case 0xD1: case 0xD2: case 0xD3: {
        if (op == 0xC0 || op == 0xD0 || op == 0xD2) sz = 1;
        int ext = modrm(&d, &rm) & 7;
        uint64_t cnt;
        if (op == 0xC0 || op == 0xC1)      cnt = fetch8(&d);
        else if (op == 0xD0 || op == 0xD1) cnt = 1;
        else                               cnt = c->r[RCX] & 0xff;
        fixup_rip(&d, &rm);
        ADVANCE();
        cnt &= (sz == 8) ? 63 : 31;
        if (!cnt) return;
        if (ext < 4) { c->fault = "rotate not implemented"; c->fault_rip = start;
                       c->running = false; return; }
        uint64_t a = rd(c, &rm, sz, d.has_rex);
        wr(c, &rm, rsd_i_shift(c, a, cnt, (uint64_t)sz, (uint64_t)ext), sz, d.has_rex);
        return;
    }

    case 0xC2: { uint16_t n = fetch16(&d); (void)n; c->rip = pop(c); c->r[RSP] += n; return; }
    case 0xC3: c->rip = pop(c); return;

    case 0xC6: case 0xC7: { // mov r/m, imm
        if (op == 0xC6) sz = 1;
        modrm(&d, &rm);
        uint64_t v = (op == 0xC6) ? (uint64_t)fetch8(&d)
                                  : (uint64_t)(int64_t)(int32_t)fetch32(&d);
        fixup_rip(&d, &rm);
        ADVANCE();
        wr(c, &rm, v, sz, d.has_rex);
        return;
    }

    case 0xC9: // leave
        ADVANCE();
        c->r[RSP] = c->r[RBP];
        c->r[RBP] = pop(c);
        return;

    case 0xE8: { int32_t rel = (int32_t)fetch32(&d); ADVANCE();
                 push(c, c->rip); c->rip += (int64_t)rel; return; }
    case 0xE9: { int32_t rel = (int32_t)fetch32(&d); ADVANCE(); c->rip += (int64_t)rel; return; }
    case 0xEB: { int8_t  rel = (int8_t)fetch8(&d);   ADVANCE(); c->rip += (int64_t)rel; return; }

    // ---- grp3 ----
    case 0xF6: case 0xF7: {
        if (op == 0xF6) sz = 1;
        int ext = modrm(&d, &rm) & 7;
        uint64_t imm = 0;
        if (ext == 0 || ext == 1) imm = (op == 0xF6) ? fetch8(&d)
                                                     : (uint64_t)(int64_t)(int32_t)fetch32(&d);
        fixup_rip(&d, &rm);
        ADVANCE();
        uint64_t a = rd(c, &rm, sz, d.has_rex);
        switch (ext) {
        case 0: case 1: flags_logic(c, a & imm, sz); return;              // test
        case 2: wr(c, &rm, ~a, sz, d.has_rex); return;                    // not
        case 3: { uint64_t r = 0 - a; flags_sub(c, 0, a, r, sz);
                  wr(c, &rm, r, sz, d.has_rex); return; }                 // neg
        case 4: { __uint128_t p = (__uint128_t)trunc_sz(c->r[RAX], sz) * trunc_sz(a, sz);
                  setreg(c, RAX, (uint64_t)p, sz);
                  if (sz > 1) setreg(c, RDX, (uint64_t)(p >> (sz * 8)), sz);
                  return; }                                               // mul
        case 5: { __int128_t p = (__int128_t)sext(c->r[RAX], sz) * sext(a, sz);
                  setreg(c, RAX, (uint64_t)p, sz);
                  if (sz > 1) setreg(c, RDX, (uint64_t)((__uint128_t)p >> (sz * 8)), sz);
                  return; }                                               // imul
        case 6: { if (!a) { c->fault = "divide by zero"; c->fault_rip = start;
                            c->running = false; return; }
                  __uint128_t num = ((__uint128_t)trunc_sz(c->r[RDX], sz) << (sz * 8))
                                  | trunc_sz(c->r[RAX], sz);
                  setreg(c, RAX, (uint64_t)(num / trunc_sz(a, sz)), sz);
                  setreg(c, RDX, (uint64_t)(num % trunc_sz(a, sz)), sz);
                  return; }                                               // div
        case 7: { if (!a) { c->fault = "divide by zero"; c->fault_rip = start;
                            c->running = false; return; }
                  __int128_t num = ((__int128_t)sext(c->r[RDX], sz) << (sz * 8))
                                 | trunc_sz(c->r[RAX], sz);
                  setreg(c, RAX, (uint64_t)(num / sext(a, sz)), sz);
                  setreg(c, RDX, (uint64_t)(num % sext(a, sz)), sz);
                  return; }                                               // idiv
        }
        return;
    }

    // ---- grp5 ----
    case 0xFE: case 0xFF: {
        if (op == 0xFE) sz = 1;
        int ext = modrm(&d, &rm) & 7;
        fixup_rip(&d, &rm);
        ADVANCE();
        uint64_t a = rd(c, &rm, sz, d.has_rex);
        switch (ext) {
        case 0: { uint64_t r = a + 1; uint32_t cf = c->flags & F_CF;
                  flags_add(c, a, 1, r, sz); c->flags = (c->flags & ~F_CF) | cf;
                  wr(c, &rm, r, sz, d.has_rex); return; }
        case 1: { uint64_t r = a - 1; uint32_t cf = c->flags & F_CF;
                  flags_sub(c, a, 1, r, sz); c->flags = (c->flags & ~F_CF) | cf;
                  wr(c, &rm, r, sz, d.has_rex); return; }
        case 2: push(c, c->rip); c->rip = rd(c, &rm, 8, d.has_rex); return; // call
        case 4: c->rip = rd(c, &rm, 8, d.has_rex); return;                  // jmp
        case 6: push(c, rd(c, &rm, 8, d.has_rex)); return;                  // push
        default: c->fault = "grp5 far call/jmp not supported"; c->fault_rip = start;
                 c->running = false; return;
        }
    }

    // ---- two-byte opcodes ----
    case 0x0F: {
        uint8_t op2 = fetch8(&d);

        if (op2 == 0x05) { ADVANCE(); do_syscall(c); return; }
        if (sse_exec(c, &d, op2, start)) return;             // syscall

        if (op2 == 0x1E || op2 == 0x1F) { modrm(&d, &rm); fixup_rip(&d, &rm);
                                          ADVANCE(); return; }             // multi-byte nop

        if (op2 >= 0x80 && op2 <= 0x8F) {                                  // jcc rel32
            int32_t rel = (int32_t)fetch32(&d); ADVANCE();
            if (cond(c, op2 & 0xF)) c->rip += (int64_t)rel;
            return;
        }
        if (op2 >= 0x90 && op2 <= 0x9F) {                                  // setcc
            modrm(&d, &rm); fixup_rip(&d, &rm); ADVANCE();
            wr(c, &rm, cond(c, op2 & 0xF) ? 1 : 0, 1, d.has_rex);
            return;
        }
        if (op2 >= 0x40 && op2 <= 0x4F) {                                  // cmovcc
            // The destination is written either way: a 32-bit cmov whose
            // condition is false still clears the top half of the register,
            // as any 32-bit write does. This had been skipped, and the
            // hardware disagreed. The source is read either way too, so a
            // bad memory operand faults whatever the condition.
            reg = modrm(&d, &rm); fixup_rip(&d, &rm); ADVANCE();
            uint64_t v = rd(c, &rm, sz, d.has_rex);
            setreg(c, reg, cond(c, op2 & 0xF) ? v : getreg(c, reg, sz), sz);
            return;
        }
        if (op2 == 0xA4 || op2 == 0xA5 || op2 == 0xAC || op2 == 0xAD) {    // shld/shrd
            bool left = (op2 < 0xAC);
            reg = modrm(&d, &rm);
            uint64_t cnt;
            if (op2 == 0xA4 || op2 == 0xAC) cnt = fetch8(&d);
            else                            cnt = c->r[RCX] & 0xff;
            fixup_rip(&d, &rm);
            ADVANCE();
            int w = sz * 8;
            cnt &= (sz == 8) ? 63 : 31;
            if (!cnt) return;
            uint64_t dst = rd(c, &rm, sz, d.has_rex);
            uint64_t src = getreg(c, reg, sz);
            uint64_t r = left ? ((dst << cnt) | (src >> (w - cnt)))
                              : ((dst >> cnt) | (src << (w - cnt)));
            flags_logic(c, r, sz);
            wr(c, &rm, r, sz, d.has_rex);
            return;
        }
        if (op2 == 0xAF) {                                                 // imul r, r/m
            reg = modrm(&d, &rm); fixup_rip(&d, &rm); ADVANCE();
            int64_t r = sext(getreg(c, reg, sz), sz) * sext(rd(c, &rm, sz, d.has_rex), sz);
            setreg(c, reg, (uint64_t)r, sz);
            flags_logic(c, (uint64_t)r, sz);
            return;
        }
        if (op2 == 0xB6 || op2 == 0xB7 || op2 == 0xBE || op2 == 0xBF) {    // movzx/movsx
            int ssz = (op2 & 1) ? 2 : 1;
            reg = modrm(&d, &rm); fixup_rip(&d, &rm); ADVANCE();
            uint64_t v = (ssz == 1 && rm.is_reg) ? getreg8(c, rm.reg, d.has_rex)
                                                 : rd(c, &rm, ssz, d.has_rex);
            setreg(c, reg, (op2 & 8) ? (uint64_t)sext(v, ssz) : v, sz);
            return;
        }

        c->fault = "unimplemented 0F opcode";
        c->fault_rip = start;
        c->running = false;
        // Print the mandatory prefix too: for 0F opcodes it selects the
        // instruction, so "0f 58" alone does not identify one.
        fprintf(stderr, "rashid: unimplemented opcode %s0f %02x at 0x%llx\n",
                d.mand == 0x66 ? "66 " : d.mand == 0xF2 ? "f2 " :
                d.mand == 0xF3 ? "f3 " : "", op2, start);
        return;
    }

    default:
        c->fault = "unimplemented opcode";
        c->fault_rip = start;
        c->running = false;
        fprintf(stderr, "rashid: unimplemented opcode %02x at 0x%llx\n", op, start);
        return;
    }
#undef ALU
#undef ADVANCE
}

// ------------------------------------------------------------------- API
int rsd_cpu_init(rsd_cpu *c, rsd_as *as, uint64_t entry, bool has_main,
                 int argc, char **argv) {
    memset(c, 0, sizeof *c);
    c->as = as;
    c->fault_import = -1;
    c->rip = entry;
    c->flags = 0x202;
    c->running = true;

    uint64_t base = rsd_as_map(as, 0, GUEST_STACK_SIZE,
                               RSD_PROT_R | RSD_PROT_W, false);
    if (!base) { fprintf(stderr, "rashid: cannot allocate guest stack\n"); return -1; }
    c->stack_base = base;
    c->stack_size = GUEST_STACK_SIZE;

    // argv strings live in guest memory: the guest must never see a host
    // pointer it did not get from us.
    uint64_t strp = base + GUEST_STACK_SIZE;
    uint64_t gargv[64];
    if (argc > 60) argc = 60;
    for (int i = 0; i < argc; i++) {
        size_t n = strlen(argv[i]) + 1;
        strp -= n;
        memcpy(rsd_g2h(as, strp), argv[i], n);
        gargv[i] = strp;
    }
    strp &= ~15ull;

    // argv[], then an empty envp and the empty "apple" vector dyld passes.
    uint64_t vec = (strp - (uint64_t)(argc + 3) * 8) & ~15ull;
    uint64_t *v = rsd_g2h(as, vec);
    for (int i = 0; i < argc; i++) v[i] = gargv[i];
    v[argc] = 0;
    v[argc + 1] = 0;
    v[argc + 2] = 0;

    uint64_t sp = (vec - 4096) & ~15ull;

    if (has_main) {
        // LC_MAIN images start at main() itself, called the way dyld calls
        // it. The return address is a sentinel so that main returning is
        // recognised rather than jumping into nothing.
        c->r[RDI] = (uint64_t)argc;
        c->r[RSI] = vec;
        c->r[RDX] = vec + (uint64_t)(argc + 1) * 8;
        c->r[RCX] = vec + (uint64_t)(argc + 2) * 8;
        sp -= 8;
        st(c, sp, RSD_RETURN_MAGIC, 8);
    } else {
        // LC_UNIXTHREAD images start at _start, which reads argc and argv off
        // the stack itself.
        sp = (sp - (uint64_t)(argc + 4) * 8) & ~15ull;
        uint64_t *f = rsd_g2h(as, sp);
        int n = 0;
        f[n++] = (uint64_t)argc;
        for (int i = 0; i < argc; i++) f[n++] = gargv[i];
        f[n++] = 0;
        f[n++] = 0;
        f[n++] = 0;
    }
    c->r[RSP] = sp;
    return 0;
}

void rsd_cpu_free(rsd_cpu *c) {
    c->stack_base = 0;
}

// Run one compiled block, and when asked, interpret the same instructions
// from the same starting state and check that nothing differs. Compiled code
// and the interpreter share their flag and memory routines, so what this
// catches is a decoding or code-generation mistake, which is where a compiler
// actually goes wrong.
static void undo_writes(const struct rsd_writelog *w) {
    for (int i = w->n - 1; i >= 0; i--)
        memcpy((void *)(uintptr_t)w->e[i].addr, w->e[i].before, (size_t)w->e[i].span);
}

// Compiled code counts its own instructions and may chain through several
// blocks before it returns, so what is replayed is however many it ran.
static bool run_block(rsd_cpu *c, void *body) {
    if (!c->jit_check) {
        c->rip = rsd_jit_enter(c, body);
        return true;
    }

    static struct rsd_writelog jit_log, int_log;
    rsd_cpu before = *c;

    jit_log.n = 0; jit_log.overflow = false;
    c->wlog = &jit_log;
    c->rip = rsd_jit_enter(c, body);
    c->wlog = NULL;
    rsd_cpu after = *c;
    uint64_t ninsn = after.icount - before.icount;
    for (int i = 0; !jit_log.overflow && i < jit_log.n; i++)
        memcpy(jit_log.e[i].after, (void *)(uintptr_t)jit_log.e[i].addr,
               (size_t)jit_log.e[i].span);

    // Put memory back the way the block found it, then replay.
    undo_writes(&jit_log);
    *c = before;
    int_log.n = 0; int_log.overflow = false;
    c->wlog = &int_log;
    uint32_t done = 0;
    while (done < ninsn && c->running) { step(c); done++; }
    c->wlog = NULL;

    bool both_faulted = after.fault && c->fault;
    bool ok = both_faulted ||
              (!after.fault && !c->fault &&
               c->rip == after.rip && c->flags == after.flags &&
               !memcmp(c->r, after.r, sizeof c->r) &&
               !memcmp(c->xmm, after.xmm, sizeof c->xmm));
    bool mem_ok = jit_log.overflow || int_log.overflow ||
                  (jit_log.n == int_log.n);
    for (int i = 0; mem_ok && !jit_log.overflow && i < jit_log.n; i++)
        mem_ok = jit_log.e[i].addr == int_log.e[i].addr &&
                 jit_log.e[i].size == int_log.e[i].size &&
                 jit_log.e[i].val  == int_log.e[i].val;
    // And the bytes around each write, as each engine left them.
    int window = -1;
    for (int i = 0; mem_ok && !jit_log.overflow && i < jit_log.n; i++)
        if (memcmp(jit_log.e[i].after, (void *)(uintptr_t)jit_log.e[i].addr,
                   (size_t)jit_log.e[i].span)) { mem_ok = false; window = i; }

    if (!ok || !mem_ok) {
        fprintf(stderr, "rashid: jit and interpreter disagree at 0x%llx\n", before.rip);
        if (after.fault || c->fault)
            fprintf(stderr, "  fault jit=%s interp=%s\n",
                    after.fault ? after.fault : "-", c->fault ? c->fault : "-");
        fprintf(stderr, "  rip   jit=0x%llx interp=0x%llx\n", after.rip, c->rip);
        if (c->flags != after.flags)
            fprintf(stderr, "  flags jit=0x%x interp=0x%x\n", after.flags, c->flags);
        for (int i = 0; i < 16; i++)
            if (c->r[i] != after.r[i])
                fprintf(stderr, "  %-4s jit=0x%llx interp=0x%llx\n",
                        rname[i], after.r[i], c->r[i]);
        for (int i = 0; i < 16; i++)
            if (memcmp(&c->xmm[i], &after.xmm[i], 16))
                fprintf(stderr, "  xmm%-2d jit=%016llx%016llx interp=%016llx%016llx\n", i,
                        after.xmm[i].q[1], after.xmm[i].q[0], c->xmm[i].q[1], c->xmm[i].q[0]);
        if (window >= 0) {
            const uint8_t *now = (const uint8_t *)(uintptr_t)jit_log.e[window].addr;
            fprintf(stderr, "  bytes around the write to 0x%llx differ:\n    jit    ",
                    jit_log.e[window].addr);
            for (int k = 0; k < jit_log.e[window].span; k++)
                fprintf(stderr, "%02x", jit_log.e[window].after[k]);
            fprintf(stderr, "\n    interp ");
            for (int k = 0; k < jit_log.e[window].span; k++) fprintf(stderr, "%02x", now[k]);
            fprintf(stderr, "\n");
        }
        if (!mem_ok) {
            fprintf(stderr, "  memory writes jit=%d interp=%d\n", jit_log.n, int_log.n);
            int m = jit_log.n > int_log.n ? jit_log.n : int_log.n;
            for (int i = 0; i < m && i < 8; i++)
                fprintf(stderr, "    [%d] jit %s  interp %s\n", i,
                        i < jit_log.n ? "write" : "-", i < int_log.n ? "write" : "-");
            for (int i = 0; i < m && i < 8; i++) {
                if (i < jit_log.n)
                    fprintf(stderr, "    jit    0x%llx/%d = 0x%llx\n", jit_log.e[i].addr,
                            jit_log.e[i].size, jit_log.e[i].val);
                if (i < int_log.n)
                    fprintf(stderr, "    interp 0x%llx/%d = 0x%llx\n", int_log.e[i].addr,
                            int_log.e[i].size, int_log.e[i].val);
            }
        }
        c->fault = "jit disagreed with the interpreter";
        c->fault_rip = before.rip;
        c->running = false;
        return false;
    }
    c->icount += ninsn;
    return true;
}


// Under -J a chained run is replayed and compared as a whole, so it is kept
// short enough for the write log to hold it. And not every run is chained:
// the longer a run, the more chance a wrong value is overwritten before the
// comparison at its end, which is how a swapped andnpd went unnoticed once
// returns chained too. About half the runs are one block, compared as soon
// as it ends; the rest exercise the chaining itself. Which is which is
// scrambled, so a loop that alternates between two blocks gets both.
#define CHECK_CHAIN 128

void rsd_cpu_run(rsd_cpu *c, uint64_t budget) {
    g_cpu = c;
    uint64_t limit = budget ? budget : UINT64_MAX;
    c->jit_limit = limit;
    while (c->running) {
        if (c->jit && !c->trace) {
            void *body = rsd_jit_lookup(c->jit, c, c->rip);
            if (body) {
                c->jit->executed++;
                if (c->jit_check) {
                    uint64_t run = ((c->jit->executed * 0x9E3779B97F4A7C15ull) >> 63)
                                   ? CHECK_CHAIN : 1;
                    c->jit_limit = c->icount + run < limit ? c->icount + run : limit;
                }
                if (!run_block(c, body)) break;
                if (budget && c->icount >= budget) {
                    c->fault = "instruction budget exhausted";
                    c->fault_rip = c->rip;
                    c->running = false;
                }
                continue;
            }
        }
        if (c->trace)
            fprintf(stderr, "  %6llu  rip=0x%llx rax=0x%llx rdi=0x%llx rsp=0x%llx\n",
                    c->icount, c->rip, c->r[RAX], c->r[RDI], c->r[RSP]);
        // What the interpreter is still being asked to run is what the
        // compiler should learn next, so count it while the jit is on.
        if (c->jit && rsd_as_ok(c->as, c->rip, 4, RSD_PROT_X))
            rsd_jit_note_interp(c->jit, rsd_g2h(c->as, c->rip));
        step(c);
        if (++c->icount == budget && budget) {
            c->fault = "instruction budget exhausted";
            c->fault_rip = c->rip;
            c->running = false;
        }
    }
}

void rsd_cpu_dump(const rsd_cpu *c) {
    fprintf(stderr, "-- guest state (%llu instructions) --\n", c->icount);
    for (int i = 0; i < 16; i += 4) {
        for (int j = 0; j < 4; j++)
            fprintf(stderr, "%-4s=%016llx  ", rname[i + j], c->r[i + j]);
        fprintf(stderr, "\n");
    }
    fprintf(stderr, "rip =%016llx  flags=%08x [%s%s%s%s]\n", c->rip, c->flags,
            (c->flags & F_CF) ? "C" : "-", (c->flags & F_ZF) ? "Z" : "-",
            (c->flags & F_SF) ? "S" : "-", (c->flags & F_OF) ? "O" : "-");
    if (c->fault && c->fault_import >= 0 && c->stubs) {
        fprintf(stderr, "fault: %s\n       %s  (from %s)\n", c->fault,
                c->stubs->names[c->fault_import], c->stubs->libs[c->fault_import]);
        return;
    }
    if (c->fault) {
        fprintf(stderr, "fault: %s @ rip 0x%llx", c->fault, c->fault_rip);
        if (c->fault_has_addr) fprintf(stderr, " (addr 0x%llx)", c->fault_addr);
        fprintf(stderr, "\n");
    }
}
