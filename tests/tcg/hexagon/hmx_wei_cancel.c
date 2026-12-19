/*
 * An HMX multiply whose weight range register has its top bit set is
 * cancelled, for floating point and fixed point.
 *
 * Copyright (c) Qualcomm Technologies, Inc. and/or its subsidiaries.
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include <stdint.h>
#include <stdio.h>
#include <string.h>

int err;

#include "hex_test.h"

#define FP_ACT_SIZE   1024
#define FP_OUT_SIZE   2048
#define FXP_ACT_SIZE  2048
#define FXP_WEI_SIZE  1024
#define FXP_OUT_SIZE  2048

static uint16_t fp_act[FP_ACT_SIZE] __attribute__((aligned(2048)));
static uint16_t fp_wei[FP_ACT_SIZE] __attribute__((aligned(128)));
static uint32_t fp_bias[32] __attribute__((aligned(128)));
static uint8_t fp_out[FP_OUT_SIZE] __attribute__((aligned(2048)));
static uint8_t fxp_act[FXP_ACT_SIZE] __attribute__((aligned(2048)));
static uint8_t fxp_wei[FXP_WEI_SIZE] __attribute__((aligned(128)));
static uint32_t fxp_bias[32] __attribute__((aligned(128)));
static uint8_t fxp_out[FXP_OUT_SIZE] __attribute__((aligned(2048)));

/*
 * A weight range register with its top bit set cancels the multiply: nothing
 * is added to the accumulator.  A second multiply with such a range after
 * the first must leave the first one's result alone.
 */
#define FP16_ONE   0x3c00
/* 32.0 as FP16: one result per spatial position and output channel */
#define FP16_32    0x5000
#define FXP_BYTE   30     /* 32 channels of 3 * 5, as for hmx_fxp */
/* A negative range, small enough to stay in the page */
#define CANCEL     0xffffff80u

static void fp_multiply(uint32_t range)
{
    asm volatile("r2 = %0\n"
                 "r3 = #0x7c\n"
                 "r4 = %1\n"
                 "r5 = %2\n"
                 ".word 0x920243e4    /* activation.hf=mxmem(r2,r3) */\n"
                 ".word 0x9204e5ef    /* weight.hf=mxmem(r4,r5) */\n"
                 : : "r"(fp_act), "r"(fp_wei), "r"(range)
                 : "r2", "r3", "r4", "r5", "memory");
}

static void test_fp(void)
{
    const uint16_t *res = (const uint16_t *)fp_out;

    for (int i = 0; i < FP_ACT_SIZE; i++) {
        fp_act[i] = FP16_ONE;
        fp_wei[i] = FP16_ONE;
    }
    for (int i = 0; i < 32; i++) {
        fp_bias[i] = FP16_ONE;
    }
    memset(fp_out, 0xff, sizeof(fp_out));

    asm volatile(".word 0xa6e0c013    /* mxclracc.hf */\n" : : : "memory");
    asm volatile("r8 = %0\n"
                 ".word 0x9208c3ff    /* bias=mxmem(r8) */\n"
                 : : "r"(fp_bias) : "r8", "memory");
    fp_multiply(0x7ff);
    fp_multiply(CANCEL);
    asm volatile("r9 = #0\n"
                 ".word 0xa6e9da10    /* cvt.hf=acc(r9) */\n"
                 : : : "r9", "memory");
    asm volatile("r6 = %0\n"
                 "r7 = #0\n"
                 ".word 0xa6e6c718    /* mxmem(r6,r7)=cvt */\n"
                 : : "r"(fp_out) : "r6", "r7", "memory");

    for (int i = 0; i < FP_OUT_SIZE / 2; i++) {
        check32(res[i], FP16_32);
    }
}

static void test_fxp(void)
{
    memset(fxp_act, 3, sizeof(fxp_act));
    memset(fxp_wei, 5, sizeof(fxp_wei));
    for (int i = 0; i < 32; i++) {
        fxp_bias[i] = 0x5000;
    }
    memset(fxp_out, 0xff, sizeof(fxp_out));

    asm volatile(".word 0xa6e0c011    /* mxclracc */\n" : : : "memory");
    asm volatile("r8 = %0\n"
                 ".word 0x9208c3ff    /* bias=mxmem(r8) */\n"
                 : : "r"(fxp_bias) : "r8", "memory");
    for (int pass = 0; pass < 2; pass++) {
        asm volatile("r2 = %0\n"
                     "r3 = #0x7c\n"
                     "r4 = %1\n"
                     "r5 = %2\n"
                     ".word 0x920243ec    /* activation.ub=mxmem(r2,r3) */\n"
                     ".word 0x9204e5e0    /* weight.b=mxmem(r4,r5) */\n"
                     : : "r"(fxp_act), "r"(fxp_wei),
                         "r"(pass ? CANCEL : 0x3ff)
                     : "r2", "r3", "r4", "r5", "memory");
    }
    asm volatile("r6 = %0\n"
                 "r7 = #0\n"
                 ".word 0xa6e6c704    /* mxmem(r6,r7):after:sat.ub=acc */\n"
                 : : "r"(fxp_out) : "r6", "r7", "memory");

    for (int i = 0; i < FXP_OUT_SIZE; i++) {
        check32(fxp_out[i], FXP_BYTE);
    }
}

int main(void)
{
    test_fp();
    test_fxp();

    puts(err ? "FAIL" : "PASS");
    return err ? 1 : 0;
}
