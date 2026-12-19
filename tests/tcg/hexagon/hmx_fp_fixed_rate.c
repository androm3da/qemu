/*
 * HMX FP16 before v73 on a core that reduces one product at a time.
 *
 * The accumulator is fixed point there, and checked for overflow after each
 * pair of input channels, or after each channel at that rate.  Random data
 * and bias, so that some accumulators do overflow.  The expected signatures
 * were recorded with hexagon-sim on v69na and v69nc.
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
#define NSEEDS    100

static uint16_t act[ACT_SIZE] __attribute__((aligned(2048)));
static uint16_t wei[WEI_SIZE] __attribute__((aligned(2048)));
static uint32_t bias[64] __attribute__((aligned(256)));
static uint8_t out[OUT_SIZE] __attribute__((aligned(2048)));

static uint32_t lcg(uint32_t *state)
{
    *state = *state * 1664525u + 1013904223u;
    return *state >> 8;
}

static uint16_t rand_fp16(uint32_t *state)
{
    uint32_t r = lcg(state);
    /* Any exponent: there are no Inf and NaN before v73 */
    return r;
}

/* One FP16 multiply of random data with a random bias, converted back */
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
    for (int i = 0; i < 64; i++) {
        bias[i] = (lcg(&state) << 16) ^ lcg(&state);
    }
    memset(out, 0, sizeof(out));

    asm volatile(".word 0xa6e0c013    /* mxclracc.hf */\n" : : : "memory");
    asm volatile("r6 = %0\n"
                 ".word 0x9206c3fe    /* bias=mxmem2(r6) */\n"
                 : : "r"(bias) : "r6", "memory");
    asm volatile("r2 = %0\n"
                 "r3 = #0x7c\n"
                 "r4 = %1\n"
                 "r5 = #0x7ff\n"
                 ".word 0x920243e4    /* activation.hf=mxmem(r2,r3) */\n"
                 ".word 0x9204e5ef    /* weight.hf=mxmem(r4,r5) */\n"
                 : : "r"(act), "r"(wei) : "r2", "r3", "r4", "r5", "memory");
    asm volatile("r8 = %0\n"
                 "r9 = #0\n"
                 ".word 0xa6e8e904    /* mxmem(r8,r9):after.hf=acc */\n"
                 : : "r"(out) : "r8", "r9", "memory");

    for (int i = 0; i < OUT_SIZE / 4; i++) {
        sig = (sig ^ ((const uint32_t *)out)[i]) * 16777619u;
    }
    return sig;
}

static uint32_t run(void)
{
    uint32_t sig = 0;

    for (uint32_t seed = 1; seed <= NSEEDS; seed++) {
        sig = (sig << 3 | sig >> 29) ^ run_one(seed);
    }
    return sig;
}

int main(void)
{
    check32(run(), EXPECT);

    puts(err ? "FAIL" : "PASS");
    return err ? 1 : 0;
}
