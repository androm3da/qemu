/*
 * HMX fixed-point convert before v73.  The shifted accumulator is scaled as an
 * unsigned value, and the bias registers hold fewer fields than later.
 *
 * Copyright (c) Qualcomm Technologies, Inc. and/or its subsidiaries.
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include <stdint.h>
#include <stdio.h>
#include <string.h>

int err;

#include "hex_test.h"

#define TILE 2048
#define CHANNELS 32
/* Activation spatial mask YYYXX: the usual Rt of a store */
#define RT_SM (0xeu << 7)

static uint8_t act[TILE] __attribute__((aligned(TILE)));
static uint8_t wei[TILE] __attribute__((aligned(TILE)));
static uint32_t bias[2 * CHANNELS] __attribute__((aligned(256)));
static uint8_t out[TILE] __attribute__((aligned(TILE)));

/* The bias word: exponent and the fraction of a scale 1.frac */
#define BIAS(exp, frac) (((uint32_t)(exp) << 10) | (frac))
/* Round half up instead of truncating */
#define RND (1u << 22)
/* Every bit that means something only from v73 */
#define IGNORED 0xffbf8000u

/*
 * Every accumulator is 100 * 100 * 32 = 320000.  The input bias in the high
 * word then selects the value that each channel converts.
 */
static const struct {
    uint32_t lo;
    int32_t hi;
} B[CHANNELS] = {
    { BIAS(8, 0), 0 },
    { BIAS(8, 0x155), -640000 },            /* negative */
    { BIAS(8, 0x155) | IGNORED, -640000 },
    { BIAS(8, 0x155) | RND, -640000 },
    { BIAS(8, 0x155), 400000 },
    { BIAS(8, 0x155) | RND, 400000 },
    { BIAS(13, 0x3ff), 0 },                 /* the product overflows */
    { BIAS(14, 0), 0 },                     /* the shift overflows */
    { BIAS(31, 0x3ff), 0 },
    { BIAS(0, 0), 0x7fffffff },             /* past a signed 32 bits */
    { BIAS(12, 0x200), -325000 },
    { BIAS(12, 0x200), -320000 },
};

#define CASES 12

/* Multiply the input channels from first to last */
static void matmul_range(uint32_t first, uint32_t last)
{
    register uint32_t r0 asm("r0") = (uint32_t)bias;

    for (int c = 0; c < CHANNELS; c++) {
        bias[c] = B[c].lo;
        bias[c + CHANNELS] = B[c].hi;
    }
    asm volatile(".word 0x9200c3fe    /* bias = mxmem2(r0) */\n"
                 ".word 0xa6e0c011    /* mxclracc */\n"
                 : : "r"(r0) : "memory");

    register uint32_t a asm("r0") = (uint32_t)act + (first << 2);
    register uint32_t art asm("r1") = RT_SM | (last << 2);
    register uint32_t w asm("r2") = (uint32_t)wei;
    register uint32_t wrt asm("r3") = TILE - 1;

    /* { activation.ub = mxmem(r0,r1); weight.b = mxmem(r2,r3) } */
    asm volatile(".word 0x920041ec\n.word 0x9202e3e0\n"
                 : : "r"(a), "r"(art), "r"(w), "r"(wrt) : "memory");
}

static void matmul(void)
{
    matmul_range(0, 31);
}

/* The first result, converted as .uh with a scale of 2^8 */
static uint16_t range_result(uint32_t first, uint32_t last)
{
    register uint32_t r0 asm("r0") = (uint32_t)out;
    register uint32_t r1 asm("r1") = RT_SM;

    matmul_range(first, last);
    memset(out, 0x11, sizeof(out));
    /* mxmem(r0,r1):after.uh = acc:2x1 */
    asm volatile(".word 0xa6e0e10b\n" : : "r"(r0), "r"(r1) : "memory");
    return out[0] | (out[1] << 8);
}

/*
 * A start above the stop is no group convolution: the range is what is left
 * once the two are rounded to multiples of 4, which may be nothing.
 */
static void test_start_above_stop(void)
{
    check16(range_result(0, 31), 0x04e6);
    check16(range_result(7, 5), 0x009c);
    check16(range_result(12, 3), 0x0000);
}

#define STORE(WORD)                                                     \
    do {                                                                \
        register uint32_t r0 asm("r0") = (uint32_t)out;                 \
        register uint32_t r1 asm("r1") = RT_SM;                         \
                                                                        \
        matmul();                                                       \
        memset(out, 0x11, sizeof(out));                                 \
        asm volatile(".word " #WORD "\n" : : "r"(r0), "r"(r1)           \
                     : "memory");                                       \
    } while (0)

/* The first byte of each channel */
static void check_ub(int line, const uint8_t *expect)
{
    for (int c = 0; c < CASES; c++) {
        __check32(line, out[c * 4], expect[c]);
    }
}

/* The first halfword of each result */
static void check_uh(int line, const uint16_t *expect, int n)
{
    for (int c = 0; c < n; c++) {
        __check16(line, out[c * 4] | (out[c * 4 + 1] << 8), expect[c]);
    }
}

#define CHECK_UB(...) \
    check_ub(__LINE__, (const uint8_t[CASES]) { __VA_ARGS__ })
#define CHECK_UH(N, ...) \
    check_uh(__LINE__, (const uint16_t[N]) { __VA_ARGS__ }, N)

static void test_ub(void)
{
    STORE(0xa6e0c106);    /* mxmem(r0,r1):after.ub = acc */
    CHECK_UB(4, 78, 78, 79, 14, 15, 56, 56, 0, 128, 126, 0);
    STORE(0xa6e0c104);    /* mxmem(r0,r1):after:sat.ub = acc */
    CHECK_UB(4, 0, 0, 0, 14, 15, 255, 255, 255, 128, 0, 0);
}

static void test_uh(void)
{
    STORE(0xa6e0e10b);    /* mxmem(r0,r1):after.uh = acc:2x1 */
    CHECK_UH(CASES, 0x04e6, 0x4ec4, 0x4ec4, 0x4ec4, 0x0eab, 0x0eac,
             0x3991, 0x39b8, 0x0000, 0x8004, 0x7ea0, 0x0075);
    STORE(0xa6e0e10a);    /* mxmem(r0,r1):after:sat.uh = acc:2x1 */
    CHECK_UH(CASES, 0x04e6, 0x0000, 0x0000, 0x0000, 0x0eab, 0x0eac,
             0xffff, 0xffff, 0xffff, 0x8004, 0x0000, 0x0075);
}

#if __HEXAGON_ARCH__ >= 69
/*
 * One result for each pair of channels.  The exponent, input bias and rounding
 * bit come from the even channel, and the scale fraction has 20 bits, the odd
 * channel's 10 above the even one's.
 */
static void test_uh2x2(void)
{
    STORE(0xa6e0e11b);    /* mxmem(r0,r1):after.uh = acc:2x2 */
    CHECK_UH(CASES / 2, 0x068f, 0x4edf, 0x0eb3, 0x9da0, 0x0000, 0x7f35);
    STORE(0xa6e0e11a);    /* mxmem(r0,r1):after:sat.uh = acc:2x2 */
    CHECK_UH(CASES / 2, 0x068f, 0x0000, 0x0eb3, 0x9da0, 0xffff, 0x0000);
}
#endif

int main(void)
{
    memset(act, 100, sizeof(act));
    memset(wei, 100, sizeof(wei));

    test_ub();
    test_uh();
    test_start_above_stop();
#if __HEXAGON_ARCH__ >= 69
    test_uh2x2();
#endif

    puts(err ? "FAIL" : "PASS");
    return err ? 1 : 0;
}
