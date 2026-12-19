/*
 * HMX on a core without floating point (build with -DNO_FP) or without BF16.
 *
 * Neither raises an exception: without floating point the FP converts deliver
 * zeros, and without BF16 the bits of Rs that select it are ignored.
 *
 * Copyright (c) Qualcomm Technologies, Inc. and/or its subsidiaries.
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include <stdint.h>
#include <stdio.h>
#include <string.h>

int err;

#include "hex_test.h"

#define SIZE       2048
#define FP16_ONE   0x3c00
/* 32.0 as FP16: one result per spatial position and output channel */
#define FP16_32    0x5000
#define BF16_WEI   0x40
#define BF16_CVT   0x80

static uint16_t act[SIZE / 2] __attribute__((aligned(SIZE)));
static uint16_t wei[SIZE / 2] __attribute__((aligned(SIZE)));
static uint32_t bias[32] __attribute__((aligned(128)));
static uint8_t out[SIZE] __attribute__((aligned(SIZE)));

/* An FP16 matmul of ones, asking for BF16 inputs */
static void matmul(void)
{
    asm volatile(".word 0xa6e0c013    /* mxclracc.hf */\n" : : : "memory");
    asm volatile("r2 = %[act]\n"
                 "r3 = #0x7c\n"
                 "r4 = %[wei]\n"
                 "r5 = #0xffff\n"
                 "{\n"
                 ".word 0x920243e4    /* activation.hf=mxmem(r2,r3) */\n"
                 ".word 0x9204e5ef    /* weight.hf=mxmem(r4,r5) */\n"
                 "}\n"
                 :
                 : [act] "r"(act), [wei] "r"((uintptr_t)wei | BF16_WEI)
                 : "r2", "r3", "r4", "r5", "memory");
}

/* Without floating point every FP16 result is zero. */
static void check_result(void)
{
#ifdef NO_FP
    const uint16_t expected = 0;
#else
    const uint16_t expected = FP16_32;
#endif
    const uint16_t *res = (const uint16_t *)out;

    for (int i = 0; i < SIZE / 2; i++) {
        check32(res[i], expected);
    }
}

static void test_convert(void)
{
    matmul();
    memset(out, 0xaa, sizeof(out));
    /* Ask for BF16 output. */
    asm volatile("r9 = %[rs]\n"
                 ".word 0xa6e9da10    /* cvt.hf=acc(r9) */\n"
                 : : [rs] "r"(BF16_CVT) : "r9", "memory");
    asm volatile("r6 = %[out]\n"
                 "r7 = #0\n"
                 ".word 0xa6e6c718    /* mxmem(r6,r7)=cvt */\n"
                 : : [out] "r"(out) : "r6", "r7", "memory");
    check_result();
}

static void test_convert_and_store(void)
{
    matmul();
    memset(out, 0xaa, sizeof(out));
    asm volatile("r0 = %[out]\n"
                 "r1 = #0\n"
                 ".word 0xa6e0e104    /* mxmem(r0,r1):after.hf=acc */\n"
                 : : [out] "r"(out) : "r0", "r1", "memory");
    check_result();
}

#ifdef NO_FP
static void test_convert_f8(void)
{
    matmul();
    memset(out, 0xaa, sizeof(out));
    asm volatile("r9 = #0\n"
                 ".word 0xa6e9db10    /* cvt.f8=acc(r9) */\n"
                 : : : "r9", "memory");
    asm volatile("r6 = %[out]\n"
                 "r7 = #0\n"
                 ".word 0xa6e6c71d    /* mxmem(r6,r7).f8=cvt */\n"
                 : : [out] "r"(out) : "r6", "r7", "memory");
    /* hexagon-sim leaves the odd bytes alone, so check only the even ones. */
    for (int i = 0; i < SIZE; i += 2) {
        check32(out[i], 0);
    }
}
#endif

int main(void)
{
    for (int i = 0; i < SIZE / 2; i++) {
        act[i] = FP16_ONE;
        wei[i] = FP16_ONE;
    }
    for (int i = 0; i < 32; i++) {
        bias[i] = FP16_ONE;    /* scale 1.0, everything else 0 */
    }
    asm volatile("r8 = %[bias]\n"
                 ".word 0x9208c3ff    /* bias=mxmem(r8) */\n"
                 : : [bias] "r"(bias) : "r8", "memory");

    test_convert();
    test_convert_and_store();
#ifdef NO_FP
    test_convert_f8();
#endif

    puts(err ? "FAIL" : "PASS");
    return err ? 1 : 0;
}
