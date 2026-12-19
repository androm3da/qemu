/*
 * HMX FP16 with fewer weights than activation channels, for the cores that
 * reduce 1, 2, 4 or 8 products at a time.
 *
 * The weights of a core that does less than 8 are loaded up to a multiple
 * of 4 channels, the rest zeros that count as in range, and a batch whose
 * first channel is in range is multiplied whole.  A zero weight times an
 * infinity is a NaN, so which channels are multiplied shows in the result.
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

static uint16_t act[ACT_SIZE] __attribute__((aligned(2048)));
static uint16_t wei[WEI_SIZE] __attribute__((aligned(128)));
static uint32_t bias[32] __attribute__((aligned(128)));
static uint8_t out[OUT_SIZE] __attribute__((aligned(2048)));

/*
 * One FP16 multiply of ones by a single infinity in the activation, with
 * Inf and NaN enabled, converted to FP16 and folded into a signature.  The
 * weights are one vector, so two input channels.  The infinity in a channel
 * without a weight gives a NaN only if the multiply of that channel is
 * done, by a zero weight.
 */
static uint32_t run_one(int inf_index)
{
    uint32_t sig = 0;

    for (int i = 0; i < ACT_SIZE; i++) {
        act[i] = i == inf_index ? 0x7c00 : 0x3c00;
    }
    for (int i = 0; i < WEI_SIZE; i++) {
        wei[i] = 0x3c00;
    }
    for (int i = 0; i < 32; i++) {
        bias[i] = 0x3c00;
    }
    memset(out, 0, sizeof(out));

    asm volatile(".word 0xa6e0c013    /* mxclracc.hf */\n" : : : "memory");
    asm volatile("r8 = %0\n"
                 ".word 0x9208c3ff    /* bias=mxmem(r8) */\n"
                 : : "r"(bias) : "r8", "memory");
    asm volatile("r2 = %0\n"
                 "r3 = #0x7c\n"
                 "r4 = %1\n"
                 "r5 = #0x7f\n"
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

static uint32_t run(void)
{
    /* Both Inf and NaN enabled */
    asm volatile("r6 = usr\n"
                 "r6 = setbit(r6, #20)\n"
                 "r6 = setbit(r6, #21)\n"
                 "usr = r6\n"
                 : : : "r6");

    /*
     * Input channel 2, the first one that has no weight, and 6, which
     * the multiply of 8 channels reaches but that of 4 does not.
     */
    return run_one(4) * 31 + run_one(12);
}

int main(void)
{
    check32(run(), EXPECT);

    puts(err ? "FAIL" : "PASS");
    return err ? 1 : 0;
}
