/*
 * Hexagon HMX (Matrix eXtensions) State Definitions
 *
 * Copyright (c) Qualcomm Technologies, Inc. and/or its subsidiaries.
 * SPDX-License-Identifier: GPL-2.0-or-later
 *
 * This file defines the HMX state structures for pure TCG implementation.
 */

#ifndef HEXAGON_HMX_STATE_H
#define HEXAGON_HMX_STATE_H

#include <stdint.h>

/*
 * HMX Architecture Constants
 */
#define HMX_SPATIAL_DIM_FXP     64
#define HMX_SPATIAL_DIM_FP      32
#define HMX_OUTPUT_CHANNELS     32
#define HMX_INPUT_CHANNELS      32
#define HMX_NUM_ACC_SETS        2
#define HMX_NUM_CVT_AGES        3
#define HMX_NUM_BIAS_SETS       4
#define HMX_OUTPUT_WORD_BYTES   ((uint32_t)sizeof(uint32_t))
#define HMX_BIAS_HIGH_WORD_OFFSET 128
#define HMX_FXP_WEIGHTS_PER_WORD 4

#define HMX_ACT_CROUTON_SIZE    2048  /* 2KB crouton */
/* 4KB: 2 croutons */
#define HMX_ACT_CACHE_SIZE      (2 * HMX_ACT_CROUTON_SIZE)

/*
 * A fixed-point accumulator keeps two sub-columns, the products of the
 * activations with the low and with the high part of each weight.  `data` is
 * their sum, low + 16 * high, and `high` is kept to separate them again for
 * the :sc0 and :sc1 converts.
 */
typedef struct HmxAccFxp {
    int32_t data[HMX_SPATIAL_DIM_FXP][HMX_OUTPUT_CHANNELS] QEMU_ALIGNED(16);
    int32_t high[HMX_SPATIAL_DIM_FXP][HMX_OUTPUT_CHANNELS];
} HmxAccFxp;

/* FP accumulator cell storage: IEEE binary64 bit patterns */
typedef struct HmxAccFp {
    uint64_t data[HMX_SPATIAL_DIM_FP][HMX_OUTPUT_CHANNELS];
} HmxAccFp;

typedef struct HmxAccSet {
    HmxAccFxp fxp_primary;
    HmxAccFxp fxp_secondary;
    HmxAccFp  fp_primary;
    HmxAccFp  fp_secondary;
} HmxAccSet;

typedef struct HmxCvtStateFxp {
    uint16_t data[HMX_SPATIAL_DIM_FXP][HMX_OUTPUT_CHANNELS];
} HmxCvtStateFxp;

/* FP convert slot: one FP16 value, or an FP8 byte per spatial half */
typedef struct HmxCvtStateFp {
    uint16_t data[HMX_SPATIAL_DIM_FP][HMX_OUTPUT_CHANNELS];
} HmxCvtStateFp;

/*
 * Complete HMX state structure
 */
typedef struct HmxState {
    /* Accumulators: 2 sets for swap operation */
    HmxAccSet acc[HMX_NUM_ACC_SETS];

    /* Convert state: 3 ages for feedback operations */
    HmxCvtStateFxp cvt_fxp[HMX_NUM_CVT_AGES];
    HmxCvtStateFp  cvt_fp[HMX_NUM_CVT_AGES];

    /* Working buffer for current convert (feedback source) */
    HmxCvtStateFxp cvt_future_fxp;

    /* Bias registers: raw 64-bit values as loaded from memory */
    uint64_t bias_raw[HMX_NUM_BIAS_SETS][HMX_OUTPUT_CHANNELS];

    /*
     * Current accumulator set index (for swap).  The fixed-point and the FP
     * accumulators swap independently: mxswapacc and mxswapacc.hf.
     */
    uint32_t current_acc_set;
    uint32_t current_fp_acc_set;

    /* Activation cache (up to 2 croutons = 4KB for multi-tap) */
    uint8_t act_buffer[HMX_ACT_CACHE_SIZE] QEMU_ALIGNED(16);

    /*
     * Latched activation parameters (set by activation instruction,
     * used by subsequent weight multiply instruction)
     */
    uint32_t act_rs;        /* Latched Rs from activation instruction */
    uint32_t act_rt;        /* Latched Rt from activation instruction */
    bool act_fault;         /* for a paired multiply to raise */
    uint32_t act_format;    /* 0=spatial major, 1=channel major */
    uint32_t act_type;      /* HMX_ACT_UB, HMX_ACT_HF, HMX_ACT_F8 */
    uint8_t  is_f8_odd;     /* Rs[0]: FP8 activation reads odd byte of pair */
    uint8_t  fp8_odd_sel;   /* cvt Rs[11]: FP8 convert writes odd (1) half */

    /*
     * Multi-tap convolution state (computed by activation load,
     * used by weight multiply)
     */
    uint32_t format_offset;     /* SM=2, DM=0 */
    uint32_t tile_x_mask;
    uint32_t tile_y_mask;
    uint32_t tile_x_inc;
    uint32_t tile_y_inc;
    uint32_t fx;                /* filter x position from Rs */
    uint32_t fy;                /* filter y position from Rs */
    int32_t  ch_start;          /* pre-computed channel start (raw) */
    int32_t  ch_stop;           /* pre-computed channel stop (exclusive) */
    uint32_t y_start;           /* y tap start position */
    uint32_t y_stop;            /* y tap stop position */
    uint32_t y_dilate;          /* y dimension dilation flag */
    uint32_t blocks;            /* number of activation blocks (deep mode) */
    int32_t  dY;                /* offset to second activation crouton */
    uint32_t group_conv;        /* group conv flag (ch_start > ch_stop) */
    uint32_t group_size;        /* channels per group (32 if no group conv) */
    uint32_t group_count;       /* number of groups (1 if no group conv) */

    /* Weight vectors left to the fixed-point multiply of an activation */
    int32_t  mac_cycle_limit;

    /*
     * Deferred CVT pipeline commit state.
     *
     * Defers pipeline aging to commit_regs time.
     * When fb=0 and fb=2 run in the same packet, fb=2 sets cvt_advance=1
     * which overrides fb=0's cvt_advance=0, suppressing pipeline aging.
     * We emulate this by deferring the age+copy until the next consumer
     * (store or next fb=0 convert) needs the committed state.
     */
    uint32_t cvt_fxp_pending;      /* 1 = future has uncommitted data */
    uint32_t cvt_fxp_pending_age;  /* 1 = pipeline should age at commit */

    /*
     * Deferred accumulator clear/flip.
     * The clear takes effect after all of the instructions of a packet:
     * when two CVT instructions share a packet, both must read the same
     * accumulator.  So the clear+flip is deferred to the end of the packet.
     */
    uint32_t cvt_acc_clear_pending;
    uint32_t cvt_acc_clear_set;    /* Which acc set to clear */
} HmxState;

/*
 * Spatial mask constants and helper functions for multi-tap convolution
 */
#define HMX_SPATIAL_MASK_BITS_CM  0x7E0
#define HMX_SPATIAL_MASK_BITS_SM  0x783
#define HMX_MAX_TAP_ARRAY        64

/*
 * Scratch for one in-flight integer multiply on one CPU. The preparation
 * helpers read guest memory in instruction order. TCG consumes one tap at a
 * time. Nothing here is live at a guest instruction boundary.
 */
typedef struct HmxFxpRow {
    int32_t *acc;
    int32_t act_off;
} HmxFxpRow;

typedef struct HmxFxpTile {
    HmxFxpRow rows[HMX_SPATIAL_DIM_FXP];
    int32_t weights[HMX_INPUT_CHANNELS][HMX_OUTPUT_CHANNELS] QEMU_ALIGNED(16);
    uint8_t shift[HMX_INPUT_CHANNELS];
    uint32_t channels;
    uint32_t products[4] QEMU_ALIGNED(16);
    int x_tap[HMX_MAX_TAP_ARRAY], y_tap[HMX_MAX_TAP_ARRAY];
    int intra_x[HMX_MAX_TAP_ARRAY], intra_y[HMX_MAX_TAP_ARRAY];
    int nx, ny, width, height;
    int block, yt, xt, half;
    int stream, prev_vec, last_vec;
    uint32_t base, words[HMX_OUTPUT_CHANNELS];
    int ch_start, ch_stop, type, current_acc;
    bool deep, drop;
} HmxFxpTile;

static inline uint32_t hmx_get_spatial_mask(uint32_t in, uint32_t format_offset)
{
    return in & (format_offset ? HMX_SPATIAL_MASK_BITS_SM
                               : HMX_SPATIAL_MASK_BITS_CM);
}

static inline uint32_t hmx_get_masked_inc(uint32_t mask)
{
    return mask & (~mask + 1);  /* lowest set bit */
}

static inline int32_t hmx_inc_with_spatial_mask(int32_t in, int32_t inc,
                                                 int32_t mask)
{
    return (((in | ~mask) + (inc & mask)) & mask) | (in & ~mask);
}

static inline int32_t hmx_inc_with_spatial_mask_ovf(int32_t in, int32_t inc,
                                                     int32_t mask,
                                                     int32_t *overflow)
{
    int32_t out = hmx_inc_with_spatial_mask(in, inc, mask);
    *overflow = out < in;
    return out;
}

static inline int32_t hmx_inc_tap_with_dilate(int32_t in, int32_t inc,
                                               int32_t mask, int32_t dilate)
{
    int32_t out = hmx_inc_with_spatial_mask(in, inc, mask);
    if (inc == 0) {
        return -1;
    }
    if (dilate && out >= 0) {
        out = hmx_inc_with_spatial_mask(out, inc, mask);
    }
    return out;
}

/*
 * Enumerate positions from start to stop using masked increment.
 * Returns the number of valid indices stored in array.
 */
static inline int hmx_compute_indices(int start, int stop, int inc,
                                       int mask_msb, int dilate,
                                       int *array, int max_entries)
{
    int counter = 0;
    int value = start;
    while (value >= 0 && counter < max_entries) {
        array[counter] = value;
        value = hmx_inc_tap_with_dilate(value, inc, mask_msb, dilate);
        if (value > stop) {
            value = -1;
        }
        counter++;
    }
    return counter;
}

/*
 * Instruction parameter encoding for C helpers.
 */

/* Weight types for matmul_fxp (bits 7:0) */
#define HMX_WEI_B      0
#define HMX_WEI_SM     1
#define HMX_WEI_N      2
#define HMX_WEI_C      3
#define HMX_WEI_SC     4
#define HMX_WEI_B1     5
#define HMX_WEI_SB1    6
#define HMX_WEI_N_2X   7

/* Memory access modifier (bits 15:8) */
#define HMX_MOD_NORMAL  0
#define HMX_MOD_SINGLE  1
#define HMX_MOD_DR      2
#define HMX_MOD_DP      3
#define HMX_MOD_ABOVE   4
#define HMX_MOD_DI      5

/* Activation type (bits 3:0 of act_load params) */
#define HMX_ACT_UB     0

/* Activation format (bit 4 of act_load params) */
#define HMX_ACT_FMT_SM  0
#define HMX_ACT_FMT_DM  1

/* Activation modifier (bits 11:8 of act_load params) */
#define HMX_ACT_BLK    0
#define HMX_ACT_NOBLK  1
#define HMX_ACT_BLK_U  2
#define HMX_ACT_BLK_S  3
#define HMX_ACT_BLK_D  4

/* Macros to pack/unpack helper parameters */
#define HMX_PACK_WEI(type, mod)   ((type) | ((mod) << 8))
#define HMX_UNPACK_WEI_TYPE(p)    ((p) & 0xFF)
#define HMX_UNPACK_MOD(p)         (((p) >> 8) & 0xFF)
/* The packet of the weight load has no activation load */
#define HMX_WEI_NO_ACT            (1u << 16)

#define HMX_PACK_ACT(type, fmt, mod) \
    ((type) | ((fmt) << 4) | ((mod) << 8))
/* The packet has no weight load, and the load's slot: for its exceptions. */
#define HMX_ACT_ALONE             (1u << 16)
#define HMX_ACT_SLOT1             (1u << 17)
#define HMX_UNPACK_ACT_TYPE(p)    ((p) & 0xF)
#define HMX_UNPACK_ACT_FMT(p)    (((p) >> 4) & 0xF)
#define HMX_UNPACK_ACT_MOD(p)    (((p) >> 8) & 0xF)

#endif /* HEXAGON_HMX_STATE_H */
