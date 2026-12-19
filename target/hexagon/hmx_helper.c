/*
 * Hexagon HMX (Matrix eXtensions) Helper Functions
 *
 * Copyright (c) Qualcomm Technologies, Inc. and/or its subsidiaries.
 * SPDX-License-Identifier: GPL-2.0-or-later
 *
 * TCG helper implementations for HMX coprocessor instructions.
 */

#include "qemu/osdep.h"
#include "qemu/host-utils.h"
#include "qemu/memalign.h"
#include "cpu.h"
#include "exec/helper-proto.h"
#include "accel/tcg/cpu-loop.h"
#include "accel/tcg/probe.h"
#include "exec/target_page.h"
#include "exec/tlb-flags.h"
#include "accel/tcg/cpu-ldst.h"
#include "hmx_state.h"

static inline const HmxConfig *hmx_cfg_from_env(CPUHexagonState *env)
{
    return &env_archcpu(env)->hmx_cfg;
}

static inline HexagonVersion hmx_cpu_version(CPUHexagonState *env)
{
    return env_archcpu(env)->cfg.hex_def->hex_version;
}

/*
 * M8_mxclracc - clear both FXP accumulator sets (primary and secondary).
 */
void HELPER(hmx_clracc)(CPUHexagonState *env)
{
    HmxState *hmx = env->hmx_state;

    memset(&hmx->acc[0].fxp_primary, 0, sizeof(HmxAccFxp));
    memset(&hmx->acc[0].fxp_secondary, 0, sizeof(HmxAccFxp));
    memset(&hmx->acc[1].fxp_primary, 0, sizeof(HmxAccFxp));
    memset(&hmx->acc[1].fxp_secondary, 0, sizeof(HmxAccFxp));
}

/* M8_mxclracc_hf - clear both FP accumulator sets. */
void HELPER(hmx_clracc_hf)(CPUHexagonState *env)
{
    HmxState *hmx = env->hmx_state;
    memset(&hmx->acc[0].fp_primary, 0, sizeof(HmxAccFp));
    memset(&hmx->acc[0].fp_secondary, 0, sizeof(HmxAccFp));
    memset(&hmx->acc[1].fp_primary, 0, sizeof(HmxAccFp));
    memset(&hmx->acc[1].fp_secondary, 0, sizeof(HmxAccFp));
}

/*
 * HMX reaches memory in VTCM only, and raises the coprocessor memory
 * exception for anything else.  A load or store with a range in Rt also
 * raises it if the range, from Rs rounded down to @align, leaves Rs's page.
 * User mode emulation has no VTCM, so checks nothing.
 */
static inline uint32_t hmx_range_end(uint32_t rs, uint32_t rt, uint32_t align)
{
    return (rs & ~(align - 1)) + rt;
}

static bool hmx_vtcm_ok(CPUHexagonState *env, uint32_t rs, uint32_t end,
                        MMUAccessType access_type, uintptr_t ra)
{
#ifdef CONFIG_USER_ONLY
    return true;
#else
    return hexagon_hmx_vtcm_ok(env, rs, end, access_type, ra);
#endif
}

/* An instruction with a single memory access, from @slot */
static void hmx_check_vtcm(CPUHexagonState *env, uint32_t rs, uint32_t end,
                           MMUAccessType access_type, int slot, uintptr_t ra)
{
    if (!hmx_vtcm_ok(env, rs, end, access_type, ra)) {
#ifndef CONFIG_USER_ONLY
        hexagon_hmx_fault(env, rs, slot, ra);
#endif
    }
}

/*
 * A weight load.  If it multiplies, its range is checked too, and it raises
 * the exception for its activation load as well as its own.
 */
static void hmx_check_wei(CPUHexagonState *env, uint32_t rs, uint32_t rt,
                          uint32_t params, uintptr_t ra)
{
    const HmxConfig *hmx_cfg = hmx_cfg_from_env(env);
    HmxState *hmx = env->hmx_state;
    bool wei_ok;

    if (params & HMX_WEI_NO_ACT) {
        hmx_check_vtcm(env, rs, rs, MMU_DATA_LOAD, 0, ra);
        return;
    }

    wei_ok = hmx_vtcm_ok(env, rs,
                         hmx_range_end(rs, rt, hmx_cfg->mx_cols
                                       * HMX_OUTPUT_WORD_BYTES),
                         MMU_DATA_LOAD, ra);
    if (hmx->act_fault || !wei_ok) {
#ifndef CONFIG_USER_ONLY
        hexagon_hmx_pair_fault(env, rs, hmx->act_rs, hmx->act_fault, ra);
#endif
    }
}

#ifndef CONFIG_USER_ONLY
void HELPER(hmx_check_bias)(CPUHexagonState *env, uint32_t rs, uint32_t store)
{
    hmx_check_vtcm(env, rs, rs, store ? MMU_DATA_STORE : MMU_DATA_LOAD,
                   0, GETPC());
}
#endif

/*
 * Compute multi-tap convolution parameters from activation Rs/Rt.
 *
 * Called from HELPER(hmx_act_load) to pre-compute tile masks, filter
 * positions, channel ranges, and tap counts that the subsequent weight
 * multiply instruction reads from HmxState.
 */
static void hmx_compute_act_params(const HmxConfig *hmx_cfg,
                                    HmxState *hmx,
                                    uint32_t rs, uint32_t rt,
                                    int act_fmt, int act_mod, int act_type)
{
    int format_offset = (act_fmt == HMX_ACT_FMT_SM) ? 2 : 0;
    uint32_t ch_mask = (hmx_cfg->mx_cols - 1) << format_offset;

    hmx->format_offset = format_offset;
    hmx->dY = rt & ~2047;  /* offset to second activation crouton */

    /*
     * Channel range and group convolution detection.
     *
     * When ch_start > ch_stop (raw), v73 and later enter group
     * convolution mode.  Earlier versions have none, and the range is
     * then empty once rounded, if the two are far enough apart.  The
     * leading-ones count of
     * ((ch_stop-ch_start)^ch_start^ch_stop) determines the group size
     * (32 >> cl1).  The channel indices are then masked to within the
     * group, and the matmul iterates over all groups.
     */
    int raw_start = (rs & ch_mask) >> format_offset;
    int raw_stop = (rt & ch_mask) >> format_offset;

    hmx->group_conv = hmx_cfg->mx_group_conv && (raw_start > raw_stop) &&
                      (act_mod != HMX_ACT_NOBLK);

    if (hmx->group_conv) {
        /* Count leading ones on an 8-bit value to determine group size. */
        uint8_t cl1_arg = (uint8_t)(((uint32_t)(raw_stop - raw_start) ^
                                      raw_start ^ raw_stop) << 2);
        int cl1 = 0;
        while (cl1_arg & 0x80) {
            cl1++;
            cl1_arg <<= 1;
        }

        hmx->group_size = 32 >> cl1;
        hmx->group_count = 32 / hmx->group_size;

        int grp_mask = 0x1F >> cl1;
        int group_ch_start, group_ch_stop;

        if (hmx->group_count == 16) {
            group_ch_start = (raw_start & ~1) & grp_mask;
            group_ch_stop = (raw_stop | 1) & grp_mask;
        } else if (hmx->group_count <= 8) {
            group_ch_start = (raw_start & ~3) & grp_mask;
            group_ch_stop = (raw_stop | 3) & grp_mask;
        } else {
            group_ch_start = raw_start & grp_mask;
            group_ch_stop = raw_stop & grp_mask;
        }

        hmx->ch_start = group_ch_start;
        hmx->ch_stop = group_ch_stop + 1;  /* exclusive */
    } else {
        hmx->group_size = 32;
        hmx->group_count = 1;
        hmx->ch_start = raw_start & ~3;
        /* exclusive, rounded up to group of 4 */
        hmx->ch_stop = (raw_stop | 3) + 1;
    }

    /* Tile masks from Rt spatial bits */
    hmx->tile_x_mask = hmx_get_spatial_mask(~rt, format_offset);
    hmx->tile_y_mask = hmx_get_spatial_mask(rt, format_offset);

    /* Tile increments (lowest set bit of each mask) */
    hmx->tile_x_inc = hmx_get_masked_inc(hmx->tile_x_mask);
    hmx->tile_y_inc = hmx_get_masked_inc(hmx->tile_y_mask);

    /* Filter positions from Rs */
    hmx->fx = rs & hmx->tile_x_mask;
    hmx->fy = rs & hmx->tile_y_mask;

    /* Y-dimension tap parameters (determined by activation block type) */
    hmx->y_start = 0;
    hmx->y_stop = 0;
    hmx->y_dilate = 0;
    hmx->blocks = 1;

    switch (act_mod) {
    case HMX_ACT_BLK:   /* BLOCK: normal multi-tap */
        hmx->y_stop = hmx->fy;
        hmx->y_dilate = 0;
        break;
    case HMX_ACT_NOBLK:  /* DEEP: multi-block mode */
    {
        uint32_t dY = rt & ~2047;
        /* The count is 8 bits wide: 256 croutons is none. */
        hmx->blocks = (uint8_t)((dY >> 11) + 1);
        hmx->y_stop = 0;
        break;
    }
    case HMX_ACT_BLK_U:  /* ABOVE: taps from fy to end */
        hmx->y_start = hmx->fy;
        hmx->y_stop = hmx->tile_y_mask;
        break;
    case HMX_ACT_BLK_S:  /* SINGLE: one y tap at fy */
        hmx->y_start = hmx->fy;
        hmx->y_stop = hmx->fy;
        break;
    case HMX_ACT_BLK_D:  /* DILATE: with dilation */
        hmx->y_stop = hmx->fy;
        hmx->y_dilate = 1;
        break;
    }

    /*
     * Guard: if ch_start >= ch_stop after processing, no channels to
     * process.  blocks=0.
     */
    if (hmx->ch_start >= hmx->ch_stop && hmx->blocks == 1) {
        hmx->blocks = 0;
    }
}

/* Room for the largest accumulator array. */
#define HMX_UNDO_MAX_BYTES (16 * 1024)
QEMU_BUILD_BUG_ON(sizeof(HmxAccFxp) > HMX_UNDO_MAX_BYTES);

/*
 * Undo log for a multiply.  A multiply accumulates as it goes and reads
 * its weights and activation croutons lazily, so a fault taken part-way
 * through (a TLB miss the guest handles before the instruction restarts)
 * would make the restart add the products already accumulated a second
 * time.  The multiply saves the accumulators it can change up front, and
 * hmx_ld_bytes() puts them back before it raises the fault.  Only
 * accumulator arrays are saved, since everything else a multiply changes is
 * rebuilt when it runs again.
 */
typedef struct HmxUndo {
    HmxState *hmx;
    int32_t mac_cycle_limit;
    void *region[2];
    size_t len;
    uint8_t saved[2][HMX_UNDO_MAX_BYTES];
} HmxUndo;

/* Save @len bytes at @r0, and at @r1 unless it is NULL. */
static void hmx_undo_begin(HmxUndo *undo, HmxState *hmx, void *r0, void *r1,
                           size_t len)
{
    g_assert(len <= sizeof(undo->saved[0]));
    undo->hmx = hmx;
    undo->mac_cycle_limit = hmx->mac_cycle_limit;
    undo->region[0] = r0;
    undo->region[1] = r1;
    undo->len = len;
    memcpy(undo->saved[0], r0, len);
    if (r1) {
        memcpy(undo->saved[1], r1, len);
    }
}

/*
 * If a load that a multiply is about to do would fault, restore the
 * accumulators and raise the fault, so that the restart sees the state the
 * instruction started with.
 */
static void hmx_undo_on_fault(HmxUndo *undo, CPUHexagonState *env,
                              uint32_t addr, uint32_t len, int mmu_idx,
                              uintptr_t ra)
{
    void *host;
    int flags = probe_access_flags(env, addr, len, MMU_DATA_LOAD, mmu_idx,
                                   true, &host, ra);

    if (!(flags & TLB_INVALID_MASK)) {
        return;
    }
    undo->hmx->mac_cycle_limit = undo->mac_cycle_limit;
    memcpy(undo->region[0], undo->saved[0], undo->len);
    if (undo->region[1]) {
        memcpy(undo->region[1], undo->saved[1], undo->len);
    }
    probe_read(env, addr, len, mmu_idx, ra);
    /* The page became accessible meanwhile: run the instruction again. */
    cpu_loop_exit_restore(env_cpu(env), ra);
}

/*
 * Read len bytes, a multiple of 4, from guest memory at the 4 byte aligned
 * addr in guest memory order.  This is what a loop of 32 bit loads gives,
 * with a page at a time copied when it is RAM, so that this is not the cost
 * of a TLB lookup per word.  The accesses are checked a page at a time and
 * a fault is reported at the first address of the page, as that of the
 * first word of it would be.  @undo is the undo log of the multiply that
 * is loading, or NULL if there is nothing to undo.
 */
static void hmx_ld_bytes(CPUHexagonState *env, uint32_t addr, uint8_t *dst,
                         uint32_t len, HmxUndo *undo, uintptr_t ra)
{
    int mmu_idx = cpu_mmu_index(env_cpu(env), false);

    while (len) {
        uint32_t page_left = (1u << TARGET_PAGE_BITS) -
                             (addr & ((1u << TARGET_PAGE_BITS) - 1));
        uint32_t chunk = MIN(len, page_left);
        void *host;

        if (undo) {
            hmx_undo_on_fault(undo, env, addr, chunk, mmu_idx, ra);
        }
        host = probe_read(env, addr, chunk, mmu_idx, ra);
        if (host) {
            memcpy(dst, host, chunk);
        } else {
            for (uint32_t i = 0; i < chunk; i += 4) {
                stl_le_p(dst + i, cpu_ldl_le_data_ra(env, addr + i, ra));
            }
        }
        addr += chunk;
        dst += chunk;
        len -= chunk;
    }
}

/*
 * M8_mxmem*_act_* - load an activation crouton (or two, for multi-tap Y
 * convolution) into HmxState.act_buffer and latch the parameters the
 * subsequent weight-multiply instruction needs.
 */
void HELPER(hmx_act_load)(CPUHexagonState *env, uint32_t rs, uint32_t rt,
                          uint32_t params)
{
    HmxState *hmx = env->hmx_state;
    int act_type = HMX_UNPACK_ACT_TYPE(params);
    int act_fmt = HMX_UNPACK_ACT_FMT(params);
    uintptr_t ra = GETPC();

    /* 2KB-aligned base address */
    uint32_t base_addr = rs & 0xFFFFF800;

    /* Latch parameters for weight multiply */
    hmx->act_rs = rs;
    hmx->act_rt = rt;
    hmx->act_format = act_fmt;
    hmx->act_type = act_type;

    hmx->act_fault = !hmx_vtcm_ok(env, rs,
                                  hmx_range_end(rs, rt, HMX_ACT_CROUTON_SIZE),
                                  MMU_DATA_LOAD, ra);
    if (hmx->act_fault) {
#ifndef CONFIG_USER_ONLY
        if (params & HMX_ACT_ALONE) {
            hexagon_hmx_fault(env, rs, !!(params & HMX_ACT_SLOT1), ra);
        }
#endif
        /* The weight load raises, reporting both addresses. */
        return;
    }

    /* The budget of an FXP multiply: one per weight vector. */
    hmx->mac_cycle_limit = 512;

    /* Compute multi-tap convolution parameters */
    int act_mod = HMX_UNPACK_ACT_MOD(params);
    hmx_compute_act_params(hmx_cfg_from_env(env), hmx, rs, rt, act_fmt,
                           act_mod, act_type);

    /*
     * Load second activation crouton for multi-tap Y convolution: when
     * (blocks == 1) and the y-tap range isn't degenerate.
     */
    int need_second = (hmx->blocks == 1) &&
        ((hmx->y_stop != hmx->y_start) || (hmx->y_start != 0));

    switch (act_type) {
    case HMX_ACT_UB:
        /* Load 2KB crouton using 32-bit word loads. */
        hmx_ld_bytes(env, base_addr, hmx->act_buffer,
                     HMX_ACT_CROUTON_SIZE, NULL, ra);
        if (need_second) {
            uint32_t addr2 = base_addr + hmx->dY;
            hmx_ld_bytes(env, addr2, hmx->act_buffer + HMX_ACT_CROUTON_SIZE,
                     HMX_ACT_CROUTON_SIZE, NULL, ra);
        }
        break;
    }
}

/*
 * Weight memory layout in VTCM (per 128B vector):
 *
 * Each 128B vector contains 32 output channels x 4 bytes.  Word at
 * offset (och * 4) contains weights for output channel 'och'.  Within
 * each 4-byte word, bytes map to input channels:
 *   byte[0] = input_ch_in_group 0
 *   byte[1] = input_ch_in_group 1
 *   byte[2] = input_ch_in_group 2
 *   byte[3] = input_ch_in_group 3
 *
 * For byte weights: 4 input channels per vector.
 * For nibble weights: 8 input channels per vector (lo/hi nibbles).
 * For crumb weights: 16 input channels per vector (4 crumbs/byte).
 * For bit weights: 32 input channels per vector (8 bits/byte).
 */

/*
 * Bulk-load one weight vector as little-endian int32 words.
 *
 * Zero-fill storage past mx_cols so fixed-size downstream loops consume
 * zero contributions for inactive output channels.
 */
static inline void hmx_preload_weight_vec(const HmxConfig *hmx_cfg,
                                           CPUHexagonState *env,
                                           uint32_t wei_base,
                                           int vec_idx,
                                           uint32_t *wei_words,
                                           HmxUndo *undo, uintptr_t ra)
{
    uint32_t base =
        wei_base + vec_idx * (hmx_cfg->mx_cols * HMX_OUTPUT_WORD_BYTES);
    uint8_t bytes[HMX_OUTPUT_CHANNELS * HMX_OUTPUT_WORD_BYTES];

    hmx_ld_bytes(env, base, bytes, hmx_cfg->mx_cols * HMX_OUTPUT_WORD_BYTES,
                 undo, ra);
    for (int i = 0; i < hmx_cfg->mx_cols; i++) {
        wei_words[i] = ldl_le_p(bytes + i * HMX_OUTPUT_WORD_BYTES);
    }
    for (int i = hmx_cfg->mx_cols; i < HMX_OUTPUT_CHANNELS; i++) {
        wei_words[i] = 0;
    }
}

/* Stream indices packed per 128-byte weight vector, indexed by wei_type */
static const int hmx_channels_per_vec[8] = {
    4, 4, 8, 16, 16, 32, 32, 4
};

/*
 * Reload activation crouton for a given block index.  Only used when
 * blocks > 1 (deep activation mode with more than one 2KB crouton).
 */
static void hmx_reload_act_crouton(CPUHexagonState *env, HmxState *hmx,
                                   uint32_t base_addr, int crouton_idx,
                                   int act_type, HmxUndo *undo, uintptr_t ra)
{
    uint32_t addr = base_addr + crouton_idx * HMX_ACT_CROUTON_SIZE;

    hmx_ld_bytes(env, addr, hmx->act_buffer,
                     HMX_ACT_CROUTON_SIZE, undo, ra);
}

/*
 * Compute per-crouton channel range for deep activation mode.
 *
 *   - First crouton (idx=0): [ch_start, 32)
 *   - Middle croutons:       [0, 32)
 *   - Last crouton (idx=blocks-1): [0, ch_stop)
 */
static void hmx_crouton_ch_range(int crouton_idx, int num_croutons,
                                 int orig_ch_start, int orig_ch_stop,
                                 int *out_start, int *out_stop)
{
    if (num_croutons <= 1) {
        *out_start = orig_ch_start;
        *out_stop = orig_ch_stop;
        return;
    }
    if (crouton_idx == 0) {
        *out_start = orig_ch_start;
        *out_stop = 32;
    } else if (crouton_idx == num_croutons - 1) {
        *out_start = 0;
        *out_stop = orig_ch_stop;
    } else {
        *out_start = 0;
        *out_stop = 32;
    }
}

/*
 * Where the activation for a position in the tile is read from, and which
 * accumulator row it adds to.  They depend on the taps, not on the input
 * channel, so they are worked out once for all of the channels.
 */
static unsigned hmx_fxp_positions(HmxState *hmx, HmxFxpTile *t, int first)
{
    int y_tap = t->y_tap[t->yt];
    int x_tap = t->x_tap[t->xt];
    int format_mask = (1 << hmx->format_offset) - 1;
    int n = 0;

    for (int iy = 0; iy < t->height; iy++) {
        int intra_y = t->intra_y[iy];
        int32_t y_ovf = 0;
        int32_t act_y = hmx_inc_with_spatial_mask_ovf(
            y_tap, intra_y, hmx->tile_y_mask, &y_ovf);
        act_y = (act_y & 0x7FFFFFFF) + y_ovf * 0x800;

        for (int ix = 0; ix < t->width; ix++) {
            int intra_x = t->intra_x[ix];
            int32_t x_ovf = 0;
            int32_t output_idx = hmx_inc_with_spatial_mask_ovf(
                x_tap, intra_x, hmx->tile_x_mask, &x_ovf);
            int acc_sel = (t->current_acc ^ t->half ^ x_ovf) & 1;

            output_idx |= intra_y;

            int spatial = ((output_idx >> 5) & ~format_mask)
                        | (output_idx & format_mask);

            if (x_ovf && (t->drop || t->deep)) {
                continue;
            }

            if (spatial < 0 || spatial >= HMX_SPATIAL_DIM_FXP) {
                continue;
            }

            t->rows[n].act_off = act_y + intra_x +
                                 (first << hmx->format_offset);
            t->rows[n].acc = hmx->acc[acc_sel].fxp_primary.data[spatial];
            n++;
        }
    }
    return n;
}

/*
 * A weight vector at wei_base + vec_idx * (mx_cols * 4) is valid only
 * while that byte offset stays within the Rt range and the MAC cycle
 * budget.
 */
static int hmx_fxp_max_valid_vec(CPUHexagonState *env, uint32_t rs,
                                 uint32_t rt, int wei_type)
{
    const HmxConfig *hmx_cfg = hmx_cfg_from_env(env);
    const uint32_t mx_cols = hmx_cfg->mx_cols;
    const uint32_t mx_rows = hmx_cfg->mx_rows;
    const uint32_t last_wgt_mask = mx_cols * HMX_OUTPUT_WORD_BYTES - 1u;

    int cpv = hmx_channels_per_vec[wei_type];
    int weight_count = ctz32((uint32_t)cpv) - 2; /* log2(cpv/4) */

    /* Weight decompression buffer limit, as a byte offset. */
    uint64_t limit = (uint64_t)mx_rows * mx_cols;
    limit = limit * mx_cols;
    limit = limit * 9 / 8;
    int wgtc_mode = (rs >> 4) & 1;
    if (wgtc_mode == 0) {
        limit >>= weight_count;
    }

    /* Rt range, rounded up to the end of the vector it lands in. */
    uint64_t max_wgt_off = (uint64_t)rt | last_wgt_mask;

    if (max_wgt_off >= limit) {
        max_wgt_off = limit - 1;
    }

    /* 512 FXP MAC cycles, not applied for compressed weights. */
    uint32_t mac_cycle_limit = 512;
    uint32_t fxp_max_wgt = HMX_FXP_WEIGHTS_PER_WORD * mx_cols;
    uint64_t mac_off =
        ((uint64_t)mac_cycle_limit * fxp_max_wgt) >> weight_count;
    if (mac_off >= 1) {
        mac_off -= 1;
    }
    if (wgtc_mode != 1 && mac_off < max_wgt_off) {
        max_wgt_off = mac_off;
    }

    return (int)(max_wgt_off / (mx_cols * HMX_OUTPUT_WORD_BYTES));
}

/*
 * A weight load without an activation load in its packet: the first weight
 * vector is still read, so that a bad address faults.
 */
static void hmx_wei_without_act(CPUHexagonState *env, uint32_t rs,
                                uintptr_t ra)
{
    uint32_t len = hmx_cfg_from_env(env)->mx_cols * HMX_OUTPUT_WORD_BYTES;
    uint8_t vec[HMX_OUTPUT_CHANNELS * HMX_OUTPUT_WORD_BYTES];

    g_assert(len <= sizeof(vec));
    hmx_ld_bytes(env, rs & ~(len - 1), vec, len, NULL, ra);
}

typedef struct HmxFxpWork {
    HmxFxpTile tile;
    HmxUndo undo;
    bool needs_undo;
} HmxFxpWork;

void *HELPER(hmx_fxp_begin)(CPUHexagonState *env, uint32_t rs, uint32_t rt,
                            uint32_t params)
{
    HexagonCPU *cpu = env_archcpu(env);
    HmxState *hmx = env->hmx_state;
    int wei_mod = HMX_UNPACK_MOD(params);
    uintptr_t ra = GETPC();
    HmxFxpWork *work;
    HmxFxpTile *t;

    hmx_check_wei(env, rs, rt, params, ra);
    if (params & HMX_WEI_NO_ACT) {
        hmx_wei_without_act(env, rs, ra);
        return NULL;
    }
    if (!cpu->hmx_fxp_work) {
        cpu->hmx_fxp_work = qemu_memalign(__alignof__(HmxFxpWork),
                                           sizeof(HmxFxpWork));
    }
    work = cpu->hmx_fxp_work;
    t = &work->tile;
    /* A weight range register with its top bit set cancels the multiply. */
    if ((int32_t)rt < 0) {
        /* No tap is loaded, so the generated code has nothing to do. */
        t->block = hmx->blocks;
        return t;
    }
    t->type = HMX_UNPACK_WEI_TYPE(params);
    t->current_acc = hmx->current_acc_set;
    t->base = rs & ~(cpu->hmx_cfg.mx_cols * HMX_OUTPUT_WORD_BYTES - 1);
    t->last_vec = hmx_fxp_max_valid_vec(env, rs, rt, t->type);
    /* X-dimension tap parameters (determined by the weight modifier). */
    uint32_t x_start = 0;
    uint32_t x_stop = 0;
    int x_dilate = 0;
    int deep = 0;
    int drop = 0;

    switch (wei_mod) {
    case HMX_MOD_NORMAL:
        x_stop = hmx->fx;
        break;
    case HMX_MOD_SINGLE:
        x_start = hmx->fx;
        x_stop = hmx->fx;
        break;
    case HMX_MOD_DR:
        x_stop = hmx->fx;
        drop = 1;
        break;
    case HMX_MOD_DP:
        deep = 1;
        x_stop = 0;
        break;
    case HMX_MOD_ABOVE:
        x_start = hmx->fx;
        x_stop = hmx->tile_x_mask;
        break;
    case HMX_MOD_DI:
        x_stop = hmx->fx;
        x_dilate = 1;
        break;
    }

    int32_t xm = hmx->tile_x_mask | INT32_MIN;
    int32_t ym = hmx->tile_y_mask | INT32_MIN;

    t->nx = hmx_compute_indices(x_start, x_stop, hmx->tile_x_inc, xm,
                                x_dilate, t->x_tap, HMX_MAX_TAP_ARRAY);
    t->ny = hmx_compute_indices(hmx->y_start, hmx->y_stop, hmx->tile_y_inc,
                                ym, hmx->y_dilate, t->y_tap, HMX_MAX_TAP_ARRAY);
    t->width = hmx_compute_indices(0, INT32_MAX, hmx->tile_x_inc, xm, 0,
                                   t->intra_x, HMX_MAX_TAP_ARRAY);
    t->height = hmx_compute_indices(0, INT32_MAX, hmx->tile_y_inc, ym, 0,
                                    t->intra_y, HMX_MAX_TAP_ARRAY);
    /* X and Y partition the six bits selecting the spatial position. */
    assert(t->width * t->height <= ARRAY_SIZE(t->rows));
    t->deep = deep;
    t->drop = drop;
    /*
     * For a single tap all guest reads finish before TCG writes the first
     * result. Only a fault on a subsequent tap needs accumulator rollback.
     */
    work->needs_undo = hmx->blocks > 1 || t->nx > 1 || t->ny > 1 || deep;
    if (work->needs_undo) {
        hmx_undo_begin(&work->undo, hmx, &hmx->acc[t->current_acc].fxp_primary,
                       drop ? NULL : &hmx->acc[t->current_acc ^ 1].fxp_primary,
                       sizeof(HmxAccFxp));
    }
    t->ch_start = hmx->ch_start;
    t->ch_stop = hmx->ch_stop;
    if (hmx_channels_per_vec[t->type] > 4 &&
        hmx_cpu_version(env) >= HEX_VER_V75) {
        t->ch_start = 0;
        t->ch_stop = HMX_INPUT_CHANNELS;
    }
    t->block = t->yt = t->xt = t->half = t->stream = 0;
    t->prev_vec = -1;
    return t;
}

/* Prepare one tap's weight matrix and row addresses for generated code. */
uint32_t HELPER(hmx_fxp_load_tap)(CPUHexagonState *env)
{
    HmxState *hmx = env->hmx_state;
    HmxFxpWork *work = env_archcpu(env)->hmx_fxp_work;
    HmxFxpTile *t = &work->tile;
    uintptr_t ra = GETPC();

    while (t->block < hmx->blocks) {
        HmxUndo *undo = work->needs_undo ? &work->undo : NULL;
        int cpv = hmx_channels_per_vec[t->type];
        int first, stop, nrows;
        int budget = hmx->mac_cycle_limit;

        if (hmx->blocks > 1 && !(t->xt | t->half | t->yt)) {
            hmx_reload_act_crouton(env, hmx, hmx->act_rs & 0xfffff800,
                                   t->block, hmx->act_type, undo, ra);
        }
        hmx_crouton_ch_range(t->block, hmx->blocks, t->ch_start, t->ch_stop,
                             &first, &stop);
        t->channels = 0;
        for (int ch = first; ch < stop; ch++, t->stream++) {
            int vec = t->stream / cpv;

            if ((ch - first) % cpv == 0) {
                if (budget <= 0) {
                    budget = 0;
                    t->block = hmx->blocks;
                    break;
                }
                budget--;
            }
            if (vec > t->last_vec) {
                continue;
            }
            if (vec != t->prev_vec) {
                hmx_preload_weight_vec(hmx_cfg_from_env(env), env, t->base,
                                       vec, t->words, undo, ra);
                t->prev_vec = vec;
            }
            int sub = t->stream % cpv;
            t->shift[t->channels] = (sub % 4) * 8 + (sub / 4) * (32 / cpv);
            memcpy(t->weights[t->channels++], t->words, sizeof(t->words));
        }
        hmx->mac_cycle_limit = budget;
        nrows = hmx_fxp_positions(hmx, t, first);
        if (++t->xt == t->nx) {
            t->xt = 0;
            if (++t->half == 1 + t->deep) {
                t->half = 0;
                if (++t->yt == t->ny) {
                    t->yt = 0;
                    t->block++;
                }
            }
        }
        if (nrows && t->channels) {
            return nrows;
        }
    }
    return 0;
}
