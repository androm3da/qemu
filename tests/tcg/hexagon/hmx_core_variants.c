/*
 * HMX floating point on the variants of a core.
 *
 * Cores of one version differ in the HMX floating point datapath: the range
 * of the accumulator exponent (without BF16 it is narrower), the width of the
 * accumulator integer part, and how many products are added at a time.  The
 * "hmx-bf16", "hmx-fp-acc-int" and "hmx-fp-rate" CPU properties select them.
 * The expected signatures were recorded with hexagon-sim on the cores each
 * variant stands for.
 *
 * Copyright (c) Qualcomm Technologies, Inc. and/or its subsidiaries.
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include <stdint.h>
#include <stdio.h>
#include <string.h>

int err;

#include "hex_test.h"

#define ACT_SIZE  1024
#define WEI_SIZE  1024
#define OUT_SIZE  2048
#define NSEEDS    200

static uint16_t act[ACT_SIZE] __attribute__((aligned(2048)));
static uint16_t wei[WEI_SIZE] __attribute__((aligned(128)));
static uint32_t bias[64] __attribute__((aligned(128)));
static uint8_t out[OUT_SIZE] __attribute__((aligned(2048)));

/*
 * One matrix multiply of random FP16 data with a random bias, converted back
 * to FP16.  The result is folded into a signature.
 */
static uint32_t lcg(uint32_t *state)
{
    *state = *state * 1664525u + 1013904223u;
    return *state >> 8;
}

static uint16_t rand_fp16(uint32_t *state)
{
    uint32_t r = lcg(state);
    /* Finite values over the whole exponent range */
    uint32_t exp = 1 + (r >> 10) % 30;

    return (r & 0x8000) | (exp << 10) | (r & 0x3ff);
}

static uint32_t run_one(uint32_t seed)
{
    uint32_t state = seed;
    uint32_t sig = 0;

    for (int i = 0; i < ACT_SIZE; i++) {
        act[i] = rand_fp16(&state);
    }
    for (int i = 0; i < WEI_SIZE; i++) {
        wei[i] = rand_fp16(&state);
    }
    for (int i = 0; i < 32; i++) {
        bias[i] = (lcg(&state) << 16) ^ lcg(&state);
    }
    memset(out, 0, OUT_SIZE);

    asm volatile(".word 0xa6e0c013    /* mxclracc.hf */\n" : : : "memory");
    asm volatile("r8 = %0\n"
                 ".word 0x9208c3ff    /* bias=mxmem(r8) */\n"
                 : : "r"(bias) : "r8", "memory");
    asm volatile("r2 = %0\n"
                 "r3 = #0x7c\n"
                 "r4 = %1\n"
                 "r5 = #0xffff\n"
                 ".word 0x920243e4    /* activation.hf=mxmem(r2,r3) */\n"
                 ".word 0x9204e5ef    /* weight.hf=mxmem(r4,r5) */\n"
                 : : "r"(act), "r"(wei) : "r2", "r3", "r4", "r5", "memory");
    asm volatile("r9 = #0\n"
                 ".word 0xa6e9da10    /* cvt.hf=acc(r9) */\n"
                 : : : "r9", "memory");
    asm volatile("r6 = %0\n"
                 "r7 = #0\n"
                 ".word 0xa6e6c718    /* mxmem(r6,r7)=cvt */\n"
                 : : "r"(out) : "r6", "r7", "memory");

    for (int i = 0; i < OUT_SIZE / 4; i++) {
        sig = (sig ^ ((const uint32_t *)out)[i]) * 16777619u;
    }
    return sig;
}

static uint32_t run_all(void)
{
    uint32_t sig = 0;

    for (uint32_t seed = 1; seed <= NSEEDS; seed++) {
        sig = (sig << 3 | sig >> 29) ^ run_one(seed);
    }
    return sig;
}

/*
 * Bias registers holding arbitrary bits, converted without a multiply.
 */
static const uint32_t bias_bits[64] = {
    0x3ce4b9ba,
    0x38c93809,
    0xad13bdd3,
    0x3f3c31b7,
    0x317dae23,
    0x4947b12a,
    0xca38b58f,
    0xc44533f0,
    0xb45bb930,
    0x31a62def,
    0x36e8b9ac,
    0x487dc87b,
    0x35973d21,
    0xb1232d07,
    0xcb2a36a8,
    0x39b8bcef,
    0xc309b6f1,
    0x484e44ef,
    0x41d13ef1,
    0x336cbe5f,
    0xc35dbe49,
    0xae363ee2,
    0xcb8045d5,
    0xc7c5b318,
    0xc733c9c8,
    0xc424446d,
    0xc918c850,
    0xbbf74882,
    0xb531b8cd,
    0xb1d1369b,
    0x34842d52,
    0xb4bcc581,
    0xc476cba5,
    0x2f58b18f,
    0xbc59c579,
    0x4971ac18,
    0xc59530bb,
    0xb0953ce0,
    0xfc00b8f0,
    0x4ac63f14,
    0xbb7d3080,
    0x434e4006,
    0x316ccabd,
    0xc2ebb8bf,
    0x3004c743,
    0xc42147b4,
    0x3441c892,
    0x468e3302,
    0x323fb9ac,
    0x3e59464a,
    0xb06139bb,
    0x48894014,
    0xc79c32c3,
    0x3441b7ef,
    0xb2373a03,
    0x414d4aff,
    0x4197bcc1,
    0xc770b3b2,
    0x35b53225,
    0x463b3226,
    0x43fc3f53,
    0xcb462c71,
    0xbe593f78,
    0xbfb1c368
};

static uint32_t run_bias(void)
{
    uint32_t sig = 0;

    for (int i = 0; i < 64; i++) {
        bias[i] = bias_bits[i];
    }
    memset(out, 0, OUT_SIZE);
    asm volatile("r6 = %0\n"
                 ".word 0x9206c3fe    /* bias=mxmem2(r6) */\n"
                 : : "r"(bias) : "r6", "memory");
    asm volatile("r7 = #0xff\n"
                 ".word 0xa6e7da10    /* cvt.hf=acc(r7) */\n"
                 : : : "r7", "memory");
    asm volatile("r8 = %0\n"
                 "r9 = #0\n"
                 ".word 0xa6e8c919    /* mxmem(r8,r9):cm=cvt */\n"
                 : : "r"(out) : "r8", "r9", "memory");

    for (int i = 0; i < OUT_SIZE / 4; i++) {
        sig = (sig ^ ((const uint32_t *)out)[i]) * 16777619u;
    }
    return sig;
}

int main(void)
{
    check32(run_all(), EXPECT_MATMUL);
    check32(run_bias(), EXPECT_BIAS);

    puts(err ? "FAIL" : "PASS");
    return err ? 1 : 0;
}
