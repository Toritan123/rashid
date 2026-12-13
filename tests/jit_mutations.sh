#!/bin/bash
# Is -J actually checking anything?
#
# A verifier that never fails proves nothing, so this breaks the block compiler
# on purpose, in ways a real compiler bug would, and requires -J to notice each
# time. Every mutation is built from scratch: the binary is deleted first,
# because HFS+ records modification times to the second, and an edit followed
# by make within that second leaves a stale binary that make believes is up to
# date. That exact thing produced a misleading result while this was written.
set -u
cd "$(dirname "$0")/.."
SRCS=(src/jit.c src/as.c src/cpu.c)
# A mutation counts as caught if -J objects on any of these.
GUESTS=("tests/jit.x86" "tests/jitsse.x86" "tests/jitint.x86" "tests/jitlane.x86" "tests/bench.x86 flt 2000"
        "tests/jitmem.x86 e" "tests/jitmem.x86 s" "tests/jitmem.x86 p")
for g in "${GUESTS[@]}"; do
    f=${g%% *}
    [ -x "$f" ] || { echo "build $f first"; exit 1; }
done

orig=$(mktemp -d)
for f in "${SRCS[@]}"; do cp "$f" "$orig/$(basename "$f")"; done
restore() { for f in "${SRCS[@]}"; do cp "$orig/$(basename "$f")" "$f"; done; }
trap 'restore; rm -f rashid; make -s >/dev/null 2>&1; rm -rf "$orig"' EXIT

rebuild() { rm -f rashid; make -s >/dev/null 2>&1; }

check() {   # prints "agree", "disagree" or "crashed"
    local out g crashed=no
    for g in "${GUESTS[@]}"; do
        # shellcheck disable=SC2086
        out=$(./rashid -J -n 0 $g 2>&1 >/dev/null)
        if printf '%s' "$out" | grep -q "disagree"; then echo disagree; return; fi
        # Both engines faulting in the same place counts as agreeing, which
        # is right for the guests that fault on purpose and hid an
        # unimplemented instruction in a benchmark. The benchmarks must not.
        case $g in tests/bench.x86*)
            printf '%s' "$out" | grep -q "^fault:" && { echo disagree; return; } ;;
        esac
        # Judged by the crash reporter, not the exit status: a guest may
        # legitimately exit with 255.
        printf '%s' "$out" | grep -q "rashid: host SIG" && crashed=yes
    done
    # An instruction budget has to stop a loop that never goes back to the
    # dispatcher. -J cannot see this one: it replays however many
    # instructions compiled code says it ran.
    # Stopping only after the loop has finished would not do, so the count it
    # stopped at has to be close to the budget.
    for w in "int 10000000" "call 1000000" "goto 100000000"; do
        # shellcheck disable=SC2086
        out=$(./rashid -j -n 100000 tests/bench.x86 $w 2>&1 >/dev/null)
        n=$(printf '%s' "$out" | sed -n 's/.*guest state (\([0-9]*\) instructions).*/\1/p')
        if ! printf '%s' "$out" | grep -q "budget exhausted" || [ "${n:-0}" -gt 101000 ]; then
            echo disagree; return
        fi
    done
    # An indirect exit that does not check whose block a slot holds is
    # only wrong when two addresses share a slot, so that is made to happen.
    for w in "call 2000" "goto 20000"; do
        # shellcheck disable=SC2086
        out=$(RASHID_JIT_CACHE_BITS=3 ./rashid -J -n 0 tests/bench.x86 $w 2>&1 >/dev/null)
        if printf '%s' "$out" | grep -qE "disagree|^fault:"; then echo disagree; return; fi
    done
    # Nor can it see native calls, which it leaves to the interpreter because
    # they cannot be run twice. What guests that make them print, compiled
    # and checked, has to be what the hardware printed.
    for g in native varargs callback objc; do
        for m in -j -J; do
            out=$(./rashid $m -n 0 "tests/$g.x86" 2>/dev/null); st=$?
            if [ "$out" != "$(cat "tests/expected/$g.out")" ] ||
               [ "$st" != "$(cat "tests/expected/$g.status")" ]; then
                echo disagree; return
            fi
        done
    done
    [ $crashed = yes ] && echo crashed || echo agree
}

fail=0
rebuild
base=$(check)
printf '  %-34s %s\n' "unmodified compiler" "$base"
[ "$base" = agree ] || { echo "  the unmodified compiler must agree"; exit 1; }

mutate() {  # name, perl substitution, file (src/jit.c by default)
    local name=$1 expr=$2 src=${3:-src/jit.c}
    restore
    perl -0777 -pi -e "$expr" "$src"
    if cmp -s "$orig/$(basename "$src")" "$src"; then
        printf '  %-34s MUTATION DID NOT APPLY\n' "$name"; fail=1; return
    fi
    rebuild
    local r
    r=$(check)
    case $r in
        disagree) printf '  %-34s caught\n' "$name" ;;
        # Not silent, but not caught by -J either: rashid itself died, which
        # is its own bug to find.
        crashed)  printf '  %-34s CRASHED RASHID\n' "$name"; fail=1 ;;
        *)        printf '  %-34s MISSED\n' "$name"; fail=1 ;;
    esac
}

mutate "index scale off by one" \
  's{a64_add_shift\(A64_X1, A64_X1, A64_X6, o->scale\)}{a64_add_shift(A64_X1, A64_X1, A64_X6, o->scale ? o->scale - 1 : 0)}'
mutate "rip-relative measured from start" \
  's{put_imm\(b, A64_X1, o->next \+ \(uint64_t\)o->disp\)}{put_imm(b, A64_X1, o->next - 4 + (uint64_t)o->disp)}'
mutate "conditional branch inverted" \
  's{\(o->cc & 1\) \? A64_EQ : A64_NE\)(.*?)\(o->cc & 1\) \? A64_EQ : A64_NE\)}{(o->cc & 1) ? A64_NE : A64_EQ)$1(o->cc & 1) ? A64_NE : A64_EQ)}s'
mutate "32-bit add done at 64 bits" \
  's{w \? a64_add_w\(A64_X3, A64_X1, A64_X2\) : a64_add}{w ? a64_add(A64_X3, A64_X1, A64_X2) : a64_add}'
mutate "push forgets to move rsp" \
  's{put\(b, a64_sub_imm\(A64_X1, A64_X1, 8\)\);\n        put\(b, a64_str\(A64_X1, CPU, off_r\(4\)\)\);\n        put\(b, a64_ldr\(A64_X2}{put(b, a64_ldr(A64_X2}s'
mutate "cmp writes its result back" \
  's{if \(o->no_write\) return 0;}{}; s{o->no_write = \(o->op == 0x38 \|\| o->op == 0x85\);}{o->no_write = (o->op == 0x85);}'

# SSE
mutate "min returns first operand on NaN" \
  's{a64_fcsel_d\(D0, D0, D1, A64_MI\)}{a64_fcsel_d(D0, D0, D1, 11)}'
mutate "cmp predicate le compiled as lt" \
  's{    A64_LS,  // 2 le}{    A64_MI,  // 2 le}'
mutate "generated NaN keeps arm64 sign" \
  's{b->out\[skip\] = a64_bcond\(A64_VC, b->n - skip\)}{b->out[skip] = a64_bcond(14, b->n - skip)}'
mutate "32-bit int converted as 64-bit" \
  's{o->isize == 8 \? a64_scvtf_dx\(D0, A64_X1\) : a64_scvtf_dw\(D0, A64_X1\)}{a64_scvtf_dx(D0, A64_X1)}'
mutate "andnot operands swapped" \
  's{a64_bic\(A64_X1, A64_X4, A64_X1\)}{a64_bic(A64_X1, A64_X1, A64_X4)}'
mutate "sqrt of destination, not source" \
  's{dbl \? a64_fsqrt_d\(D0, D1\) : a64_fsqrt_s\(D0, D1\)}{dbl ? a64_fsqrt_d(D0, D2) : a64_fsqrt_s(D0, D2)}'

# narrow operands, shifts, multiplies, setcc
mutate "byte write clears the register" \
  's{put\(b, a64_strb\(src, CPU, off_r\(reg\)\)\);}{put(b, a64_str(src, CPU, off_r(reg)));}'
mutate "ah read as al" \
  's{put\(b, a64_ubfx\(dst, dst, 8, 8\)\);}{}'
mutate "ah written as al" \
  's{put\(b, a64_bfi\(A64_X9, src, 8, 8\)\);}{put(b, a64_bfi(A64_X9, src, 0, 8));}'
mutate "movsx widened as movzx" \
  's{if \(!o->sign\)}{if (1)}'
mutate "movzx from a byte takes a word" \
  's{o->ssize = \(op2 & 1\) \? 2 : 1;}{o->ssize = 2;}'
mutate "shift count not masked" \
  's{int mask = \(o->size == 8\) \? 63 : 31;}{int mask = 63;}'
mutate "shift by zero shifts anyway" \
  's{if \(!o->by_cl && !\(o->imm & \(uint64_t\)mask\)\) return;}{}'
mutate "shift by cl takes rdx" \
  's{put\(b, a64_ldr\(A64_X5, CPU, off_r\(1\)\)\);}{put(b, a64_ldr(A64_X5, CPU, off_r(2)));}'
mutate "32-bit multiply done at 64 bits" \
  's{o->size == 8 \? a64_mul\(A64_X3, A64_X1, A64_X2\)\n                            : a64_mul_w\(A64_X3, A64_X1, A64_X2\)}{a64_mul(A64_X3, A64_X1, A64_X2)}s'
# flags: which are computed, and how
mutate "liveness ignores readers" \
  's{live = \(live & ~w\) \| flags_read\(&v\[i\]\);}{live = live & ~w;}'
mutate "inc said to write CF" \
  's{#define FL_INC   \(FL_ALL & ~F_CF\)}{#define FL_INC   FL_ALL}'
mutate "shift by cl said to write flags" \
  's{return \(o->by_cl \|\| !}{return (!o->by_cl && !}'
mutate "borrow taken as arm64 carry" \
  's{sub \? A64_CC : A64_CS}{A64_CS}'
mutate "parity inverted" \
  's{put\(b, a64_eor_bit\(A64_X11, A64_X11, 0\)\);}{}'
mutate "nibble carry from bit 5" \
  's{a64_ubfx\(A64_X11, A64_X11, 4, 1\)}{a64_ubfx(A64_X11, A64_X11, 5, 1)}'
mutate "32-bit flags taken at 64 bits" \
  's{put_flags_inline\(b, fn, o->fneed, size == 4\)}{put_flags_inline(b, fn, o->fneed, false)}'
mutate "le tested without zf" \
  's{(\Q// zf | sf != of\E.*?put\(b, a64_eor\(A64_X0, A64_X0, A64_X10\)\);)\n\s*put\(b, a64_ubfx\(A64_X10, A64_X9, 6, 1\)\);\n\s*put\(b, a64_orr\(A64_X0, A64_X0, A64_X10\)\);}{$1}s'
# in-line memory accesses
mutate "region check inclusive, first entry" \
  's{put_patch_bcond\(b, hit, A64_CC\)}{put_patch_bcond(b, hit, A64_LS)}'
mutate "region check inclusive, second entry" \
  's{put_patch_bcond\(b, slow, A64_CS\)}{put_patch_bcond(b, slow, A64_HI)}'
mutate "mprotect keeps the region cache" \
  's{(if \(!out\) return -1;)\n    forget\(as\);}{$1}' src/as.c
mutate "in-line store not logged" \
  's{if \(b->check\) \{}{if (0) \{}'
mutate "in-line 32-bit load takes 64" \
  's{case 4:  put\(b, a64_ldr_w\(A64_X0, A64_X1, 0\)\);}{case 4:  put(b, a64_ldr(A64_X0, A64_X1, 0));}'
mutate "in-line 32-bit store writes 64" \
  's{case 4:  put\(b, a64_str_w\(A64_X2, A64_X1, 0\)\);}{case 4:  put(b, a64_str(A64_X2, A64_X1, 0));}'
# chaining blocks
mutate "chained exit ignores the limit" \
  's{if \(!b->full\) b->out\[over\] = a64_bcond\(A64_CS, b->n - over\);}{if (!b->full) b->out[over] = A64_NOP;}'
mutate "block counts one too many" \
  's{a64_add_imm\(A64_X9, A64_X9, \(uint32_t\)count\)}{a64_add_imm(A64_X9, A64_X9, (uint32_t)count + 1)}'
mutate "chained branch skips the push" \
  's{words\[b\.exits\[i\]\.slot\] = a64_b\(\(int32_t\)\(\(uint32_t \*\)to - slot\)\);}{words[b.exits[i].slot] = a64_b((int32_t)((uint32_t *)to - slot) + 1);}'
mutate "waiting exits patched to the wrong block" \
  's{if \(j->pending\[i\]\.target != rip\) \{ i\+\+; continue; \}}{if (j->pending[i].target == rip) { i++; continue; }}'
# XMM lanes kept in d8..d15
mutate "kept lane not updated by a result" \
  's{    if \(dbl\)            put\(b, a64_fmov_dd\(xc_alloc\(b, x\), d\)\);\n}{}'
mutate "kept lane survives a load from memory" \
  's{if \(!store\) xc_forget\(b, o->xreg\);}{}'
mutate "kept andnot from swapped operands" \
  's{a64_vop8\(VOP_BIC, cd, cs, cd\)}{a64_vop8(VOP_BIC, cd, cd, cs)}'
mutate "eviction keeps the old mapping" \
  's{        b->xc\[b->xowner\[k\] - 1\] = 0;\n}{}'
mutate "single result replaces the whole lane" \
  's{else if \(b->xc\[x\]\)  put\(b, a64_ins_s0\(xc_reg\(b, x\), d\)\);}{else if (b->xc[x])  put(b, a64_fmov_dd(xc_reg(b, x), d));}'
mutate "copy leaves the destination's lane" \
  's{    if \(c < 0\) \{ xc_forget\(b, to\); return; \}}{    if (c < 0) return;}'
mutate "kept lanes not saved across a call" \
  's{    for \(int k = 0; k < 8; k\+\+\) if \(b->xowner\[k\]\) put\(b, a64_push_d\(XC_BASE \+ k\)\);\n}{}; s{    for \(int k = 7; k >= 0; k--\) if \(b->xowner\[k\]\) put\(b, a64_pop_d\(XC_BASE \+ k\)\);\n}{}'
# shifts by a constant, in line
mutate "in-line shr made arithmetic" \
  's{if \(o->ext == 5\)      put\(b, a64_lsr_imm}{if (o->ext == 5)      put(b, a64_asr_imm}'
mutate "in-line 32-bit shift done at 64" \
  's{bool w = \(o->size == 4\);\n            if \(o->ext}{bool w = false;\n            if (o->ext}'
mutate "in-line shift when its flags are read" \
  's{if \(!o->by_cl && o->size != 1 && !o->fneed\) \{}{if (!o->by_cl && o->size != 1) \{}'
# calls into native code from compiled code
mutate "native call made under -J too" \
  's{if \(c->jit_check \|\| rsd_stub_index}{if (rsd_stub_index}' src/cpu.c
mutate "native call leaves for the stub again" \
  's{    run_import\(c\);\n    return c->rip;}{    run_import(c);\n    return target;}' src/cpu.c
# exits to addresses known only when they happen
mutate "indirect exit enters without comparing" \
  's{    int miss = b->n;\n    put\(b, a64_bcond\(A64_NE, 0\)\);}{    int miss = b->n;\n    put(b, A64_NOP);}; s{        b->out\[miss\] = a64_bcond\(A64_NE, b->n - miss\);\n}{}'
mutate "indirect exit ignores the limit" \
  's{        b->out\[over\] = a64_bcond\(A64_CS, b->n - over\);\n}{        b->out[over] = A64_NOP;\n}'
mutate "long nop one byte short" \
  's{    if \(mod == 1\) n \+= 1;}{    if (mod == 1) n += 0;}'
# SSE4.1
mutate "blendvpd takes the source where the mask is clear" \
  's{    put\(b, a64_bic\(A64_X1, A64_X1, A64_X6\)\);\n        put\(b, a64_and\(A64_X4, A64_X4, A64_X6\)\);}{    put(b, a64_and(A64_X1, A64_X1, A64_X6));\n        put(b, a64_bic(A64_X4, A64_X4, A64_X6));}'
mutate "blendvpd masks the high lane with the low" \
  's{put\(b, a64_asr_imm\(A64_X7, A64_X7, 63, false\)\);}{put(b, a64_asr_imm(A64_X7, A64_X6, 63, false));}'
mutate "false 32-bit cmov keeps the top half" \
  's{        if \(o->size == 4\) put\(b, a64_mov_w\(A64_X3, A64_X3\)\);\n        put\(b, a64_str\(A64_X3, CPU, off_r\(o->reg\)\)\);\n        return;}{        put(b, a64_str(A64_X3, CPU, off_r(o->reg)));\n        return;}'
mutate "cmov condition inverted" \
  's{put\(b, a64_csel\(A64_X3, A64_X2, A64_X1, \(o->cc & 1\) \? A64_EQ : A64_NE\)\);}{put(b, a64_csel(A64_X3, A64_X2, A64_X1, (o->cc & 1) ? A64_NE : A64_EQ));}'
mutate "setcc inverted" \
  's{o->cc = op2 & 0xF;}{o->cc = (op2 & 0xF) ^ 1;}'

restore
rebuild
after=$(check)
printf '  %-34s %s\n' "restored compiler" "$after"
[ "$after" = agree ] || fail=1

[ $fail = 0 ] && echo "every mutation was caught" || echo "FAILURES"
exit $fail
