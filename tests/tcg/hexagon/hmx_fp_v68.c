/*
 * HMX FP16 before v73: fixed-point accumulation and the legacy
 * convert-and-store, the only way to get at the result.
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
/* Activation spatial mask YYYXX: the usual Rt of a store */
#define RT_SM (0xeu << 7)

static uint8_t act[TILE] __attribute__((aligned(TILE)));
static uint8_t wei[TILE] __attribute__((aligned(TILE)));
static uint32_t bias[64] __attribute__((aligned(256)));
static uint8_t out[TILE] __attribute__((aligned(TILE)));

/*
 * The bias word of this convert: FP16 output bias, 5 more bits for its
 * significand, saturation and scale.
 */
#define BIAS(ob, extra, sat, shift) \
    (((uint32_t)(ob) << 16) | ((extra) << 11) | ((sat) << 6) | ((shift) & 0x3f))

/* Load a bias word and clear the accumulator */
static void load_bias(uint32_t lo, uint32_t hi)
{
    register uint32_t r0 asm("r0") = (uint32_t)bias;

    for (int c = 0; c < 32; c++) {
        bias[c] = lo;
        bias[c + 32] = hi;
    }
    asm volatile(".word 0x9200c3fe    /* bias = mxmem2(r0) */\n"
                 ".word 0xa6e0c013    /* mxclracc.hf */\n"
                 : : "r"(r0) : "memory");
}

/*
 * Multiply input channels 0 and 1, holding a0 and a1, by the weights w0
 * and w1 of output channel 0.  rs_bits are set in the Rs of the matmul.
 */
static void matmul(uint16_t a0, uint16_t w0, uint16_t a1, uint16_t w1,
                   uint32_t rs_bits)
{
    register uint32_t a asm("r0") = (uint32_t)act;
    register uint32_t art asm("r1") = RT_SM | (31u << 2);
    register uint32_t w asm("r2") = (uint32_t)wei | rs_bits;
    register uint32_t wrt asm("r3") = TILE - 1;

    memset(act, 0, sizeof(act));
    memset(wei, 0, sizeof(wei));
    memcpy(act, &a0, sizeof(a0));
    memcpy(act + 4, &a1, sizeof(a1));
    memcpy(wei, &w0, sizeof(w0));
    memcpy(wei + 2, &w1, sizeof(w1));
    /* { activation.hf = mxmem(r0,r1); weight.hf = mxmem(r2,r3) } */
    asm volatile(".word 0x920041e4\n.word 0x9202e3ef\n"
                 : : "r"(a), "r"(art), "r"(w), "r"(wrt) : "memory");
}

/* Convert and store the accumulator, returning element (0, 0) */
static uint16_t store(void)
{
    register uint32_t r0 asm("r0") = (uint32_t)out;
    register uint32_t r1 asm("r1") = RT_SM;

    memset(out, 0x11, sizeof(out));
    /* mxmem(r0,r1):after.hf = acc */
    asm volatile(".word 0xa6e0e104\n" : : "r"(r0), "r"(r1) : "memory");
    return out[0] | (out[1] << 8);
}

/* One multiply with the given bias word */
static uint16_t convert(uint16_t a0, uint16_t w0, uint16_t a1, uint16_t w1,
                        uint32_t lo, uint32_t hi, uint32_t rs_bits)
{
    load_bias(lo, hi);
    matmul(a0, w0, a1, w1, rs_bits);
    return store();
}

/* a * w, converted with the given bias word */
static uint16_t product(uint16_t a, uint16_t w, uint32_t lo)
{
    return convert(a, w, 0, 0, lo, 0, 0);
}

#define ONE   0x3c00
#define PLAIN BIAS(0, 0, 0, 0)

static void test_scale_and_saturate(void)
{
    /* The exponent of 31 is ordinary: 2^16 * 1, and Inf * 0 is 0 */
    check16(product(0x7c00, ONE, PLAIN), 0x7c00);
    check16(product(0x7c00, 0, PLAIN), 0x0000);
    /* A power of two scale, up and down */
    check16(product(0x4000, ONE, BIAS(0, 0, 0, 3)), 0x4c00);
    check16(product(0x4000, ONE, BIAS(0, 0, 0, -3)), 0x3400);
    check16(product(0x7bff, ONE, BIAS(0, 0, 0, -31)), 0x0200);
    check16(product(0x7bff, ONE, BIAS(0, 0, 0, -32)), 0x0200);
    /* Saturation: the largest exponent is 31 - sat */
    check16(product(0x7bff, 0x4400, PLAIN), 0x7fff);
    check16(product(0xfbff, 0x4400, PLAIN), 0xffff);
    check16(product(0x4000, ONE, BIAS(0, 0, 16, 0)), 0x3fff);
    check16(product(0xc000, ONE, BIAS(0, 0, 16, 0)), 0xbfff);
    check16(product(0x4000, ONE, BIAS(0, 0, 16, -1)), 0x3c00);
}

static void test_output_bias(void)
{
    /* 1 - 5 */
    check16(product(ONE, ONE, BIAS(0xc500, 0, 0, 0)), 0xc400);
    /* The bias is added before the scale */
    check16(product(ONE, ONE, BIAS(0xc500, 0, 0, 1)), 0xc800);
    /* Its 5 extra bits: what is left of 1 - (1 + 7 * 2^-15) */
    check16(product(ONE, ONE, BIAS(0xbc00, 7, 0, 0)), 0x8b00);
    /* This sum wraps around 2^17 instead of saturating */
    check16(product(0x7fff, 0xbc00, BIAS(0xffff, 31, 0, 0)), 0x5420);
    /* The high word of the bias register is ignored */
    check16(convert(ONE, ONE, 0, 0, PLAIN, 0xffffffff, 0), ONE);
}

static void test_accumulator(void)
{
    /* Each product is rounded to a multiple of 2^-46, ties to even */
    check16(product(0x0001, 0x0001, BIAS(0, 0, 0, 31)), 0x0000);
    check16(product(0x0001, 0x0002, BIAS(0, 0, 0, 31)), 0x0000);
    check16(product(0x0003, 0x0002, BIAS(0, 0, 0, 31)), 0x0400);
    check16(convert(0x0001, 0x0002, 0x0001, 0x0002,
                    BIAS(0, 0, 0, 31), 0, 0), 0x0000);
    check16(convert(0x0003, 0x0002, 0x0003, 0x0002,
                    BIAS(0, 0, 0, 31), 0, 0), 0x0800);
    /*
     * The range is [-2^17, 2^17).  Overflow stays, even if the terms cancel,
     * and negative overflow wins over positive.  Here the products are
     * +/-3 * 2^15, or +/-3 * 2^16, or -/+2^17.
     */
    check16(convert(0x7600, 0x4400, 0x7600, 0x4400, PLAIN, 0, 0), 0x7fff);
    check16(convert(0x7600, 0x4400, 0xf600, 0x4400, PLAIN, 0, 0), 0x0000);
    check16(convert(0x7a00, 0x4400, 0xf600, 0x4400, PLAIN, 0, 0), 0x7fff);
    check16(convert(0x7a00, 0x4400, 0xfa00, 0x4400, PLAIN, 0, 0), 0xffff);
    check16(convert(0xfa00, 0x4400, 0x7a00, 0x4400, PLAIN, 0, 0), 0xffff);
    check16(product(0x7c00, 0xc000, BIAS(0, 0, 0, -16)), 0xc000);
    check16(product(0x7c00, 0x4000, BIAS(0, 0, 0, -16)), 0x7fff);
    check16(convert(0x7c00, 0xc000, 0x7c00, 0x3c00,
                    BIAS(0, 0, 0, -16), 0, 0), 0xbc00);
    check16(convert(0x7c00, 0x4000, 0x7c00, 0xc000, PLAIN, 0, 0), 0x7fff);
}

/*
 * The sum is only checked once per pair of input channels.  The products here
 * are +/-3 * 2^15, one per multiply or two at once.
 */
static void test_channel_pairs(void)
{
    static const uint16_t pm = 0x7600, mm = 0xf600;

    /* 3 * 2^15 + (3 - 3) * 2^15 stays in range... */
    load_bias(PLAIN, 0);
    matmul(pm, 0x4400, 0, 0, 0);
    matmul(pm, 0x4400, mm, 0x4400, 0);
    check16(store(), 0x7e00);
    /* ...but not one product at a time */
    load_bias(PLAIN, 0);
    matmul(pm, 0x4400, 0, 0, 0);
    matmul(pm, 0x4400, 0, 0, 0);
    matmul(mm, 0x4400, 0, 0, 0);
    check16(store(), 0x7fff);
    /*
     * A product that overflows counts in the pair's sum too.  Here
     * -3 * 2^15 twice and then 3 * 2^16 leave only the last product's own
     * overflow.
     */
    load_bias(PLAIN, 0);
    matmul(mm, 0x4400, 0, 0, 0);
    matmul(mm, 0x4400, 0x7a00, 0x4400, 0);
    check16(store(), 0x7fff);
}

static void test_no_negate(void)
{
    /* Rs[5] of the matmul does not negate the weights before v73 */
    check16(convert(0x4000, ONE, 0, 0, PLAIN, 0, 1u << 5), 0x4000);
}

static void test_usr_fp_mode(void)
{
    uint32_t usr, orig;

    /* USR.FPCOPROC_INFNAN and FPCOPROC_NANPROP are reserved before v73 */
    asm volatile("%0 = usr\n" : "=r"(orig));
    asm volatile("usr = %0\n" : : "r"(orig | (3u << 20)) : "usr");
    asm volatile("%0 = usr\n" : "=r"(usr));
    check32(usr, orig);
}

/*
 * Multiply ones by ones over input channels @first to @last, so that the
 * result is the number of channels summed.
 */
static uint16_t channel_count(uint32_t first, uint32_t last)
{
    register uint32_t a asm("r0") = (uint32_t)act + (first << 2);
    register uint32_t art asm("r1") = RT_SM | (last << 2);
    register uint32_t w asm("r2") = (uint32_t)wei;
    register uint32_t wrt asm("r3") = TILE - 1;

    for (int i = 0; i < TILE; i += 2) {
        act[i] = wei[i] = ONE & 0xff;
        act[i + 1] = wei[i + 1] = ONE >> 8;
    }
    load_bias(PLAIN, 0);
    asm volatile(".word 0x920041e4\n.word 0x9202e3ef\n"
                 : : "r"(a), "r"(art), "r"(w), "r"(wrt) : "memory");
    return store();
}

/* The range starts and stops on a multiple of 4 channels */
static void test_channel_range(void)
{
    check16(channel_count(0, 31), 0x5000);      /* 32.0 */
    check16(channel_count(3, 31), 0x5000);
    check16(channel_count(4, 31), 0x4f00);      /* 28.0 */
    check16(channel_count(7, 31), 0x4f00);
    check16(channel_count(12, 31), 0x4d00);     /* 20.0 */
    check16(channel_count(0, 17), 0x4d00);
    check16(channel_count(4, 9), 0x4800);       /* 8.0 */
    /*
     * A start above the stop is no group convolution: the range is what is
     * left once the two are rounded, which may be nothing.
     */
    check16(channel_count(7, 5), 0x4400);       /* 4.0 */
    check16(channel_count(12, 3), 0x0000);
}

int main(void)
{
    test_scale_and_saturate();
    test_output_bias();
    test_accumulator();
    test_channel_pairs();
    test_channel_range();
    test_no_negate();
    test_usr_fp_mode();

    puts(err ? "FAIL" : "PASS");
    return err;
}
