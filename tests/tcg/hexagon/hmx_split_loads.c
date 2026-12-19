/*
 * HMX matrix multiplies need the activation load and the weight load in
 * one packet.  In separate packets each still reads memory, but nothing
 * is multiplied and no exception is raised.
 *
 * The assembler rejects a lone load, so the loads are given as .word.
 *
 * Copyright (c) Qualcomm Technologies, Inc. and/or its subsidiaries.
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#ifdef __linux__
#include <setjmp.h>
#include <signal.h>
#include <sys/mman.h>
#endif

int err;

#include "hex_test.h"

#define TILE 2048
/* Activation spatial mask YYYXX: the usual Rt of a store */
#define RT_SM (0xeu << 7)

static uint8_t act[TILE] __attribute__((aligned(TILE)));
static uint8_t wei[TILE] __attribute__((aligned(TILE)));
static uint32_t bias[64] __attribute__((aligned(256)));
static uint8_t out[TILE] __attribute__((aligned(TILE)));

/* One instruction, or one packet, that takes r0 and r1 */
#define INSN_R0_R1(words, r0, r1)                                       \
    do {                                                                \
        register uint32_t r0_ asm("r0") = (uint32_t)(r0);               \
        register uint32_t r1_ asm("r1") = (uint32_t)(r1);               \
        asm volatile(words : : "r"(r0_), "r"(r1_) : "memory");          \
    } while (0)

/* The activation load takes r0 and r1, the weight load r2 and r3 */
#define LOADS(words, act_addr, wei_addr)                                \
    do {                                                                \
        register uint32_t r0_ asm("r0") = (uint32_t)(act_addr);         \
        register uint32_t r1_ asm("r1") = RT_SM | (31u << 2);           \
        register uint32_t r2_ asm("r2") = (uint32_t)(wei_addr);         \
        register uint32_t r3_ asm("r3") = TILE - 1;                     \
        asm volatile(words : : "r"(r0_), "r"(r1_), "r"(r2_), "r"(r3_)   \
                     : "memory");                                       \
    } while (0)

/* The loads and the store of one of the two accumulator types */
typedef struct {
    const char *name;
    void (*clear)(void);
    void (*both)(const void *, const void *);
    void (*act_only)(const void *, const void *);
    void (*wei_only)(const void *, const void *);
    void (*store)(void);
} Type;

/* mxclracc */
static void fxp_clear(void)
{
    asm volatile(".word 0xa6e0c011\n" : : : "memory");
}

/* { activation.ub = mxmem(r0,r1); weight.b = mxmem(r2,r3) } */
static void fxp_both(const void *a, const void *w)
{
    LOADS(".word 0x920041ec\n.word 0x9202e3e0\n", a, w);
}

static void fxp_act(const void *a, const void *w)
{
    LOADS(".word 0x9200c1ec\n", a, w);
}

static void fxp_wei(const void *a, const void *w)
{
    LOADS(".word 0x9202e3e0\n", a, w);
}

/* mxmem(r0,r1):after.ub = acc */
static void fxp_store(void)
{
    INSN_R0_R1(".word 0xa6e0c106\n", out, RT_SM);
}

/* mxclracc.hf */
static void fp_clear(void)
{
    asm volatile(".word 0xa6e0c013\n" : : : "memory");
}

/* { activation.hf = mxmem(r0,r1); weight.hf = mxmem(r2,r3) } */
static void fp_both(const void *a, const void *w)
{
    LOADS(".word 0x920041e4\n.word 0x9202e3ef\n", a, w);
}

static void fp_act(const void *a, const void *w)
{
    LOADS(".word 0x9200c1e4\n", a, w);
}

static void fp_wei(const void *a, const void *w)
{
    LOADS(".word 0x9202e3ef\n", a, w);
}

/* mxmem(r0,r1):after.hf = acc */
static void fp_store(void)
{
    INSN_R0_R1(".word 0xa6e0e104\n", out, RT_SM);
}

static const Type FXP = {
    "fxp", fxp_clear, fxp_both, fxp_act, fxp_wei, fxp_store
};
static const Type FP = {
    "fp", fp_clear, fp_both, fp_act, fp_wei, fp_store
};

static void load_bias(uint32_t lo)
{
    for (int c = 0; c < 32; c++) {
        bias[c] = lo;
        bias[c + 32] = 0;
    }
    /* bias = mxmem2(r0) */
    INSN_R0_R1(".word 0x9200c3fe\n", bias, 0);
}

static uint8_t ZERO[TILE], ONCE[TILE];

static void expect(const Type *t, int line, const uint8_t *tile)
{
    memset(out, 0x11, sizeof(out));
    t->store();
    if (memcmp(out, tile, TILE)) {
        printf("ERROR at line %d: %s accumulator\n", line, t->name);
        err++;
    }
}

#define EXPECT(tile) expect(t, __LINE__, tile)

static void test_split(const Type *t)
{
    memset(out, 0x11, sizeof(out));
    t->clear();
    t->store();
    memcpy(ZERO, out, TILE);

    t->clear();
    t->both(act, wei);
    memset(out, 0x11, sizeof(out));
    t->store();
    memcpy(ONCE, out, TILE);
    if (!memcmp(ZERO, ONCE, TILE)) {
        printf("ERROR: %s matmul has no effect\n", t->name);
        err++;
    }

    /* Activation, then weight */
    t->clear();
    t->act_only(act, wei);
    t->wei_only(act, wei);
    EXPECT(ZERO);

    /* Weight, then activation */
    t->clear();
    t->wei_only(act, wei);
    t->act_only(act, wei);
    EXPECT(ZERO);

    /* A lone load does not multiply what an earlier packet loaded */
    t->clear();
    t->both(act, wei);
    t->wei_only(act, wei);
    EXPECT(ONCE);

    t->clear();
    t->both(act, wei);
    t->act_only(act, wei);
    EXPECT(ONCE);

    /* And it leaves nothing behind that the next pair would use */
    t->clear();
    t->act_only(act, wei);
    t->wei_only(act, wei);
    t->both(act, wei);
    EXPECT(ONCE);
}

#ifdef __linux__
static sigjmp_buf env;

static void handler(int sig)
{
    siglongjmp(env, 1);
}

static bool faults(void (*load)(const void *, const void *),
                   const void *act_addr, const void *wei_addr)
{
    if (sigsetjmp(env, 1)) {
        return true;
    }
    load(act_addr, wei_addr);
    return false;
}

/* A lone load still accesses memory */
static void test_fault(const Type *t)
{
    struct sigaction sa = { .sa_handler = handler };
    struct sigaction old;
    uint8_t *bad = mmap(NULL, TILE * 2, PROT_NONE,
                        MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);

    check32(bad != MAP_FAILED, 1);
    sigaction(SIGSEGV, &sa, &old);
    check32(faults(t->act_only, bad, wei), true);
    check32(faults(t->wei_only, act, bad), true);
    sigaction(SIGSEGV, &old, NULL);
    munmap(bad, TILE * 2);
}
#endif

int main()
{
    /* FXP activations of 100 and weights of 100 */
    memset(act, 100, sizeof(act));
    memset(wei, 100, sizeof(wei));
    load_bias(8 << 10);         /* FXP scale */
    test_split(&FXP);
#ifdef __linux__
    test_fault(&FXP);
#endif

    /* FP16 1.0 for both */
    for (int i = 0; i < TILE; i += 2) {
        act[i] = wei[i] = 0x00;
        act[i + 1] = wei[i + 1] = 0x3c;
    }
    /* A scale of 1.0, which before v73 is an output bias of 0 */
    load_bias(__HEXAGON_ARCH__ >= 73 ? 0x3c00 : 0);
    test_split(&FP);
#ifdef __linux__
    test_fault(&FP);
#endif

    puts(err ? "FAIL" : "PASS");
    return err ? 1 : 0;
}
