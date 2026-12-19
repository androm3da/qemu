/*
 * Two threads share the HMX unit and accumulate into the same tile.
 *
 * Copyright (c) Qualcomm Technologies, Inc. and/or its subsidiaries.
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>

int err;

#include "hex_test.h"

#define FP16_ONE   0x3c00
/* 512.0 as FP16: sixteen 32-channel multiplies per cell. */
#define FP16_512   0x6000

static uint16_t act[1024] __attribute__((aligned(2048)));
static uint16_t wei[1024] __attribute__((aligned(2048)));
static uint16_t out[1024] __attribute__((aligned(2048)));
static uint32_t bias[32] __attribute__((aligned(128)));

static pthread_barrier_t barrier;

static void *multiply(void *opaque)
{
    pthread_barrier_wait(&barrier);
    for (int i = 0; i < 8; i++) {
        asm volatile("r2 = %[act]\n"
                     "r3 = #0x7c\n"
                     "r4 = %[wei]\n"
                     "r5 = #2047\n"
                     "{\n"
                     ".word 0x920243e4    /* activation.hf=mxmem(r2,r3) */\n"
                     ".word 0x9204e5ef    /* weight.hf=mxmem(r4,r5) */\n"
                     "}\n"
                     : : [act] "r"(act), [wei] "r"(wei)
                     : "r2", "r3", "r4", "r5", "memory");
    }
    return NULL;
}

int main(void)
{
    pthread_t thread;

    for (int i = 0; i < 1024; i++) {
        act[i] = FP16_ONE;
        wei[i] = FP16_ONE;
    }
    for (int i = 0; i < 32; i++) {
        bias[i] = FP16_ONE;    /* scale 1.0, everything else 0 */
    }
    asm volatile(".word 0xa6e0c013    /* mxclracc.hf */\n"
                 "r8 = %0\n"
                 ".word 0x9208c3ff    /* bias=mxmem(r8) */\n"
                 : : "r"(bias) : "r8", "memory");
    if (pthread_barrier_init(&barrier, NULL, 2) ||
        pthread_create(&thread, NULL, multiply, NULL)) {
        return EXIT_FAILURE;
    }
    multiply(NULL);
    if (pthread_join(thread, NULL) || pthread_barrier_destroy(&barrier)) {
        return EXIT_FAILURE;
    }

    asm volatile("r9 = #0\n"
                 ".word 0xa6e9da10    /* cvt.hf=acc(r9) */\n"
                 "r6 = %0\n"
                 "r7 = #0\n"
                 ".word 0xa6e6c718    /* mxmem(r6,r7)=cvt */\n"
                 : : "r"(out) : "r6", "r7", "r9", "memory");
    for (int i = 0; i < 1024; i++) {
        check32(out[i], FP16_512);
    }

    puts(err ? "FAIL" : "PASS");
    return err ? 1 : 0;
}
