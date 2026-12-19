/*
 * HMX convert-and-store: cvt.hf, cvt.uh:2x2 and the legacy
 * mxmem(Rs,Rt)...=acc forms.
 *
 * Unlike hmx_fp.c this also runs before v81.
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
/* Stride to the next page of output, taken by rows that wrap in y */
#define RT_DY 0x800u

static uint8_t act[TILE] __attribute__((aligned(TILE)));
static uint8_t wei[TILE] __attribute__((aligned(TILE)));
static uint32_t bias[64] __attribute__((aligned(256)));
static uint8_t out[2 * TILE] __attribute__((aligned(2 * TILE)));

/* One instruction, or one packet, that takes r0 and r1 */
#define INSN_R0_R1(words, r0, r1)                                       \
    do {                                                                \
        register uint32_t r0_ asm("r0") = (uint32_t)(r0);               \
        register uint32_t r1_ asm("r1") = (uint32_t)(r1);               \
        asm volatile(words : : "r"(r0_), "r"(r1_) : "memory");          \
    } while (0)

/* An activation load and the weight load that multiplies it */
#define MATMUL(words)                                                   \
    do {                                                                \
        register uint32_t r0_ asm("r0") = (uint32_t)act;                \
        register uint32_t r1_ asm("r1") = RT_SM | (31u << 2);           \
        register uint32_t r2_ asm("r2") = (uint32_t)wei;                \
        register uint32_t r3_ asm("r3") = TILE - 1;                     \
        asm volatile(words : : "r"(r0_), "r"(r1_), "r"(r2_), "r"(r3_)   \
                     : "memory");                                       \
    } while (0)

static void load_bias(uint32_t lo, uint32_t hi)
{
    for (int c = 0; c < 32; c++) {
        bias[c] = lo;
        bias[c + 32] = hi;
    }
    /* bias = mxmem2(r0) */
    INSN_R0_R1(".word 0x9200c3fe\n", bias, 0);
}

static void matmul_hf(void)
{
    asm volatile(".word 0xa6e0c013    /* mxclracc.hf */\n" : : : "memory");
    /* activation.hf = mxmem(r0,r1); weight.hf = mxmem(r2,r3) */
    MATMUL(".word 0x920041e4\n.word 0x9202e3ef\n");
}

/* cvt.hf = acc(r0) */
static void cvt_hf(uint32_t rs)
{
    INSN_R0_R1(".word 0xa6e0da10\n", rs, 0);
}

/* mxmem(r0,r1) = cvt */
static void store_cvt(void *addr)
{
    INSN_R0_R1(".word 0xa6e0c118\n", addr, RT_SM);
}

/* USR.FPCOPROC_INFNAN and USR.FPCOPROC_NANPROP */
#define FP_INFNAN  1
#define FP_NANPROP 2

static uint32_t get_usr(void)
{
    uint32_t usr;

    asm volatile("%0 = usr\n" : "=r"(usr));
    return usr;
}

static void set_fp_mode(uint32_t mode)
{
    uint32_t usr = (get_usr() & ~(3u << 20)) | (mode << 20);

    asm volatile("usr = %0\n" : : "r"(usr) : "usr");
}

/* The integer v, |v| < 2048, as FP16 */
static uint16_t fp16(int v)
{
    uint32_t mag = v < 0 ? -v : v;
    int e;

    if (mag == 0) {
        return 0;
    }
    e = 31 - __builtin_clz(mag);
    return (v < 0 ? 0x8000 : 0) | ((e + 15) << 10) |
           ((mag << (10 - e)) & 0x3ff);
}

/* Where element (s, oc) of an FP16 output tile is, in bytes */
static int hf_offset(int s, int oc)
{
    return (s >> 1) * 128 + oc * 4 + (s & 1) * 2;
}

static uint16_t get16(const uint8_t *p)
{
    return p[0] | (p[1] << 8);
}

/*
 * Only input channel 0 is non-zero, so that accumulator (s, oc) is
 * activation(s) * weight(oc).
 */
static int act_value(int s)
{
    return s - 15;
}

static int wei_value(int oc)
{
    static const int w[] = { 1, -1, 2, -4 };
    return w[oc % 4];
}

static void setup_hf(void)
{
    memset(act, 0, sizeof(act));
    memset(wei, 0, sizeof(wei));
    for (int s = 0; s < 32; s++) {
        uint16_t v = fp16(act_value(s));
        memcpy(act + hf_offset(s, 0), &v, sizeof(v));
    }
    for (int oc = 0; oc < 32; oc++) {
        uint16_t v = fp16(wei_value(oc));
        memcpy(wei + oc * 4, &v, sizeof(v));
    }
}

/* Bias registers, and what each does to an accumulator value */
static const struct {
    uint32_t lo, hi;
} BIAS[] = {
    /* scale 1.0 */
    { 0x3c00, 0 },
    /* negate */
    { 0x3c00, 1u << 10 },
    /* output bias -5.0 */
    { 0xc5003c00, 0 },
    /* shape max(acc, 0), then negate: a negative result from a clamped one */
    { 0x3c00, (2u << 8) | (1u << 10) },
};

#define NUM_BIAS ((int)ARRAY_SIZE(BIAS))

static int biased(int b, int acc)
{
    switch (b) {
    case 1:
        return -acc;
    case 2:
        return acc - 5;
    case 3:
        return -(acc > 0 ? acc : 0);
    default:
        return acc;
    }
}

/* Check an FP16 tile against the biased products, or against biased zeros */
static void check_tile(int line, const uint8_t *tile, int b, int relu,
                       int zero_acc)
{
    for (int s = 0; s < 32; s++) {
        for (int oc = 0; oc < 32; oc++) {
            int acc = zero_acc ? 0 : act_value(s) * wei_value(oc);
            int v = biased(b, acc);

            if (relu && v < 0) {
                v = 0;
            }
            if (get16(tile + hf_offset(s, oc)) != fp16(v)) {
                printf("ERROR at line %d: bias %d [%d][%d]: 0x%04x != 0x%04x\n",
                       line, b, s, oc, get16(tile + hf_offset(s, oc)), fp16(v));
                err++;
                return;
            }
        }
    }
}

static void check_untouched(int line, const uint8_t *p, int len)
{
    for (int i = 0; i < len; i++) {
        if (p[i] != 0x11) {
            printf("ERROR at line %d: byte %d written\n", line, i);
            err++;
            return;
        }
    }
}

/* The FP mode bits of USR can be written. */
static void test_usr_fp_mode(void)
{
    for (int mode = 3; mode >= 0; mode--) {
        set_fp_mode(mode);
        check32((get_usr() >> 20) & 3, mode);
    }
}

/* cvt.hf of one product, act * wei, with one bias value */
static uint16_t product_hf(uint16_t a, uint16_t w, uint32_t lo, uint32_t hi,
                           uint32_t rs)
{
    memset(act, 0, sizeof(act));
    memset(wei, 0, sizeof(wei));
    memcpy(act, &a, sizeof(a));
    memcpy(wei, &w, sizeof(w));
    load_bias(lo, hi);
    matmul_hf();
    cvt_hf(rs);
    memset(out, 0x11, sizeof(out));
    store_cvt(out);
    return get16(out);
}

/* Rs of cvt.hf */
#define CVT_NO_RELU 2
#define CVT_MAXNORM 0x40

/* With USR.FPCOPROC_INFNAN clear, 31 is an ordinary exponent. */
static void test_exp31(void)
{
    set_fp_mode(0);
    /* 2^16 * 0.25 */
    check16(product_hf(0x7c00, 0x3400, 0x3c00, 0, CVT_NO_RELU), 0x7400);
    /* A scale of 2^16 */
    check16(product_hf(0x3800, 0x3c00, 0x7c00, 0, CVT_NO_RELU), 0x7800);
    /* An output bias of -(2^16), added to 2^14 */
    check16(product_hf(0x7c00, 0x3400, 0xfc003c00, 0, CVT_NO_RELU), 0xfa00);
    /* An accumulator bias of 2^16, scaled by 0.25 */
    check16(product_hf(0, 0, 0x3400, 0x7c000000, CVT_NO_RELU), 0x7400);
}

/* The convert drops bits that a wider intermediate would have kept. */
static void test_precision(void)
{
    for (int mode = 0; mode < 4; mode++) {
        set_fp_mode(mode);
        check16(product_hf(0xb8d7, 0x3f0f, 0xac31, 0, CVT_NO_RELU), 0x2c79);
    }
    set_fp_mode(0);
}

/* Overflow, Inf and NaN results in each of the USR FP modes */
static void test_fp_overflow(void)
{
    /* Indexed by mode: FP_INFNAN is bit 0, FP_NANPROP bit 1 */
    static const struct {
        uint16_t a, w;
        uint16_t plain[4], maxnorm[4];
    } T[] = {
        /* 65504 * 4 */
        { 0x7bff, 0x4400,
          { 0x7fff, 0x7c00, 0x7fff, 0x7c00 },
          { 0x7bff, 0x7bff, 0x7bff, 0x7bff } },
        { 0xfbff, 0x4400,
          { 0xffff, 0xfc00, 0xffff, 0xfc00 },
          { 0xfbff, 0xfbff, 0xfbff, 0xfbff } },
        /* 2^16, or Inf, times 1 and times 0.5 */
        { 0x7c00, 0x3c00,
          { 0x7c00, 0x7c00, 0x7c00, 0x7c00 },
          { 0x7c00, 0x7bff, 0x7c00, 0x7bff } },
        { 0x7c00, 0x3800,
          { 0x7800, 0x7c00, 0x7800, 0x7c00 },
          { 0x7800, 0x7bff, 0x7800, 0x7bff } },
        /* 0 times 2^16, or Inf, which is a NaN */
        { 0x0000, 0x7c00,
          { 0x0000, 0xffff, 0x0000, 0xffff },
          { 0x0000, 0xfbff, 0x0000, 0xffff } },
    };

    for (int mode = 0; mode < 4; mode++) {
        set_fp_mode(mode);
        for (int i = 0; i < (int)ARRAY_SIZE(T); i++) {
            check16(product_hf(T[i].a, T[i].w, 0x3c00, 0, CVT_NO_RELU),
                    T[i].plain[mode]);
            check16(product_hf(T[i].a, T[i].w, 0x3c00, 0,
                               CVT_NO_RELU | CVT_MAXNORM),
                    T[i].maxnorm[mode]);
        }
    }

    /*
     * With Inf and NaN, min(acc, 0) and max(acc, 0) shapes replace a NaN
     * with 0 unless NaNs are propagated.  So does the ReLU.
     */
    for (int nanprop = 0; nanprop < 2; nanprop++) {
        set_fp_mode(FP_INFNAN | (nanprop ? FP_NANPROP : 0));
        for (int shape = 1; shape <= 2; shape++) {
            /* scale 1.0, output bias 1.0 */
            check16(product_hf(0, 0x7c00, 0x3c003c00, shape << 8, CVT_NO_RELU),
                    nanprop ? 0xffff : 0x3c00);
        }
        check16(product_hf(0, 0x7c00, 0x3c00, 0, 0), nanprop ? 0xffff : 0);
    }
    set_fp_mode(0);
}

/* Rs of cvt is only read, though the convert takes its controls from it. */
#define CHECK_CVT_KEEPS_RS(word, val)                                   \
    do {                                                                \
        register uint32_t r0_ asm("r0") = (val);                        \
        asm volatile(word : "+r"(r0_) : : "memory");                    \
        check32(r0_, val);                                              \
    } while (0)

static void test_cvt_keeps_rs(void)
{
    CHECK_CVT_KEEPS_RS(".word 0xa6e0d710\n", 3);        /* cvt.ub */
    CHECK_CVT_KEEPS_RS(".word 0xa6e0d810\n", 3);        /* cvt.uh:2x1 */
    CHECK_CVT_KEEPS_RS(".word 0xa6e0da10\n", 0x103);    /* cvt.hf */
}

/* Bit 1 of Rs clear turns negative results into 0. */
static void test_cvt_relu(void)
{
    setup_hf();
    for (int b = 0; b < NUM_BIAS; b++) {
        for (int rs = 0; rs <= 2; rs += 2) {
            load_bias(BIAS[b].lo, BIAS[b].hi);
            matmul_hf();
            cvt_hf(rs);
            memset(out, 0x11, sizeof(out));
            store_cvt(out);
            check_tile(__LINE__, out, b, rs == 0, 0);
        }
    }
}

/* mxmem(Rs,Rt):{before,after}[:retain][:pos].hf = acc */
static const struct {
    int before, retain, pos;
} LEGACY_HF[] = {
    { 0, 0, 0 },
    { 0, 0, 1 },
    { 0, 1, 0 },
    { 0, 1, 1 },
    { 1, 0, 0 },
    { 1, 0, 1 },
    { 1, 1, 0 },
    { 1, 1, 1 },
};

static void legacy_hf(int form, void *addr, uint32_t rt)
{
    switch (form) {
    case 0:
        INSN_R0_R1(".word 0xa6e0e104\n", addr, rt);
        break;
    case 1:
        INSN_R0_R1(".word 0xa6e0e109\n", addr, rt);
        break;
    case 2:
        INSN_R0_R1(".word 0xa6e0e10c\n", addr, rt);
        break;
    case 3:
        INSN_R0_R1(".word 0xa6e0e10d\n", addr, rt);
        break;
    case 4:
        INSN_R0_R1(".word 0xa6e0e100\n", addr, rt);
        break;
    case 5:
        INSN_R0_R1(".word 0xa6e0e101\n", addr, rt);
        break;
    case 6:
        INSN_R0_R1(".word 0xa6e0e108\n", addr, rt);
        break;
    case 7:
        INSN_R0_R1(".word 0xa6e0e105\n", addr, rt);
        break;
    }
}

static void test_legacy_hf(void)
{
    static uint8_t next[TILE] __attribute__((aligned(TILE)));

    setup_hf();
    for (int b = 0; b < NUM_BIAS; b++) {
        for (int f = 0; f < (int)ARRAY_SIZE(LEGACY_HF); f++) {
            load_bias(BIAS[b].lo, BIAS[b].hi);
            matmul_hf();

            memset(out, 0x11, sizeof(out));
            legacy_hf(f, out, RT_SM);
            if (LEGACY_HF[f].before) {
                /* At offset 0 there is nothing before the split. */
                check_untouched(__LINE__, out, TILE);
            } else {
                check_tile(__LINE__, out, b, LEGACY_HF[f].pos, 0);
            }

            /* The result is also left for mxmem(..)=cvt. */
            memset(out, 0x11, sizeof(out));
            store_cvt(out);
            check_tile(__LINE__, out, b, LEGACY_HF[f].pos, 0);

            /* Accumulator: kept with :retain, else cleared. */
            memset(next, 0x11, sizeof(next));
            legacy_hf(0, next, RT_SM);
            check_tile(__LINE__, next, b, 0, !LEGACY_HF[f].retain);
        }
    }
}

enum placement { PLACE_HF, PLACE_UB, PLACE_UB_CM, PLACE_UH };

static void legacy_store(enum placement kind, int before, void *addr,
                         uint32_t rt)
{
    switch (kind) {
    case PLACE_HF:
        legacy_hf(before ? 4 : 0, addr, rt);
        return;
    case PLACE_UB:
        if (before) {
            INSN_R0_R1(".word 0xa6e0c102\n", addr, rt); /* before.ub */
        } else {
            INSN_R0_R1(".word 0xa6e0c106\n", addr, rt); /* after.ub */
        }
        return;
    case PLACE_UB_CM:
        if (before) {
            INSN_R0_R1(".word 0xa6e0c103\n", addr, rt); /* before:cm.ub */
        } else {
            INSN_R0_R1(".word 0xa6e0c107\n", addr, rt); /* after:cm.ub */
        }
        return;
    case PLACE_UH:
        if (before) {
            INSN_R0_R1(".word 0xa6e0e113\n", addr, rt); /* before.uh:2x2 */
        } else {
            INSN_R0_R1(".word 0xa6e0e11b\n", addr, rt); /* after.uh:2x2 */
        }
        return;
    }
}

/* Leave a different value in every accumulator a tile shows. */
static void placement_matmul(enum placement kind)
{
    memset(act, 0, sizeof(act));
    memset(wei, 0, sizeof(wei));
    if (kind == PLACE_HF) {
        for (int s = 0; s < 32; s++) {
            uint16_t v = fp16(s + 1);
            memcpy(act + hf_offset(s, 0), &v, sizeof(v));
        }
        for (int oc = 0; oc < 32; oc++) {
            uint16_t v = fp16(1 + oc % 4);
            memcpy(wei + oc * 4, &v, sizeof(v));
        }
        load_bias(0x3c00, 0);
        matmul_hf();
    } else {
        for (int s = 0; s < 64; s++) {
            act[(s >> 2) * 128 + (s & 3)] = s + (kind == PLACE_UH ? 100 : 1);
        }
        for (int oc = 0; oc < 32; oc++) {
            wei[oc * 4] = kind == PLACE_UH ? 100 + oc : 1 + oc % 2;
        }
        /*
         * Exponent 24 and nothing else: a .ub output is the accumulator.
         * For .uh:2x2, exponent 16 gives distinct unsaturated halfwords.
         */
        load_bias((kind == PLACE_UH ? 16u : 24u) << 10, 0);
        asm volatile(".word 0xa6e0c011    /* mxclracc */\n" : : : "memory");
        /* activation.ub = mxmem(r0,r1); weight.b = mxmem(r2,r3) */
        MATMUL(".word 0x920041ec\n.word 0x9202e3e0\n");
    }
}

/*
 * A legacy store at an offset within the tile writes the positions from
 * that x offset on ("after") or up to it ("before").  The tile is rotated
 * by the offset in x and in y, and rows that wrap in y go to the next page.
 * An FP16 element is not split: .hf ignores bit 0 of the offset.  A .uh:2x2
 * result is for a pair of channels, so half as many are written.
 */
static void test_placement(enum placement kind)
{
    static const uint32_t offsets[] = { 0, 2, 0x80, 0x82, 0x200, 0x281 };
    static const uint32_t cm_offsets[] = { 0, 0x20, 0x80, 0xa0, 0x200, 0x2c0 };
    static uint8_t tile[TILE] __attribute__((aligned(TILE)));
    static uint8_t expect[2 * TILE];
    int cm = kind == PLACE_UB_CM;
    int channels = kind == PLACE_UH ? 16 : 32;
    uint32_t mask = cm ? 0x7e0 : 0x783;

    /* The tile as stored at offset 0 */
    placement_matmul(kind);
    memset(tile, 0x11, sizeof(tile));
    legacy_store(kind, 0, tile, cm ? 0x600 : RT_SM);
    if (kind == PLACE_HF) {
        for (int s = 0; s < 32; s++) {
            for (int oc = 0; oc < 32; oc++) {
                check16(get16(tile + hf_offset(s, oc)),
                        fp16((s + 1) * (1 + oc % 4)));
            }
        }
    } else if (kind != PLACE_UH) {
        for (int s = 0; s < 64; s++) {
            for (int oc = 0; oc < 32; oc++) {
                int at = cm ? s * 32 + oc : (s >> 2) * 128 + oc * 4 + (s & 3);
                check32(tile[at], (s + 1) * (1 + oc % 2));
            }
        }
    }

    for (int i = 0; i < (int)ARRAY_SIZE(offsets); i++) {
        for (int before = 0; before < 2; before++) {
            for (uint32_t dy = 0; dy <= RT_DY; dy += RT_DY) {
                uint32_t rt = (cm ? 0x600 : RT_SM) | dy;
                uint32_t off = cm ? cm_offsets[i] : offsets[i];
                uint32_t xm = ~rt & mask, ym = rt & mask;
                uint32_t eff = kind == PLACE_HF ? off & ~1u : off;
                uint32_t xoff = eff & xm, yoff = eff & ym;

                memset(expect, 0x11, sizeof(expect));
                for (int p = 0; p < 64; p++) {
                    uint32_t sa = cm ? p << 5 : ((p >> 2) << 7) | (p & 3);
                    uint32_t x = sa & xm, y = sa & ym;
                    uint32_t from, row;

                    if ((x < xoff) != before) {
                        continue;
                    }
                    from = ((x - xoff) & xm) | ((y - yoff) & ym);
                    row = y < yoff ? dy : 0;
                    for (int oc = 0; oc < channels; oc++) {
                        int c = cm ? oc : oc * 4;
                        expect[row + sa + c] = tile[from + c];
                    }
                }

                placement_matmul(kind);
                memset(out, 0x11, sizeof(out));
                legacy_store(kind, before, out + off, rt);
                if (memcmp(out, expect, sizeof(out))) {
                    printf("ERROR: kind %d rt 0x%x offset 0x%x %s\n",
                           kind, (unsigned)rt, (unsigned)off,
                           before ? "before" : "after");
                    err++;
                }
            }
        }
    }
}

/*
 * .uh:2x2 combines pairs of spatial positions and of channels.  The legacy
 * store and cvt.uh:2x2 give the same result, which is in the odd channel of
 * each pair in the convert buffer.  Their stores write one channel per pair.
 */
static void test_uh2x2(void)
{
    static const struct {
        int row, pair, half;
        uint16_t value;
    } T[] = {
        { 0, 0, 0, 0x2828 }, { 0, 0, 1, 0x28f3 }, { 0, 1, 1, 0x29c3 },
        { 0, 14, 0, 0xcd80 }, { 1, 5, 0, 0x2de1 }, { 2, 15, 1, 0xc960 },
    };
    static uint8_t tile[TILE] __attribute__((aligned(TILE)));
    static uint8_t next[TILE] __attribute__((aligned(TILE)));

    placement_matmul(PLACE_UH);
    memset(tile, 0x11, sizeof(tile));
    legacy_store(PLACE_UH, 0, tile, RT_SM);
    for (int i = 0; i < (int)ARRAY_SIZE(T); i++) {
        check16(get16(tile + T[i].row * 128 + T[i].pair * 4 + T[i].half * 2),
                T[i].value);
    }
    for (int row = 0; row < 16; row++) {
        check_untouched(__LINE__, tile + row * 128 + 64, 64);
    }

    /* What the legacy store leaves for mxmem(..)=cvt */
    memset(out, 0x11, sizeof(out));
    store_cvt(out);
    for (int row = 0; row < 16; row++) {
        for (int i = 0; i < 64; i++) {
            int pair = i / 4, at = row * 128 + pair * 8 + i % 4;

            if (out[at] != 0 || out[at + 4] != tile[row * 128 + i]) {
                printf("ERROR at line %d: row %d byte %d\n", __LINE__, row, i);
                err++;
                return;
            }
        }
    }

    /* cvt.uh = acc(r0):2x2, all channels, no ReLU */
    placement_matmul(PLACE_UH);
    memset(next, 0x11, sizeof(next));
    INSN_R0_R1(".word 0xa6e0d910\n", 0x602, 0);
    INSN_R0_R1(".word 0xa6e0c11a\n", next, RT_SM); /* mxmem(r0,r1):2x2=cvt */
    check32(memcmp(next, tile, sizeof(next)), 0);
}

/*
 * .uh:2x1 scales by 1.frac.  BIAS[30:23], which is part of the output bias of
 * a .ub convert, has no effect on it.
 */
static void test_uh2x1_scale(void)
{
    static const uint32_t EXTRA[] = { 0, 0xffu << 23 };
    static const struct {
        int channel;
        uint16_t value;
    } T[] = {
        { 0, 0x4f2c }, { 1, 0x4ff6 }, { 30, 0x9c3c }, { 31, 0x9d08 },
    };

    for (int e = 0; e < (int)ARRAY_SIZE(EXTRA); e++) {
        /* mxmem(r0,r1):after.uh = acc:2x1, then cvt.uh=acc(r0):2x1 */
        for (int cvt = 0; cvt < 2; cvt++) {
            placement_matmul(PLACE_UH);
            load_bias((16u << 10) | 0x3ff | EXTRA[e], 0);
            memset(out, 0x11, sizeof(out));
            if (cvt) {
                INSN_R0_R1(".word 0xa6e0d810\n", 2, 0);
                store_cvt(out);
            } else {
                INSN_R0_R1(".word 0xa6e0e10b\n", out, RT_SM);
            }
            for (int i = 0; i < (int)ARRAY_SIZE(T); i++) {
                check16(get16(out + T[i].channel * 4), T[i].value);
            }
        }
    }
}

int main(void)
{
    test_usr_fp_mode();
    test_exp31();
    test_precision();
    test_fp_overflow();
    test_cvt_relu();
    test_cvt_keeps_rs();
    test_legacy_hf();
    test_placement(PLACE_HF);
    test_placement(PLACE_UB);
    test_placement(PLACE_UB_CM);
    test_placement(PLACE_UH);
    test_uh2x1_scale();
    test_uh2x2();

    puts(err ? "FAIL" : "PASS");
    return err;
}
