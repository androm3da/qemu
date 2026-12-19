/*
 * HMX fixed-point sub-columns and related corner cases: weight.n:2x, the
 * :sc0 and :sc1 converts, mxshl overflow, sub-byte weights over part of the
 * input channels, the extra scale bits of the v85 .uh:2x1 convert and FP
 * convert feedback around a fixed-point convert.
 *
 * Each case is reduced to a checksum of the stored tile.  The expected values
 * are those of hexagon-sim; building with -DGENERATE prints them.  The cross
 * assembler does not know v85, so build with -DHMX_ARCH=85 to run there.
 *
 * Copyright (c) Qualcomm Technologies, Inc. and/or its subsidiaries.
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include <stdint.h>
#include <stdio.h>
#include <string.h>

int err;

#include "hex_test.h"

#ifndef HMX_ARCH
#define HMX_ARCH __HEXAGON_ARCH__
#endif

#define TILE 2048
#define CHANNELS 32
/* Activation spatial mask YYYXX: the usual Rt of a store */
#define RT_SM (0xeu << 7)

static uint8_t act[TILE] __attribute__((aligned(TILE)));
static uint8_t wei[TILE] __attribute__((aligned(TILE)));
static uint32_t bias[2 * CHANNELS] __attribute__((aligned(256)));
static uint8_t out[TILE] __attribute__((aligned(TILE)));

static uint32_t lcg;

static uint32_t rnd(void)
{
    lcg = lcg * 1664525u + 1013904223u;
    return lcg >> 8;
}

#define OP(NAME, WORD)                                                  \
    __attribute__((unused))                                             \
    static inline void NAME(void)                                       \
    {                                                                   \
        asm volatile(".word " #WORD "\n" : : : "memory");               \
    }

OP(clracc, 0xa6e0c011)          /* mxclracc */
OP(clracc_hf, 0xa6e0c013)       /* mxclracc.hf */
OP(swapacc, 0xa6e0c014)         /* mxswapacc */
#if HMX_ARCH <= 75
OP(accshl, 0xa6e0c017)          /* acc = mxshl(acc,#16) */
#endif

static void bias_load(void)
{
    register uint32_t r0 asm("r0") = (uint32_t)bias;

    /* bias = mxmem2(r0) */
    asm volatile(".word 0x9200c3fe\n" : : "r"(r0) : "memory");
}

#define MATMUL(NAME, ACT_WORD, WEI_WORD)                                \
    __attribute__((unused))                                             \
    static void NAME(uint32_t last_channel)                             \
    {                                                                   \
        register uint32_t r0 asm("r0") = (uint32_t)act;                 \
        register uint32_t r1 asm("r1") = RT_SM | (last_channel << 2);   \
        register uint32_t r2 asm("r2") = (uint32_t)wei;                 \
        register uint32_t r3 asm("r3") = TILE - 1;                      \
                                                                        \
        asm volatile(".word " #ACT_WORD "\n.word " #WEI_WORD "\n"       \
                     : : "r"(r0), "r"(r1), "r"(r2), "r"(r3)             \
                     : "memory");                                       \
    }

/* { activation.ub = mxmem(r0,r1); weight.TYPE = mxmem(r2,r3) } */
MATMUL(matmul_b, 0x920041ec, 0x9202e3e0)
MATMUL(matmul_n, 0x920041ec, 0x9202e3e1)
MATMUL(matmul_n2x, 0x920041ec, 0x9202e346)
/* { activation.hf = mxmem(r0,r1); weight.hf = mxmem(r2,r3) } */
MATMUL(matmul_hf, 0x920041e4, 0x9202e3ef)

/* cvt.TYPE = acc(r4) */
#define CVT(NAME, WORD)                                                 \
    __attribute__((unused))                                             \
    static void NAME(uint32_t rs)                                       \
    {                                                                   \
        register uint32_t r4 asm("r4") = rs;                            \
                                                                        \
        asm volatile(".word " #WORD "\n" : : "r"(r4) : "memory");       \
    }

CVT(cvt_ub, 0xa6e4d710)
CVT(cvt_ub_sc0, 0xa6e4dc10)
CVT(cvt_ub_sc1, 0xa6e4dd10)
CVT(cvt_uh, 0xa6e4d810)
#if HMX_ARCH >= 85
CVT(cvt_uh_sc0, 0xa6e4de10)
CVT(cvt_uh_sc1, 0xa6e4df10)
#endif
CVT(cvt_hf, 0xa6e4da10)

#define STORE(NAME, WORD)                                               \
    __attribute__((unused))                                             \
    static void NAME(void)                                              \
    {                                                                   \
        register uint32_t r0 asm("r0") = (uint32_t)out;                 \
        register uint32_t r1 asm("r1") = RT_SM;                         \
                                                                        \
        asm volatile(".word " #WORD "\n" : : "r"(r0), "r"(r1)           \
                     : "memory");                                       \
    }

/* mxmem(r0,r1) = cvt */
STORE(store_cvt, 0xa6e0c118)
/* mxmem(r0,r1):after:sat.ub = acc */
STORE(store_sat, 0xa6e0c104)
/* mxmem(r0,r1):after.uh = acc:2x1 */
STORE(store_uh, 0xa6e0e10b)

/* Random data, and a different scale for each output channel */
static void setup(uint32_t scale_extra)
{
    lcg = 12345;
    for (int i = 0; i < TILE; i++) {
        act[i] = rnd();
        wei[i] = rnd();
    }
    for (int c = 0; c < CHANNELS; c++) {
        bias[c] = 0x3c00 | ((c * 29) & 0x3ff) | scale_extra;
        bias[c + CHANNELS] = c * 1000;
    }
    memset(out, 0x11, sizeof(out));
    bias_load();
    clracc();
}

/* FP16 data with moderate exponents, and a scale of 1.0 */
__attribute__((unused))
static void setup_hf(void)
{
    uint16_t *a = (uint16_t *)act;
    uint16_t *w = (uint16_t *)wei;

    lcg = 54321;
    for (int i = 0; i < TILE / 2; i++) {
        a[i] = 0x3400 | (rnd() & 0x8bff);
        w[i] = 0x3400 | (rnd() & 0x8bff);
    }
    for (int c = 0; c < CHANNELS; c++) {
        bias[c] = 0x3c00;
        bias[c + CHANNELS] = 0;
    }
    memset(out, 0x11, sizeof(out));
    bias_load();
    clracc();
    clracc_hf();
}

static uint32_t checksum(void)
{
    uint32_t h = 2166136261u;

    for (int i = 0; i < TILE; i++) {
        h = (h ^ out[i]) * 16777619u;
    }
    return h;
}

#define MAX_CASES 40
static uint32_t result[MAX_CASES];
static int ncases;

static void record(void)
{
    result[ncases++] = checksum();
}

static void test_subcolumns(void)
{
    static void (*const matmul[])(uint32_t) = {
        matmul_b, matmul_n, matmul_n2x
    };
    static void (*const cvt[])(uint32_t) = {
        cvt_ub, cvt_ub_sc0, cvt_ub_sc1,
#if HMX_ARCH >= 85
        cvt_uh_sc0, cvt_uh_sc1,
#endif
    };

    for (unsigned m = 0; m < sizeof(matmul) / sizeof(matmul[0]); m++) {
        for (unsigned c = 0; c < sizeof(cvt) / sizeof(cvt[0]); c++) {
            setup(0);
            matmul[m](31);
            cvt[c](0);
            store_cvt();
            record();
        }
    }
}

/*
 * :sc0 and :sc1 ignore the low 4 bits of the input bias, which shows with an
 * empty accumulator and an exponent that makes those bits matter.
 */
static void test_subcol_rounding(void)
{
    static void (*const cvt[])(uint32_t) = { cvt_ub, cvt_ub_sc0, cvt_ub_sc1 };

    for (unsigned i = 0; i < sizeof(cvt) / sizeof(cvt[0]); i++) {
        setup(0);
        for (int c = 0; c < CHANNELS; c++) {
            bias[c] = 0x4620cc00;
            bias[c + CHANNELS] = 425 + c % 2;
        }
        bias_load();
        cvt[i](0);
        store_cvt();
        record();
    }
}

/* Sub-byte weights with activation channels 0 to 15 only */
static void test_channel_range(void)
{
    setup(0);
    matmul_n(15);
    cvt_ub(0);
    store_cvt();
    record();
}

/* Bits 30:23 of the bias word: extra scale bits for .uh:2x1 from v85 */
static void test_uh_scale(void)
{
    setup(0x5a800000);
    matmul_b(31);
    cvt_uh(0);
    store_cvt();
    record();

    setup(0x5a800000);
    matmul_b(31);
    store_uh();
    record();
}

#if HMX_ARCH <= 75
/*
 * 8 * 127 * 32 shifted left 16 bits still fits in 32 bits, but 16 times the
 * high part of it does not.  The second weight has no such overflow.
 */
static void test_accshl(void)
{
    static const uint8_t weight[] = { 127, 119 };

    for (int i = 0; i < 2; i++) {
        setup(0);
        memset(act, 8, sizeof(act));
        memset(wei, weight[i], sizeof(wei));
        for (int c = 0; c < CHANNELS; c++) {
            bias[c] = 0;
            bias[c + CHANNELS] = 0;
        }
        bias_load();
        matmul_b(31);
        accshl();
        store_sat();
        record();
    }
}
#endif

#if HMX_ARCH <= 75
/* mxshl shifts the current accumulator set only, and both sub-columns of it */
static void test_accshl_sets(void)
{
    setup(0);
    matmul_b(31);
    swapacc();
    accshl();
    swapacc();
    matmul_b(31);
    store_uh();
    record();

    /* The low sub-column times 16 wraps at 32 bits once shifted */
    setup(0);
    matmul_b(31);
    accshl();
    cvt_ub_sc0(0);
    store_cvt();
    record();
}
#endif

#if HMX_ARCH != 81
/* An FP convert with feedback from the FP convert before a fixed-point one */
static void test_feedback(void)
{
    /* Rs[3:2]: none, output bias, scale */
    for (uint32_t fb = 0; fb <= 8; fb += 4) {
        setup_hf();
        matmul_hf(31);
        cvt_hf(1);
        store_cvt();
        matmul_b(31);
        cvt_ub(1);
        store_cvt();
        cvt_hf(fb);
        store_cvt();
        record();
    }
}
/*
 * The fixed-point and FP accumulators are selected separately: mxswapacc and
 * a fixed-point store leave the FP accumulator alone.
 */
static void test_fp_accumulator(void)
{
    setup_hf();
    matmul_hf(31);
    swapacc();
    cvt_hf(0);
    store_cvt();
    record();

    setup_hf();
    matmul_hf(31);
    cvt_hf(1);
    store_sat();
    matmul_hf(31);
    cvt_hf(0);
    store_cvt();
    record();
}
#endif

static const uint32_t expect[] = {
#if HMX_ARCH == 73
    0xa1d35910, 0x60007407, 0xac955362, 0x75178d20, 0x53c65134,
    0x7ec03005, 0x64e22acc, 0x60007407, 0x39a18d50, 0x7e1cbdc5,
    0x0b1205c5, 0x0b1205c5, 0x836fd44d, 0xcda1140f, 0xc1e15057,
    0xd2063dc5, 0xd3f105c5, 0xd1c05c2f, 0x58636097, 0x4f926050,
    0xc1f765d7, 0xc14835af, 0x4f926050, 0xa76cb254,
#elif HMX_ARCH == 75
    0xa1d35910, 0x60007407, 0xac955362, 0x75178d20, 0x53c65134,
    0x7ec03005, 0x64e22acc, 0x60007407, 0x39a18d50, 0x7e1cbdc5,
    0x0b1205c5, 0x0b1205c5, 0x75178d20, 0xcda1140f, 0xc1e15057,
    0xd2063dc5, 0xd3f105c5, 0xd1c05c2f, 0x58636097, 0x4f926050,
    0x4f926050, 0x7b8a2f18, 0x4f926050, 0xa76cb254,
#elif HMX_ARCH == 81
    0xa1d35910, 0x60007407, 0xac955362, 0x75178d20, 0x53c65134,
    0x7ec03005, 0x64e22acc, 0x60007407, 0x39a18d50, 0x7e1cbdc5,
    0x0b1205c5, 0x0b1205c5, 0x75178d20, 0xcda1140f, 0xc1e15057,
#elif HMX_ARCH == 85
    0xa1d35910, 0x208205c5, 0x39a18d50, 0x208205c5, 0x9000c83e,
    0x75178d20, 0x208205c5, 0x65da83b2, 0x208205c5, 0x837551fd,
    0x64e22acc, 0x60007407, 0x39a18d50, 0x81058290, 0x9000c83e,
    0x7e1cbdc5, 0x0b1205c5, 0x0b1205c5, 0x75178d20, 0x1be830bf,
    0x7c93ea14, 0x4f926050, 0x4f926050, 0x7b8a2f18, 0x4f926050,
    0xa76cb254,
#endif
};

int main(void)
{
    test_subcolumns();
    test_subcol_rounding();
    test_channel_range();
    test_uh_scale();
#if HMX_ARCH <= 75
    test_accshl();
    test_accshl_sets();
#endif
#if HMX_ARCH != 81
    test_feedback();
    test_fp_accumulator();
#endif

#ifdef GENERATE
    for (int i = 0; i < ncases; i++) {
        printf("case %d 0x%08x\n", i, (unsigned)result[i]);
    }
#else
    check32((int)(sizeof(expect) / sizeof(expect[0])), ncases);
    for (int i = 0; i < ncases; i++) {
        check32(result[i], expect[i]);
    }
#endif
    puts(err ? "FAIL" : "PASS");
    return err ? 1 : 0;
}
