/*
 * The reduction of the products in an HMX FP16 matrix multiply.  v73 adds
 * them to the accumulator 4 at a time rather than 8, anticipates the leading
 * zeros of that sum from one bit lower, and leaves out the lanes of a block
 * of 4 which is past the end of the weights.  Inputs and expected results
 * were checked against hexagon-sim.
 *
 * Built for v73, and for v81, which behaves as v75 and v79 do.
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
/* Activation spatial mask YYYXX */
#define RT_SM (0xeu << 7)

static uint16_t act[TILE / 2] __attribute__((aligned(TILE)));
static uint16_t wei[TILE / 2] __attribute__((aligned(TILE)));
static uint32_t bias[64] __attribute__((aligned(256)));
static uint8_t out[TILE] __attribute__((aligned(TILE)));

/* One instruction that takes r0 and r1 */
#define INSN_R0_R1(words, r0, r1)                                       \
    do {                                                                \
        register uint32_t r0_ asm("r0") = (uint32_t)(r0);               \
        register uint32_t r1_ asm("r1") = (uint32_t)(r1);               \
        asm volatile(words : : "r"(r0_), "r"(r1_) : "memory");          \
    } while (0)

/* A packet of an activation load from r0, r1 and a weight load from r2, r3 */
#define MATMUL(words, rs, rt, len)                                      \
    do {                                                                \
        register uint32_t r0_ asm("r0") = (uint32_t)(rs);               \
        register uint32_t r1_ asm("r1") = (uint32_t)(rt);               \
        register uint32_t r2_ asm("r2") = (uint32_t)wei;                \
        register uint32_t r3_ asm("r3") = (len) - 1;                    \
        asm volatile(".word 0xa6e0c013    /* mxclracc.hf */\n" words    \
                     : : "r"(r0_), "r"(r1_), "r"(r2_), "r"(r3_)         \
                     : "memory");                                       \
    } while (0)

/* { activation.hf = mxmem(r0,r1); weight.hf = mxmem(r2,r3) } */
#define PLAIN ".word 0x920041e4\n.word 0x9202e3ef\n"
/* { activation.hf = mxmem(r0,r1):single; weight.hf = mxmem(r2,r3):dilate } */
#define SINGLE_DILATE ".word 0x920041f8\n.word 0x9202e3f6\n"

/* Leave the accumulators in out, converted to FP16 */
static void convert(void)
{
    /* cvt.hf = acc(r0), no ReLU */
    INSN_R0_R1(".word 0xa6e0da10\n", 2, 0);
    memset(out, 0, sizeof(out));
    /* mxmem(r0,r1) = cvt */
    INSN_R0_R1(".word 0xa6e0c118\n", out, RT_SM);
}

/* Output channel 0 of the first spatial position */
static uint16_t result(void)
{
    return out[0] | (out[1] << 8);
}

#define FROM_V75 (__HEXAGON_ARCH__ >= 75)
#define BY_ARCH(v73, later) (FROM_V75 ? (later) : (v73))

/*
 * Input channel c, below channels, holds v[c % 8], and the others zero.  The
 * weights are all 1.0.
 */
static const struct {
    int channels;
    uint16_t v[8];
    uint16_t v73, later;
} rounding[] = {
    /* Differ by how many products are added at a time */
    { 8, { 0, 0, 0xd3ff, 0x53ff, 0x97ff, 0, 0, 0 }, 0x97ff, 0x97fc },
    { 8, { 0x2b99, 0xabff, 0x06f3, 0xc001, 0xe542, 0xfa00, 0, 0x7b69 },
      0x70fb, 0x70fc },
    /* Differ by where the leading zeros are anticipated too */
    { 32, { 0x07ff, 0x87ff, 0, 0x07fe, 0, 0xc3fe, 0x87fe, 0xc3ff },
      0xcfff, 0xcffe },
    { 32, { 0x3e00, 0xbe00, 0x1401, 0x4400, 0x3fff, 0x67fe, 0x9401, 0x3c01 },
      0x7003, 0x7002 },
};

/* The integer v, 0 < v < 2048, as FP16 */
static uint16_t fp16(int v)
{
    int e = 31 - __builtin_clz(v);

    return ((e + 15) << 10) | ((v << (10 - e)) & 0x3ff);
}

/*
 * The multiply of all 32 channels by weights of 1.0, of which there are only
 * weight_bytes.  Channel c holds c + 1, except for an Inf in channel inf.
 */
static uint16_t weights_end(int inf, int weight_bytes)
{
    for (int i = 0; i < TILE / 2; i++) {
        int c = (i >> 1) & 31;

        act[i] = c == inf ? 0x7c00 : fp16(c + 1);
        wei[i] = 0x3c00;
    }
    MATMUL(PLAIN, act, RT_SM | (31 << 2), weight_bytes);
    convert();
    return result();
}

static uint32_t lfsr = 0x1234567;

static uint32_t rnd(void)
{
    lfsr ^= lfsr << 13;
    lfsr ^= lfsr >> 17;
    lfsr ^= lfsr << 5;
    return lfsr;
}

/*
 * A group convolution of arbitrary bit patterns with 5 vectors of weights.
 * In a group convolution the weight position of a channel is not its number,
 * and on v73 it is the position which decides whether a lane takes part.
 */
static uint32_t group_conv(void)
{
    uint32_t h = 2166136261u;

    for (int i = 0; i < TILE / 2; i++) {
        act[i] = rnd();
        wei[i] = rnd();
    }
    /* Input channels from 7 to 1 */
    MATMUL(SINGLE_DILATE, (uint32_t)act + 0x782 + (7 << 2), 1 << 2, 5 * 128);
    convert();
    for (int i = 0; i < TILE; i++) {
        h = (h ^ out[i]) * 16777619u;
    }
    return h;
}

int main()
{
    for (int c = 0; c < 32; c++) {
        bias[c] = 0x3c00;       /* scale */
        bias[c + 32] = 0;
    }
    /* bias = mxmem2(r0) */
    INSN_R0_R1(".word 0x9200c3fe\n", bias, 0);

    for (int i = 0; i < (int)ARRAY_SIZE(rounding); i++) {
        for (int j = 0; j < TILE / 2; j++) {
            int c = (j >> 1) & 31;

            act[j] = c < rounding[i].channels ? rounding[i].v[c & 7] : 0;
            wei[j] = 0x3c00;
        }
        MATMUL(PLAIN, act, RT_SM | (31 << 2), TILE);
        convert();
        check16(result(), BY_ARCH(rounding[i].v73, rounding[i].later));
    }

    /* Enable Inf and NaN: Inf times a zero weight is then a NaN */
    asm volatile("r0 = usr\n"
                 "r0 = setbit(r0, #20)\n"
                 "usr = r0\n" : : : "r0", "usr");
    /*
     * One vector of weights holds 2 channels.  The lanes after them multiply
     * by zero, up to channel 3 on v73 and channel 7 on later versions.
     */
    check16(weights_end(2, 128), 0xffff);
    check16(weights_end(5, 128), BY_ARCH(0x4200, 0xffff));
    check16(weights_end(8, 128), 0x4200);

    check32(group_conv(), BY_ARCH(0x7ec9634a, 0xc3e5018f));

    puts(err ? "FAIL" : "PASS");
    return err ? 1 : 0;
}
