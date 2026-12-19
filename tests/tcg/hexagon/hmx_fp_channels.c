/*
 * HMX FP16 matrix multiplies of part of the input channels: how the channel
 * start and stop of the activation load are rounded, and which channels a
 * group convolution (start > stop) multiplies.  v73 splits the output
 * channels into blocks of 8 rather than 16, and gives the weights of a block
 * to groups of 4 channels in its own way.
 *
 * Built for v73, and for v81, where the start is rounded differently (as
 * on v75 and v79).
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

/* The integer v, 0 < v < 2048, as FP16 */
static uint16_t fp16(int v)
{
    int e = 31 - __builtin_clz(v);

    return ((e + 15) << 10) | ((v << (10 - e)) & 0x3ff);
}

/* The sum of the 4 channels from c, each holding its number plus 1 */
#define SUM4(c) (4 * (c) + 10)

/*
 * Input channel c holds c + 1 if it is below good, and bad otherwise.
 * The weights are all 1.0.  Leaves in out the multiply of the channels
 * from start to stop, converted to FP16.
 */
static void matmul(int start, int stop, int good, uint16_t bad)
{
    for (int i = 0; i < TILE / 2; i++) {
        int c = (i >> 1) & 31;

        act[i] = c < good ? fp16(c + 1) : bad;
        wei[i] = fp16(1);
    }
    asm volatile(".word 0xa6e0c013    /* mxclracc.hf */\n" : : : "memory");
    {
        register uint32_t r0 asm("r0") = (uint32_t)act | (start << 2);
        register uint32_t r1 asm("r1") = RT_SM | (stop << 2);
        register uint32_t r2 asm("r2") = (uint32_t)wei;
        register uint32_t r3 asm("r3") = TILE - 1;

        /* { activation.hf = mxmem(r0,r1); weight.hf = mxmem(r2,r3) } */
        asm volatile(".word 0x920041e4\n.word 0x9202e3ef\n"
                     : : "r"(r0), "r"(r1), "r"(r2), "r"(r3) : "memory");
    }
    /* cvt.hf = acc(r0), no ReLU */
    INSN_R0_R1(".word 0xa6e0da10\n", 2, 0);
    memset(out, 0, sizeof(out));
    /* mxmem(r0,r1) = cvt */
    INSN_R0_R1(".word 0xa6e0c118\n", out, RT_SM);
}

/* Output channel oc of the first spatial position */
static uint16_t result(int oc)
{
    return out[oc * 4] | (out[oc * 4 + 1] << 8);
}

#define FROM_V75 (__HEXAGON_ARCH__ >= 75)
#define BY_ARCH(v73, later) (FROM_V75 ? (later) : (v73))

/* The expected sum for each 8 output channels */
static const struct {
    int start, stop;
    int sum[4];
} T[] = {
    { 0, 31, { 528, 528, 528, 528 } },
    /* The stop is rounded up to a multiple of 4 */
    { 0, 3, { 10, 10, 10, 10 } },
    { 0, 0, { 10, 10, 10, 10 } },
    { 0, 11, { 78, 78, 78, 78 } },
    { 0, 17, { 210, 210, 210, 210 } },
    /* The start is rounded down to a multiple of 4, or from v75 of 8 */
    { 4, 7, { BY_ARCH(26, 36), BY_ARCH(26, 36),
              BY_ARCH(26, 36), BY_ARCH(26, 36) } },
    { 8, 31, { 492, 492, 492, 492 } },
    /* 4 groups of 8 channels */
    { 8, 3, { 10, 42, 74, 106 } },
    { 12, 4, { BY_ARCH(26, 36), BY_ARCH(58, 100),
               BY_ARCH(90, 164), BY_ARCH(122, 228) } },
    /* 2 groups of 16 channels */
    { 16, 11, { 78, 78, 270, 270 } },
};

int main()
{
    for (int c = 0; c < 32; c++) {
        bias[c] = fp16(1);      /* scale */
        bias[c + 32] = 0;
    }
    /* bias = mxmem2(r0) */
    INSN_R0_R1(".word 0x9200c3fe\n", bias, 0);

    for (int i = 0; i < (int)ARRAY_SIZE(T); i++) {
        matmul(T[i].start, T[i].stop, 32, 0);
        for (int oc = 0; oc < 32; oc++) {
            if (result(oc) != fp16(T[i].sum[oc / 8])) {
                printf("ERROR channels %d to %d, output %d: 0x%04x != 0x%04x\n",
                       T[i].start, T[i].stop, oc, result(oc),
                       fp16(T[i].sum[oc / 8]));
                err++;
                break;
            }
        }
    }

    /*
     * 8 groups of 4 channels.  Group g has output channels 4g to 4g + 3,
     * but on v73 output channels 8j to 8j + 7 all take the 4 channels from
     * 8j + 4 * (j & 1), so that half of the channels are not used.
     */
    matmul(4, 3, 32, 0);
    for (int oc = 0; oc < 32; oc++) {
        int first = BY_ARCH(oc / 8 * 8 + (oc / 8 & 1) * 4, oc & ~3);

        if (result(oc) != fp16(SUM4(first))) {
            printf("ERROR groups of 4, output %d: 0x%04x != 0x%04x\n",
                   oc, result(oc), fp16(SUM4(first)));
            err++;
            break;
        }
    }

    /*
     * With Inf and NaN enabled, an Inf in a channel past the stop is
     * multiplied by zero from v75, which gives a NaN.  v73 leaves it out.
     */
    asm volatile("r0 = usr\n"
                 "r0 = setbit(r0, #20)\n"
                 "usr = r0\n" : : : "r0", "usr");
    matmul(0, 3, 4, 0x7c00);
    check16(result(0), BY_ARCH(fp16(10), 0xffff));

    /*
     * A group also multiplies the columns that are not its own, by zero: 16
     * columns in all, but only 8 on v73.  So an Inf in the last 4 channels
     * gives a NaN in output 16 from v75, but not on v73.
     */
    matmul(4, 3, 28, 0x7c00);
    check16(result(0), fp16(SUM4(0)));
    check16(result(16), BY_ARCH(fp16(SUM4(16)), 0xffff));
    check16(result(24), BY_ARCH(0x7c00, 0xffff));
    /* The same with groups of 2 channels: 17 + 18 */
    matmul(2, 0, 28, 0x7c00);
    check16(result(16), BY_ARCH(fp16(35), 0xffff));

    puts(err ? "FAIL" : "PASS");
    return err ? 1 : 0;
}
