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
#define HMX_NUM_ACC_SETS        2
#define HMX_NUM_CVT_AGES        3
#define HMX_NUM_BIAS_SETS       4
#define HMX_OUTPUT_WORD_BYTES   ((uint32_t)sizeof(uint32_t))
#define HMX_BIAS_HIGH_WORD_OFFSET 128

#define HMX_ACT_CROUTON_SIZE    2048
#define HMX_ACT_CACHE_SIZE      (2 * HMX_ACT_CROUTON_SIZE)

typedef struct HmxAccFxp {
    int32_t data[HMX_SPATIAL_DIM_FXP][HMX_OUTPUT_CHANNELS] QEMU_ALIGNED(16);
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
    uint8_t act_buffer[HMX_ACT_CACHE_SIZE];

    /*
     * Latched activation parameters (set by activation instruction,
     * used by subsequent weight multiply instruction)
     */
    uint32_t act_rs;        /* Latched Rs from activation instruction */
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

#endif /* HEXAGON_HMX_STATE_H */
