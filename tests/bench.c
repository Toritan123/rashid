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
// Four shapes of work, each isolating a different cost:
//   int    pure interpretation - decode, dispatch, flags
//   mem    loads and stores, so the permission checks on every access
//   flt    scalar double, where one guest instruction does more work
//   hash   shifts, multiplies and byte loads - hashing, decoding, strings
//   call   calls and returns, which every real program is made of
//   goto   a threaded interpreter: every jump goes through a register
//   thunk  crossing into native libSystem, where rashid barely interprets
//
// Usage: bench <int|mem|flt|hash|call|goto|thunk> <iterations>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static long integer_work(long n) {
    long a = 1, b = 0;
    for (long i = 0; i < n; i++) { long t = a + b; b = a; a = t & 0xffffff; }
    return a + b;
}

static long memory_work(long n) {
    static long buf[4096];
    long s = 0;
    for (long i = 0; i < n; i++) { buf[i & 4095] = i; s += buf[(i * 7) & 4095]; }
    return s;
}

static double float_work(long n) {
    double x = 1.0, s = 0;
    for (long i = 0; i < n; i++) {
        x = x * 1.0000001 + 0.5; s += x * 0.5; if (x > 1e6) x = 1.0;
    }
    return s;
}

// The shape of most real integer code, and the shape the first block
// compiler could not touch: a shift, a multiply and a byte in memory.
static long hash_work(long n) {
    static unsigned char buf[256];
    for (int i = 0; i < 256; i++) buf[i] = (unsigned char)(i * 131 + 7);
    unsigned long h = 0xcbf29ce484222325UL;
    for (long i = 0; i < n; i++) {
        h = (h ^ buf[i & 255]) * 0x100000001b3UL;
        h ^= h >> 29;
        buf[(i * 7) & 255] = (unsigned char)(h >> 11);
    }
    return (long)(h & 0x7fffffff);
}

// Recursion the compiler cannot flatten: every call returns to an address
// only known when it happens.
__attribute__((noinline)) static long fib(long k) {
    return k < 2 ? k : fib(k - 1) + fib(k - 2);
}

static long call_work(long n) {
    long s = 0;
    for (long i = 0; i < n / 20; i++) s += fib(10 + (i & 1));
    return s;
}

// The way interpreters dispatch: each handler ends by jumping through a table
// to the next, so the loop is made of nothing but indirect jumps. Even the
// end is chosen through the table, without a branch, so that no exit in the
// loop goes to an address known in advance.
static long goto_work(long n) {
    static const unsigned char prog[16] = { 0, 1, 2, 0, 3, 1, 2, 3, 0, 2, 1, 3, 3, 0, 1, 2 };
    static void *const op[5] = { &&op_add, &&op_mul, &&op_xor, &&op_shr, &&done };
    long acc = 1, i = 0, m;
    if (n <= 0) return 0;
#define NEXT i++; m = (i - n) >> 63; goto *op[((long)prog[i & 15] & m) | (4 & ~m)]
    goto *op[prog[0]];
op_add: acc += i;               NEXT;
op_mul: acc *= 3;               NEXT;
op_xor: acc ^= i << 3;          NEXT;
op_shr: acc = (acc >> 1) + 7;   NEXT;
#undef NEXT
done:
    return acc & 0x7fffffff;
}

static long thunk_work(long n) {
    static char buf[64];
    long s = 0;
    // The string has to change or the compiler folds strlen away.
    for (long i = 0; i < n; i++) { buf[i & 31] = (char)(97 + (i & 7)); s += (long)strlen(buf); }
    return s;
}

int main(int argc, char **argv) {
    long n = argc > 2 ? atol(argv[2]) : 1000000;
    const char *w = argc > 1 ? argv[1] : "int";
    if (!strcmp(w, "int"))        printf("%ld\n", integer_work(n));
    else if (!strcmp(w, "mem"))   printf("%ld\n", memory_work(n));
    else if (!strcmp(w, "flt"))   printf("%.3f\n", float_work(n));
    else if (!strcmp(w, "hash"))  printf("%ld\n", hash_work(n));
    else if (!strcmp(w, "call"))  printf("%ld\n", call_work(n));
    else if (!strcmp(w, "goto"))  printf("%ld\n", goto_work(n));
    else if (!strcmp(w, "thunk")) printf("%ld\n", thunk_work(n));
    else { fprintf(stderr, "usage: bench <int|mem|flt|hash|call|goto|thunk> <iterations>\n"); return 2; }
    return 0;
}
