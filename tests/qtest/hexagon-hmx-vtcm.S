/*
 * Guest for hexagon-hmx-vtcm-test.c: which HMX memory accesses raise the
 * coprocessor memory exception.  Runs with the MMU off, from address zero.
 *
 * For each case it leaves four words at RESULTS: SSR's cause and BADVA valid
 * bits (zero if nothing was raised), BADVA0, BADVA1, and for some cases a
 * word the case produced.  RESULTS is followed by DONE when all have run.
 *
 * hexagon-hmx-vtcm.h holds the assembled words.  To regenerate it:
 *
 *   hexagon-clang -mv68 -nostdlib -Wl,-Ttext=0 hexagon-hmx-vtcm.S -o vtcm.elf
 *   hexagon-llvm-objcopy -O binary vtcm.elf vtcm.bin
 *   od -v -An -tx4 -w16 vtcm.bin |
 *       sed 's/ \([0-9a-f]\{8\}\)/ 0x\1,/g; s/^/   /'
 *
 * With -DHOSTED this is instead a function, vtcm_guest(), which turns the MMU
 * off around the cases.  Calling it from a standalone program that then
 * prints RESULTS checks the expected values with hexagon-sim.
 *
 * HMX instructions are given as words: the assembler cannot express the
 * loads that do not share a packet.  Bits [15:14] are 0b11 in the last word
 * of a packet and 0b01 before it.
 *
 * Copyright (c) Qualcomm Technologies, Inc. and/or its subsidiaries.
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#define RESULTS     0x1000000
#define DDR         0x1100000
#define DONE        0x600d
#define NCASES      26

/* Offsets in VTCM */
#define ACT         0x0000
#define WEI         0x1000
#define BIAS        0x1800
#define OUT         0x2000

#define MXCLRACC            .word 0xa6e0c011
#define BIAS_LOAD           .word 0x9208c3ff  /* bias=mxmem(r8) */
#define BIAS2_LOAD          .word 0x9208c3fe  /* bias=mxmem2(r8) */
#define BIAS_STORE          .word 0xa6e8c010  /* mxmem(r8)=bias */
#define ACT_ALONE           .word 0x9202c3ec  /* activation.ub=mxmem(r2,r3) */
#define WEI_ALONE           .word 0x9204e5e0  /* weight.b=mxmem(r4,r5) */
#define MATMUL              .word 0x920243ec; .word 0x9204e5e0
#define CVT                 .word 0xa6e9d710  /* cvt.ub=acc(r9) */
#define CVT_STORE           .word 0xa6e6c718  /* mxmem(r6,r7)=cvt */
#define AFTER_STORE         .word 0xa6e6c704  /* mxmem(r6,r7):after:sat.ub */

/* r16 = VTCM, r17 = DDR, r18 = VTCM size; r21 and r22 are the handler's */
.macro CASE n
    r22 = ##(RESULTS + \n * 16)
    r21 = ##.Lafter\n
.endm
.macro END n
.Lafter\n:
.endm

.macro DATA n
    r0 = memw(r16 + ##OUT)
    r1 = ##(RESULTS + \n * 16 + 12)
    memw(r1) = r0
.endm

/* r2:3 activations, r4:5 weights, r6:7 store, r8 bias */
.macro SETUP
    { r2 = r16; r3 = #0x7c }
    { r4 = add(r16, ##WEI); r5 = #1023 }
    { r6 = add(r16, ##OUT); r7 = #0 }
    { r8 = add(r16, ##BIAS); r9 = #0 }
.endm

.macro MULTIPLY
    SETUP
    MXCLRACC
    BIAS_LOAD
    MATMUL
.endm

    .text
    .p2align 10
#ifndef HOSTED
    .globl _start
_start:
#endif
vectors:
    { jump start }                  /* reset */
    { jump start }                  /* NMI */
    { jump handler }                /* precise error */
    { jump handler }
    { jump handler }                /* TLB miss, execute */
    { jump handler }
    { jump handler }                /* TLB miss, read or write */
    { jump handler }

handler:
    r20 = ssr
    r20 = and(r20, ##0x007000ff)
    memw(r22 + #0) = r20
    r20 = badva0
    memw(r22 + #4) = r20
    r20 = badva1
    memw(r22 + #8) = r20
    elr = r21
    rte

#ifdef HOSTED
    .globl vtcm_guest
vtcm_guest:
    {
        allocframe(#64)
    }
    memd(r29 + #0) = r17:16
    memd(r29 + #8) = r19:18
    memd(r29 + #16) = r21:20
    memd(r29 + #24) = r23:22
    memd(r29 + #32) = r25:24
    memd(r29 + #40) = r27:26
    r0 = evb
    memw(r29 + #48) = r0
    r0 = ssr
    memw(r29 + #52) = r0
    r0 = syscfg
    memw(r29 + #56) = r0
    syncht
    r0 = clrbit(r0, #0)             /* SYSCFG:MMUEN */
    syscfg = r0
    isync
#endif

start:
    r0 = ##vectors
    evb = r0
    r0 = #0
    r0 = setbit(r0, #26)            /* SSR:XE2, the HMX enable */
    ssr = r0
    isync

    r1 = cfgbase
    r1 = asl(r1, #5)
    r2 = #0x38
    r3 = memw_phys(r2, r1)          /* VTCM base >> 16 */
    r2 = #0x3c
    r4 = memw_phys(r2, r1)          /* VTCM size in KB */
    r16 = asl(r3, #16)
    r18 = asl(r4, #10)
    r17 = ##DDR

    /* clear the results */
    r0 = ##RESULTS
    r1 = #0
    loop0(.Lfill1, #(NCASES * 4 + 1))
.Lfill1:
    { memw(r0++#4) = r1 }:endloop0

    /* activations of 3, weights of 5, a bias of 0x5000 */
    r0 = r16
    r1 = ##0x03030303
    loop0(.Lfill2, #512)
.Lfill2:
    { memw(r0++#4) = r1 }:endloop0
    r0 = add(r16, ##WEI)
    r1 = ##0x05050505
    loop0(.Lfill3, #256)
.Lfill3:
    { memw(r0++#4) = r1 }:endloop0
    r0 = add(r16, ##BIAS)
    r1 = ##0x5000
    loop0(.Lfill4, #32)
.Lfill4:
    { memw(r0++#4) = r1 }:endloop0

    /* 0: all in VTCM */
    CASE 0
    MULTIPLY
    AFTER_STORE
    END 0
    DATA 0

    /* 1-3: bias loads and stores outside VTCM */
    CASE 1
    SETUP
    r8 = r17
    BIAS_LOAD
    END 1
    CASE 2
    SETUP
    r8 = r17
    BIAS2_LOAD
    END 2
    CASE 3
    SETUP
    r8 = r17
    BIAS_STORE
    END 3

    /* 4, 5: a load alone */
    CASE 4
    SETUP
    r2 = r17
    ACT_ALONE
    END 4
    CASE 5
    SETUP
    r4 = r17
    WEI_ALONE
    END 5

    /* 6, 7: a multiply; with both outside, the activations are reported */
    CASE 6
    SETUP
    r4 = r17
    MATMUL
    END 6
    CASE 7
    SETUP
    r2 = r17
    r4 = add(r17, ##0x1000)
    MATMUL
    END 7

    /* 8, 9: converting stores */
    CASE 8
    SETUP
    CVT
    r6 = r17
    CVT_STORE
    END 8
    CASE 9
    SETUP
    r6 = r17
    AFTER_STORE
    END 9

    /* 10-14: the range of the activations must be in the page of Rs */
    CASE 10
    SETUP
    r3 = #0x1000
    ACT_ALONE
    END 10
    CASE 11
    SETUP
    r3 = #0xfff
    ACT_ALONE
    END 11
    CASE 12                         /* the range starts at Rs & ~0x7ff */
    SETUP
    r2 = add(r16, ##0x810)
    r3 = #0x7ff
    ACT_ALONE
    END 12
    CASE 13
    SETUP
    r2 = add(r16, ##0x810)
    r3 = #0x800
    ACT_ALONE
    END 13
    CASE 14                         /* 32-bit arithmetic: below the page */
    SETUP
    r2 = add(r16, ##0x800)
    r3 = ##0xfffff000
    ACT_ALONE
    END 14

    /* 15, 16: so must a multiply's weights, from Rs & ~0x7f */
    CASE 15
    SETUP
    r4 = add(r16, ##0xf80)
    r5 = #0x80
    MATMUL
    END 15
    CASE 16
    SETUP
    r4 = add(r16, ##0xf80)
    r5 = #0x7f
    MATMUL
    END 16

    /* 17: but not those of a weight load alone */
    CASE 17
    SETUP
    r4 = add(r16, ##0xf80)
    r5 = ##0x10000
    WEI_ALONE
    END 17

    /* 18, 19: the range of a converting store */
    CASE 18
    SETUP
    CVT
    r7 = #0x1000
    CVT_STORE
    END 18
    CASE 19
    SETUP
    r7 = #0x1000
    AFTER_STORE
    END 19

    /* 20, 21: the ends of VTCM */
    CASE 20
    SETUP
    r8 = add(r16, r18)
    BIAS_LOAD
    END 20
    CASE 21
    SETUP
    r8 = add(r16, r18)
    r8 = add(r8, #-128)
    BIAS_LOAD
    END 21

    /* 22: a multiply that raises leaves the accumulators alone */
    CASE 22
    MULTIPLY
    r4 = r17
    MATMUL
    END 22
    SETUP
    AFTER_STORE
    DATA 22

    /* 23: so does a converting store, which would have cleared them */
    CASE 23
    MULTIPLY
    r6 = r17
    AFTER_STORE
    END 23
    SETUP
    AFTER_STORE
    DATA 23

    /* 24: a bias load that raises leaves the bias alone */
    CASE 24
    MULTIPLY
    r8 = r17
    BIAS_LOAD
    END 24
    SETUP
    AFTER_STORE
    DATA 24

    /* 25: a store that raises writes nothing: its range is bad, not Rs */
    CASE 25
    r0 = ##0x11111111
    memw(r16 + ##OUT) = r0
    MULTIPLY
    r7 = #0x1000
    AFTER_STORE
    END 25
    DATA 25

    r0 = ##(RESULTS + NCASES * 16)
    r1 = ##DONE
    memw(r0) = r1

#ifdef HOSTED
    r0 = memw(r29 + #56)
    syscfg = r0
    isync
    r0 = memw(r29 + #48)
    evb = r0
    r0 = memw(r29 + #52)
    ssr = r0
    isync
    r17:16 = memd(r29 + #0)
    r19:18 = memd(r29 + #8)
    r21:20 = memd(r29 + #16)
    r23:22 = memd(r29 + #24)
    r25:24 = memd(r29 + #32)
    r27:26 = memd(r29 + #40)
    { dealloc_return }
#endif

.Lspin:
    { jump .Lspin }
