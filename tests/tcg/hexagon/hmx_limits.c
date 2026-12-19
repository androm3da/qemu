/*
 * How much of a :deep activation one multiply sums.  A crouton holds 32 input
 * channels.  A fixed-point multiply sums at most 64 croutons.  A floating point
 * one reads at most 32 croutons and sums at most 1024 channels between its
 * filter taps.  The crouton count, from Rt[31:11], is 8 bits wide: 256
 * croutons is none.
 *
 * Rs[6:2] of an FP16 activation is the first channel of the first crouton and
 * Rt[6:2] the last channel of the last one.
 *
 * Copyright (c) Qualcomm Technologies, Inc. and/or its subsidiaries.
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include <stdint.h>
#include <stdio.h>
#include <string.h>

int err;

#include "hex_test.h"

#define CROUTON      2048
#define CROUTONS     66
#define FP16_ONE     0x3c00

/* Offsets into the arena */
#define BIAS_OFF     0
#define OUT_OFF      0x800
#define WEI_OFF      0x1000
#define ACT_OFF      (WEI_OFF + CROUTONS * CROUTON)
#define ARENA_SIZE   (ACT_OFF + CROUTONS * CROUTON)

static uint8_t arena[ARENA_SIZE] __attribute__((aligned(2048)));

#define bias ((uint32_t *)(arena + BIAS_OFF))
#define out  (arena + OUT_OFF)
#define wei  (arena + WEI_OFF)
#define act  (arena + ACT_OFF)

/* Rt of a :deep activation load of @n croutons, the last up to @stop */
#define ACT_RT_STOP(n, stop)    ((((n) - 1) << 11) | ((stop) << 2))
#define ACT_RT(n)               ACT_RT_STOP(n, 31)

/* Rs offsets: the first channel, and the filter position in x */
#define START(ch)    ((ch) << 2)
#define TWO_TAPS     2
#define TAPS_23      0x580
#define WEI_RT       (CROUTONS * CROUTON - 1)

static void load_bias(uint32_t low32)
{
    for (int i = 0; i < 32; i++) {
        bias[i] = low32;
    }
    asm volatile("r8 = %0\n"
                 ".word 0x9208c3ff    /* bias=mxmem(r8) */\n"
                 : : "r"(bias) : "r8", "memory");
}

/* FP16 multiply from @xoff with activation @rt; returns the sum at out[@at] */
static uint16_t run_fp_rt(uint32_t rt, int xoff, int at)
{
    load_bias(FP16_ONE);        /* scale 1.0 */
    asm volatile(".word 0xa6e0c013    /* mxclracc.hf */\n"
                 "r2 = %0\n"
                 "r3 = %1\n"
                 "r4 = %2\n"
                 "r5 = %3\n"
                 "{\n"
                 ".word 0x920243e2    /* activation.hf:deep */\n"
                 ".word 0x9204e5ef    /* weight.hf=mxmem(r4,r5) */\n"
                 "}\n"
                 "r9 = #0\n"
                 ".word 0xa6e9da10    /* cvt.hf=acc(r9) */\n"
                 "r6 = %4\n"
                 "r7 = #0\n"
                 ".word 0xa6e6c718    /* mxmem(r6,r7)=cvt */\n"
                 : : "r"(act + xoff), "r"(rt), "r"(wei), "r"(WEI_RT), "r"(out)
                 : "r2", "r3", "r4", "r5", "r6", "r7", "r9", "memory");
    return ((uint16_t *)out)[at];
}

/* The same with @n croutons, all of their channels up to the last */
static uint16_t run_fp(int n, int xoff, int at)
{
    return run_fp_rt(ACT_RT(n), xoff, at);
}

/* Fixed-point multiply of @n croutons; returns the first output byte */
static uint8_t run_fxp(int n)
{
    load_bias(0x5000);
    asm volatile(".word 0xa6e0c011    /* mxclracc */\n"
                 "r2 = %0\n"
                 "r3 = %1\n"
                 "r4 = %2\n"
                 "r5 = %3\n"
                 "{\n"
                 ".word 0x920243e0    /* activation.ub:deep */\n"
                 ".word 0x9204e5e0    /* weight.b=mxmem(r4,r5) */\n"
                 "}\n"
                 "r6 = %4\n"
                 "r7 = #0\n"
                 ".word 0xa6e6c704    /* mxmem(r6,r7):after:sat.ub=acc */\n"
                 : : "r"(act), "r"(ACT_RT(n)), "r"(wei), "r"(WEI_RT), "r"(out)
                 : "r2", "r3", "r4", "r5", "r6", "r7", "memory");
    return out[0];
}

static void test_fp(void)
{
    uint16_t *a = (uint16_t *)act, *w = (uint16_t *)wei;

    for (int i = 0; i < CROUTONS * CROUTON / 2; i++) {
        a[i] = FP16_ONE;
        w[i] = FP16_ONE;
    }

    /* 32 products of one from each crouton, as FP16 */
    check32(run_fp(1, 0, 0), 0x5000);       /* 32.0 */
    check32(run_fp(31, 0, 0), 0x63c0);      /* 992.0 */
    check32(run_fp(32, 0, 0), 0x6400);      /* 1024.0 */
    check32(run_fp(33, 0, 0), 0x6400);
    check32(run_fp(64, 0, 0), 0x6400);
    check32(run_fp(256, 0, 0), 0);
    check32(run_fp(257, 0, 0), 0x5000);
    /* Two taps in x, one of which reaches out[2]: 16 croutons for each */
    check32(run_fp(15, 2, 2), 0x5f80);      /* 480.0 */
    check32(run_fp(64, 2, 2), 0x6000);      /* 512.0 */

    /* Channels before the start are not made up from a 33rd crouton */
    check32(run_fp(40, START(8), 0), 0x63f0);               /* 1016.0 */
    check32(run_fp(40, START(24), 0), 0x63d0);              /* 1000.0 */
    /* The 32nd crouton read is the last, and ends at the stop channel */
    check32(run_fp_rt(ACT_RT_STOP(40, 19), 0, 0), 0x63e8);  /* 1012.0 */
    /*
     * With two taps the 1024 are reached first: out[1] has both of them,
     * out[0] one, which gets 8 channels of the 17th crouton.
     */
    check32(run_fp(40, START(8) | TWO_TAPS, 1), 0x6400);    /* 1024.0 */
    check32(run_fp(40, START(8) | TWO_TAPS, 0), 0x6010);    /* 520.0 */
    /*
     * 23 taps of 32 + 9 channels, rounded to 12.  From v75 the rest of the
     * last batch of 8 is multiplied by zero, which counts towards the 1024.
     * out[961] has all of the taps.
     */
#if __HEXAGON_ARCH__ < 75
    check32(run_fp_rt(ACT_RT_STOP(2, 8), TAPS_23, 961), 0x63e8);  /* 1012.0 */
#else
    check32(run_fp_rt(ACT_RT_STOP(2, 8), TAPS_23, 961), 0x6370);  /* 952.0 */
#endif
}

static void test_fxp(void)
{
    memset(wei, 5, CROUTONS * CROUTON);

    /* Only the last crouton that counts, then only the first that does not */
    memset(act, 0, CROUTONS * CROUTON);
    memset(act + 63 * CROUTON, 3, CROUTON);
    check32(run_fxp(CROUTONS), 0x1e);

    memset(act, 0, CROUTONS * CROUTON);
    memset(act + 64 * CROUTON, 3, CROUTON);
    check32(run_fxp(CROUTONS), 0);

    memset(act, 3, CROUTONS * CROUTON);
    check32(run_fxp(512), 0);
    check32(run_fxp(513), 0x1e);
}

int main(void)
{
    test_fp();
    test_fxp();

    puts(err ? "FAIL" : "PASS");
    return err ? 1 : 0;
}
