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

#ifndef CONFIG_INT128
#error "HMX FXP convert requires 128-bit integer support (CONFIG_INT128)"
#endif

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

void HELPER(hmx_check_cvt_store)(CPUHexagonState *env, uint32_t rs, uint32_t rt)
{
    hmx_check_vtcm(env, rs, hmx_range_end(rs, rt, HMX_ACT_CROUTON_SIZE),
                   MMU_DATA_STORE, 0, GETPC());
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

/*
 * FXP accumulator convert math (hmx_acc_shift/rectify/scale/bias,
 * hmx_sat_to_max, hmx_u8_cvt): bit-exact rounding/rectify/saturation
 * pipeline reverse-engineered from real hardware, not derivable from
 * first principles -- ported as literally as possible rather than
 * simplified, since there is no independent way to re-derive it.
 */
static inline int64_t hmx_acc_shift(int64_t acc_biased, int32_t exp,
                                    int32_t sat, int32_t frac_bits,
                                    int32_t int_bits)
{
    int32_t shift_acc = 32 - frac_bits;
    int64_t acc_shifted = acc_biased << exp;
    int64_t mask = ((int64_t)((1ULL << (frac_bits + int_bits)) - 1))
                   << shift_acc;
    if (sat) {
        mask |= ((int64_t)((1ULL << 32) - 1)) << 32;
    }
    acc_shifted &= mask;
    return acc_shifted;
}

static inline int64_t hmx_acc_rectify(int64_t acc_shifted, int16_t zeroing,
                                      int16_t legacy, int64_t acc_biased,
                                      uint16_t element_size,
                                      int16_t disable_jam)
{
    int64_t acc_rectified = 0;
    int64_t summarize_output = 0;
    int64_t sign_bit = 0;
    uint16_t frac_bits = element_size * 12;
    int64_t summarization_bits = acc_shifted & 0xFFFFFFFE00000000LL;

    if (acc_biased < 0) {
        sign_bit = 0x400000000LL;
    }
    if (sign_bit) {
        if (summarization_bits == (int64_t)0xFFFFFFFE00000000LL) {
            summarize_output = 0x200000000LL;
        }
    } else {
        if (summarization_bits) {
            summarize_output = 0x200000000LL;
        }
    }

    int64_t maskbits = ((1LL << (frac_bits + 1)) - 1) << (32 - frac_bits);
    acc_shifted &= maskbits;
    acc_shifted |= summarize_output;
    acc_shifted |= sign_bit;

    if (!legacy && !disable_jam && acc_shifted) {
        acc_shifted |= 1LL << (31 - frac_bits);
    }

    if (((zeroing >= 4) || ((zeroing == 3) && sign_bit))
        && !((zeroing == 7) && sign_bit)) {
        acc_shifted &= (0x000000FFFFF00000LL | maskbits);
    }

    acc_shifted = (acc_shifted << 29) >> 29 >> (31 - frac_bits);

    switch (zeroing) {
    case 1:
        acc_rectified = (acc_shifted > 0) ? 0 : acc_shifted;
        break;
    case 2:
        acc_rectified = (acc_shifted < 0) ? 0 : acc_shifted;
        break;
    case 3:
        if (acc_shifted != 0) {
            acc_rectified = (acc_shifted >= 0) ? acc_shifted
                                               : -acc_shifted - 1;
        }
        break;
    case 4:
        if (acc_biased != 0) {
            acc_rectified = -acc_shifted - 1;
        }
        break;
    case 5:
        acc_rectified = (acc_biased >= 0) ? 0 : -acc_shifted - 1;
        break;
    case 6:
        acc_rectified = (acc_biased <= 0) ? 0 : -acc_shifted - 1;
        break;
    case 7:
        if (acc_biased != 0) {
            acc_rectified = (acc_shifted >= 0) ? -acc_shifted - 1
                                               : acc_shifted;
        }
        break;
    default:
        acc_rectified = acc_shifted;
        break;
    }

    acc_rectified = acc_rectified << (31 - frac_bits);
    return acc_rectified;
}

static inline __int128_t hmx_acc_scale(int64_t acc_rectified,
                                       int64_t scale_cvt)
{
    return (__int128_t)scale_cvt * acc_rectified;
}

static inline int64_t hmx_acc_bias(__int128_t acc_scaled,
                                   int32_t element_size,
                                   uint32_t rnd_bit, int32_t frac_bits)
{
    int64_t ulp_bit = 64 - 8 * element_size - 3 - 1;
    /* Zero-extend the ULP */
    __int128_t ulp = (__int128_t)(uint64_t)((int64_t)rnd_bit << ulp_bit);
    acc_scaled = acc_scaled + acc_scaled;
    __int128_t acc_rnd = acc_scaled + ulp;
    ulp_bit += 3;
    int convert_width = 12;
    return (int64_t)(acc_rnd >>
        (ulp_bit + 1 - ((convert_width - 8) * element_size)));
}

static inline uint32_t hmx_sat_to_max(int64_t in, int32_t element_size,
                                      int32_t sat)
{
    int convert_width = 12;
    int64_t max_element = (1LL << (element_size * convert_width)) - 1;
    uint32_t out;
    if (sat) {
        if (in < 0) {
            out = 0;
        } else if (in > max_element) {
            out = (uint32_t)max_element;
        } else {
            out = (uint32_t)(in & max_element);
        }
    } else {
        out = (uint32_t)(in & max_element);
    }
    return out;
}

/*
 * hmx_u8_cvt: byte convert.
 *
 *   acc      - 32-bit accumulator value (sign-extended to 64-bit)
 *   bias32   - input bias (signed 32-bit, from bias register [63:32])
 *   exp      - exponent/shift amount (5-bit, [14:10])
 *   zeroing  - shape function selector (3-bit)
 *   sig      - scale value (unsigned 12-bit)
 *   out_bias - output bias (unsigned 12-bit)
 *   sat      - saturation enable (1=clamp to [0,max], 0=mask)
 *   legacy   - 1 for the legacy combined convert+store instructions
 */
static uint32_t hmx_u8_cvt(int64_t acc, int32_t bias32, int16_t exp,
                           int16_t zeroing, int16_t sig, uint16_t out_bias,
                           int32_t sat, int16_t legacy)
{
    const int32_t element_size = 1;
    const int32_t frac_bits = 12;
    int64_t acc_biased = acc + (int64_t)bias32;

    int32_t int_bits = 32;
    int64_t acc_shifted = hmx_acc_shift(acc_biased, exp, sat,
                                        frac_bits, int_bits);

    int64_t acc_rectified = hmx_acc_rectify(acc_shifted, zeroing, legacy,
                                            acc_biased, element_size, 0);

    int64_t scale_cvt = ((int64_t)sig) << 20;
    __int128_t acc_scaled = hmx_acc_scale(acc_rectified, scale_cvt);
    int64_t acc_final = hmx_acc_bias(acc_scaled, element_size,
                                     out_bias, frac_bits);

    return hmx_sat_to_max(acc_final, element_size, sat);
}

/*
 * hmx_acc_rnd: rounding-only variant of hmx_acc_bias(), used where the
 * convert has no output-bias field to add (e.g. UH 2x1's feedback-off
 * path, which uses rnd_bit instead).
 */
static inline int64_t hmx_acc_rnd(__int128_t acc_scaled,
                                  int32_t element_size,
                                  int32_t rnd_bit, int32_t frac_bits)
{
    int convert_width = 12;
    int64_t ulp_bit = 64 - 8 * element_size - 1;
    __int128_t ulp = (__int128_t)((int64_t)rnd_bit << ulp_bit);

    (void)frac_bits;
    acc_scaled = acc_scaled + acc_scaled;
    __int128_t acc_rnd = acc_scaled + ulp;
    return (int64_t)(acc_rnd >>
        ((ulp_bit + 1) - ((convert_width - 8) * element_size)));
}

/*
 * Split a 20-bit UH result into lo/hi 16-bit CVT buffer entries.
 * lo = result[11:0] (12 bits); hi = result[19:8] aligned to bits
 * [11:4] (12 bits, lower 4 zeroed).
 */
static inline uint16_t hmx_cvt_out_lo(uint32_t result)
{
    return (uint16_t)(result & 0xFFF);
}

static inline uint16_t hmx_cvt_out_hi(uint32_t result)
{
    return (uint16_t)((result >> 8) & 0xFF0);
}

/*
 * The 2x1 convert's scale: the 12 bit scale of the bias register followed by
 * 8 more bits.  From v85 these are bits [11:4] of the output bias field,
 * which this convert has no other use for.
 */
static uint32_t hmx_u16_scale(uint16_t scale, uint64_t raw, bool extra_bits)
{
    uint32_t wide = (uint32_t)scale << 8;

    if (extra_bits) {
        wide |= hmx_bias_output_bias_unsigned(raw) >> 4;
    }
    return wide;
}

/*
 * hmx_u16_cvt: unsigned halfword 16x8 (2x1) convert. Combines two
 * adjacent spatial accumulators into a wider-precision value. Uses
 * rounding (not output bias) per the reference.
 */
static uint32_t hmx_u16_cvt(int64_t acc_hl, int64_t acc_ll,
                            int32_t bias32, int16_t exp,
                            int16_t zeroing, uint32_t sig,
                            uint16_t rnd_bit, int32_t sat,
                            int16_t legacy, int16_t has_feedback,
                            int16_t has_extra_acc_bits)
{
    const int32_t element_size = 2;
    const int32_t frac_bits = 24;

    int64_t acc_combined = acc_hl + (acc_ll >> 8);
    int64_t acc_biased = acc_combined + (int64_t)bias32;

    /*
     * extra_8bit_acc (Rs[5]): the 8 LSBs dropped by (acc_ll >> 8) are
     * reintroduced as extra precision below the binary point; the
     * conversion only takes effect for exp > 8, otherwise the extra
     * bits are truncated by the shift, so acc_biased_for_shift stays
     * at the un-extended value. acc_biased (extended) still feeds
     * rectify's sign/zero detection.
     */
    int64_t acc_biased_for_shift = acc_biased;
    if (has_extra_acc_bits) {
        uint32_t extra_8bits = (uint32_t)(acc_ll & 0xFF);
        acc_biased = (acc_biased << 8) | extra_8bits;
        if (exp > 8) {
            acc_biased_for_shift = acc_biased;
            exp -= 8;
        }
    }

    int64_t acc_shifted = hmx_acc_shift(acc_biased_for_shift, exp, sat,
                                        frac_bits, 32);
    int64_t acc_rectified = hmx_acc_rectify(acc_shifted, zeroing, legacy,
                                            acc_biased, element_size, 0);

    int64_t scale_cvt = ((int64_t)sig) << 12;
    __int128_t acc_scaled = hmx_acc_scale(acc_rectified, scale_cvt);
    int64_t acc_final;
    if (has_feedback) {
        acc_final = hmx_acc_bias(acc_scaled, element_size,
                                 rnd_bit, frac_bits);
    } else {
        acc_final = hmx_acc_rnd(acc_scaled, element_size,
                                rnd_bit, frac_bits);
    }

    return hmx_sat_to_max(acc_final, element_size, sat);
}

/*
 * hmx_u16x16_cvt: unsigned halfword 16x16 (2x2) convert. Combines four
 * accumulator positions (2 spatial x 2 output channels) into a single
 * wider-precision value. Uses output bias (unlike 2x1's rounding-only
 * path), concatenated from two adjacent bias registers.
 */
static uint32_t hmx_u16x16_cvt(int64_t acc_hh, int64_t acc_hl,
                               int64_t acc_lh, int64_t acc_ll,
                               int64_t bias48, int16_t exp,
                               int16_t zeroing, int32_t sig,
                               uint32_t out_bias, int32_t sat,
                               int16_t legacy)
{
    const int32_t element_size = 2;
    const int32_t frac_bits = 24;

    int64_t acc_combined = acc_ll +
        ((acc_lh + acc_hl + (acc_hh << 8)) << 8);
    /* Sign-extend bias48 from 48 bits */
    bias48 = (bias48 << 16) >> 16;
    int64_t acc_biased = (acc_combined + bias48) >> 16;

    int64_t acc_shifted = hmx_acc_shift(acc_biased, exp, sat,
                                        frac_bits, 32);
    int64_t acc_rectified = hmx_acc_rectify(acc_shifted, zeroing, legacy,
                                            acc_biased, element_size, 0);

    /* 2x2 uses scale shifted by 10 (not 20 like 8x8 and 2x1) */
    int64_t scale_cvt = (int64_t)sig << 10;
    __int128_t acc_scaled = hmx_acc_scale(acc_rectified, scale_cvt);
    int64_t acc_final = hmx_acc_bias(acc_scaled, element_size,
                                     out_bias, frac_bits);

    return hmx_sat_to_max(acc_final, element_size, sat);
}

/*
 * The accumulator value a convert reads: the whole of it, or for :sc0 and
 * :sc1 one sub-column, times 16.
 *
 * From v73 the whole value is the sum of the two sub-columns, each of them
 * 32 bits wide, so it differs from `data` once mxshl has made 16 times the
 * high part overflow.
 */
static int64_t hmx_fxp_acc_value(const HmxConfig *hmx_cfg,
                                 const HmxAccFxp *acc, int s, int o,
                                 int subcol)
{
    int32_t high, low;

    if (hmx_cfg->hmx_fxp_cvt_pre_v73) {
        return acc->data[s][o];
    }
    high = (uint32_t)acc->high[s][o] * 16;
    low = (uint32_t)acc->data[s][o] - (uint32_t)high;

    switch (subcol) {
    case HMX_SUBCOL_LOW:
        return (int32_t)((uint32_t)low * 16);
    case HMX_SUBCOL_HIGH:
        return high;
    default:
        return (int64_t)low + high;
    }
}

/*
 * Apply the deferred pipeline aging (cvt_fxp_pending*): both the legacy
 * HELPER(hmx_cvt_transfer) convert+store path and the non-legacy
 * cvt_rs + mxmem(...)=cvt pair flush through here; see
 * HELPER(hmx_commit_packet) for the packet-boundary flush.
 */
static void hmx_flush_cvt_fxp(HmxState *hmx)
{
    if (!hmx->cvt_fxp_pending) {
        return;
    }
    if (hmx->cvt_fxp_pending_age) {
        hmx->cvt_fxp[2] = hmx->cvt_fxp[1];
        hmx->cvt_fxp[1] = hmx->cvt_fxp[0];
    }
    hmx->cvt_fxp[0] = hmx->cvt_future_fxp;
    hmx->cvt_fxp_pending = 0;
    hmx->cvt_fxp_pending_age = 0;
}

/*
 * Apply a deferred accumulator clear+flip.  A convert touches only the
 * accumulator of its own type.
 */
static void hmx_flush_acc_clear(CPUHexagonState *env, HmxState *hmx)
{
    int set = hmx->cvt_acc_clear_set;

    if (hmx->cvt_acc_clear_pending == HMX_ACC_CLEAR_FXP) {
        memset(&hmx->acc[set].fxp_primary, 0, sizeof(HmxAccFxp));
        hmx->current_acc_set = set ^ 1;
    }
    hmx->cvt_acc_clear_pending = 0;
}

/*
 * The fixed-point convert before v73.  A bias register holds an exponent, a
 * 10-bit scale fraction and a rounding bit in its low word and the input bias
 * in its high word; the shape, output bias and extra scale bits of later
 * versions are ignored.  The biased accumulator is shifted left by the
 * exponent, and bits [31:lsb] of that are multiplied, unsigned, by the scale
 * 1.frac.  The result is the top of the product, rounded half up if the
 * rounding bit is set.  Saturation looks at the accumulator before the shift
 * drops anything.
 *
 * Returns the element in bits [4 + 8 * element_size - 1:4], which is how the
 * convert buffer is filled.
 */
static uint32_t hmx_fxp_cvt_pre_v73(int64_t acc, int exp, uint32_t frac,
                                    int frac_width, bool rnd,
                                    int element_size, bool sat)
{
    int out_bits = 8 * element_size;
    int lsb = 32 - 12 * element_size;
    uint32_t max = MAKE_64BIT_MASK(0, out_bits);
    int shift = frac_width + 32 - out_bits;
    uint32_t operand, result;
    uint64_t product;

    if (sat && acc < 0) {
        return 0;
    }
    if (sat && acc >= (1LL << (32 - exp))) {
        return max << 4;
    }
    operand = (uint32_t)((uint64_t)acc << exp) & ~MAKE_64BIT_MASK(0, lsb);
    product = (uint64_t)operand * ((1u << frac_width) | frac);
    if (rnd) {
        product += 1ULL << (shift - 1);
    }
    result = product >> shift;
    result = sat ? MIN(result, max) : result & max;
    return result << 4;
}

/*
 * A UH 2x2 result is for a pair of channels.  The convert leaves it in the
 * odd one of the pair in the convert buffer, and its stores write one channel
 * for each pair.
 */
static inline int hmx_2x2_channel(int o)
{
    return o * 2 + 1;
}

/*
 * M8_mxcvt{l,r}[_dm]_[sat_]ub[_r] / M8_mxcvt{b,a}[_sat]_uh[_r] - legacy
 * convert-and-store: convert the current FXP accumulator to bytes (UB)
 * or halfwords (UH, combining adjacent spatial pairs) and store them
 * to VTCM in one instruction (as opposed to the newer cvt_rs +
 * mxmem(...)=cvt pair, which defers the store -- see
 * hmx_flush_cvt_fxp()). UH2X2 combines 2x2
 * spatial+channel blocks via hmx_u16x16_cvt(), with scale/output-bias
 * concatenated from two adjacent bias registers rather than UH's
 * single one.
 */
void HELPER(hmx_cvt_transfer)(CPUHexagonState *env, uint32_t rs, uint32_t rt,
                              uint32_t params)
{
    HmxState *hmx = env->hmx_state;
    const HmxConfig *hmx_cfg = hmx_cfg_from_env(env);
    int dir = HMX_UNPACK_CVT_DIR(params);
    int fmt = HMX_UNPACK_CVT_FMT(params);
    int relu = HMX_UNPACK_CVT_RELU(params);
    int retain = HMX_UNPACK_CVT_RETAIN(params);
    uintptr_t ra = GETPC();

    g_assert(fmt == HMX_CVT_FMT_UB_SM || fmt == HMX_CVT_FMT_UB_DM ||
             fmt == HMX_CVT_FMT_UH || fmt == HMX_CVT_FMT_UH2X2);

    hmx_check_vtcm(env, rs, hmx_range_end(rs, rt, HMX_ACT_CROUTON_SIZE),
                   MMU_DATA_STORE, 0, ra);

    hmx_flush_cvt_fxp(hmx);
    hmx_flush_acc_clear(env, hmx);

    /* Legacy: always use bias set 0, no control bits from Rs. */
    uint32_t bias_set = 0;
    uint32_t store_base = rs & 0xFFFFF800;

    HmxAccFxp *acc = &hmx->acc[hmx->current_acc_set].fxp_primary;
    HmxCvtStateFxp *cvt = &hmx->cvt_fxp[0];

    int s_start = 0, s_end = HMX_SPATIAL_DIM_FXP;

    int is_sm_fmt = (fmt != HMX_CVT_FMT_UB_DM);
    uint32_t spatial_mask = is_sm_fmt ? 0x783 : 0x7E0;
    uint32_t tile_x_mask = (~rt) & spatial_mask;
    uint32_t tile_y_mask = rt & spatial_mask;
    uint32_t x_offset = rs & tile_x_mask;
    uint32_t y_offset = rs & tile_y_mask;

    /* Age pipeline: shift ages 2 <- 1, 1 <- 0 */
    hmx->cvt_fxp[2] = hmx->cvt_fxp[1];
    hmx->cvt_fxp[1] = hmx->cvt_fxp[0];

    int32_t  bias_input[HMX_OUTPUT_CHANNELS];
    int16_t  bias_exp[HMX_OUTPUT_CHANNELS];
    int16_t  bias_shape[HMX_OUTPUT_CHANNELS];
    int16_t  bias_scale[HMX_OUTPUT_CHANNELS];
    uint16_t bias_out[HMX_OUTPUT_CHANNELS];

    for (int o = 0; o < hmx_cfg->mx_cols; o++) {
        uint64_t raw = hmx->bias_raw[bias_set][o];
        bias_input[o] = hmx_bias_input_bias(raw);
        bias_exp[o]   = (int16_t)hmx_bias_exponent(raw);
        bias_shape[o] = (int16_t)hmx_bias_shape(raw);
        bias_scale[o] = (int16_t)hmx_bias_scale(raw);
        bias_out[o]   = hmx_bias_output_bias_unsigned(raw);
    }

    if (fmt == HMX_CVT_FMT_UH) {
        /*
         * UH 2x1: combine adjacent spatial pairs. Uses rnd_bit
         * (BIAS[22]) instead of the full output bias.
         */
        for (int s = s_start; s < s_end; s += 2) {
            for (int o = 0; o < hmx_cfg->mx_cols; o++) {
                int64_t acc_ll = hmx_fxp_acc_value(hmx_cfg, acc, s, o,
                                                HMX_SUBCOL_BOTH);
                int64_t acc_hl = hmx_fxp_acc_value(hmx_cfg, acc, s + 1, o,
                                                HMX_SUBCOL_BOTH);
                uint64_t raw = hmx->bias_raw[bias_set][o];
                uint16_t rnd = (raw >> 22) & 1;
                uint32_t poly_scale = hmx_u16_scale(
                    bias_scale[o], raw,
                    hmx_cpu_version(env) >= HEX_VER_V85);

                uint32_t result;

                if (hmx_cfg->hmx_fxp_cvt_pre_v73) {
                    result = hmx_fxp_cvt_pre_v73(
                        acc_hl + (acc_ll >> 8) + bias_input[o], bias_exp[o],
                        raw & 0x3FF, 10, rnd, 2, !relu);
                } else {
                    result = hmx_u16_cvt(
                        acc_hl, acc_ll, bias_input[o], bias_exp[o],
                        bias_shape[o], poly_scale, rnd,
                        /* sat */ !relu, /* legacy */ 1,
                        /* has_feedback */ 0, /* has_extra_acc_bits */ 0);
                    result >>= 4;
                }
                cvt->data[s][o] = hmx_cvt_out_lo(result);
                cvt->data[s + 1][o] = hmx_cvt_out_hi(result);
            }
        }
    } else if (fmt == HMX_CVT_FMT_UH2X2) {
        /*
         * UH 2x2: combine 2x2 spatial+channel blocks. Scale and
         * output bias are concatenated from adjacent bias registers.
         */
        for (int s = s_start; s < s_end; s += 2) {
            for (int o = 0; o < hmx_cfg->mx_cols; o += 2) {
                uint64_t raw_lo = hmx->bias_raw[bias_set][o];
                uint64_t raw_hi = hmx->bias_raw[bias_set][o + 1];

                int32_t ibias = hmx_bias_input_bias(raw_lo);
                int16_t exp2 = (int16_t)hmx_bias_exponent(raw_lo);
                int16_t shp = (int16_t)hmx_bias_shape(raw_lo);

                uint32_t sig_lo = hmx_bias_scale(raw_lo);
                uint32_t sigmsb_hi = !((raw_hi >> 16) & 1);
                uint32_t sig_hi = raw_hi & 0x3FF;
                uint32_t scale2 =
                    (((sigmsb_hi << 10) | sig_hi) << 11) |
                    (sig_lo & 0x7FF);

                uint32_t bhi = (raw_hi >> 23) & 0xFF;
                int32_t blo = hmx_bias_output_bias(raw_lo);
                uint32_t obias2 = (uint32_t)((bhi << 12) + (blo & 0xFFF));

                int64_t bias48 = (int64_t)ibias << 16;

                int64_t acc_ll = hmx_fxp_acc_value(hmx_cfg, acc, s, o,
                                                HMX_SUBCOL_BOTH);
                int64_t acc_hl = hmx_fxp_acc_value(hmx_cfg, acc, s + 1, o,
                                                HMX_SUBCOL_BOTH);
                int64_t acc_lh = hmx_fxp_acc_value(hmx_cfg, acc, s, o + 1,
                                                HMX_SUBCOL_BOTH);
                int64_t acc_hh = hmx_fxp_acc_value(hmx_cfg, acc, s + 1, o + 1,
                                                HMX_SUBCOL_BOTH);

                uint32_t result;

                if (hmx_cfg->hmx_fxp_cvt_pre_v73) {
                    int64_t sum = acc_ll +
                        ((acc_lh + acc_hl + (acc_hh << 8)) << 8) + bias48;
                    /* The two channels' fractions make one of 20 bits. */
                    uint32_t frac = ((raw_hi & 0x3FF) << 10) |
                                    (raw_lo & 0x3FF);

                    result = hmx_fxp_cvt_pre_v73(sum >> 16, exp2, frac, 20,
                                                 (raw_lo >> 22) & 1, 2,
                                                 !relu);
                } else {
                    result = hmx_u16x16_cvt(
                        acc_hh, acc_hl, acc_lh, acc_ll,
                        bias48, exp2, shp, scale2, obias2,
                        /* sat */ !relu, /* legacy */ 1);
                    result >>= 4;
                }
                cvt->data[s][o] = 0;
                cvt->data[s + 1][o] = 0;
                cvt->data[s][o + 1] = hmx_cvt_out_lo(result);
                cvt->data[s + 1][o + 1] = hmx_cvt_out_hi(result);
            }
        }
    } else {
        /* UB convert (8x8 byte) */
        for (int s = s_start; s < s_end; s++) {
            for (int o = 0; o < hmx_cfg->mx_cols; o++) {
                int64_t acc_combined = hmx_fxp_acc_value(hmx_cfg, acc, s, o,
                                                          HMX_SUBCOL_BOTH);

                /*
                 * Legacy mode: sat = !relu (relu=0 -> saturate,
                 * relu=1 -> mask/wrap), legacy=1 (disables jamming).
                 */
                uint32_t result;

                if (hmx_cfg->hmx_fxp_cvt_pre_v73) {
                    result = hmx_fxp_cvt_pre_v73(
                        acc_combined + bias_input[o], bias_exp[o],
                        hmx->bias_raw[bias_set][o] & 0x3FF, 10,
                        (hmx->bias_raw[bias_set][o] >> 22) & 1, 1, !relu);
                } else {
                    result = hmx_u8_cvt(
                        acc_combined, bias_input[o], bias_exp[o],
                        bias_shape[o], bias_scale[o], bias_out[o],
                        /* sat */ !relu, /* legacy */ 1);
                }

                cvt->data[s][o] = (uint16_t)result;
            }
        }
    }

    /*
     * Store convert state to VTCM (respecting direction/split).  See
     * the reference's HELPER(hmx_cvt_transfer) for the before/after
     * split-point rationale; unchanged here.
     */
    int is_cm = (fmt == HMX_CVT_FMT_UB_DM);
    int is_y_dir = (dir >= HMX_CVT_BOTTOM);
    uint32_t split_mask = is_y_dir ? tile_y_mask : tile_x_mask;
    uint32_t split_offset = is_y_dir ? y_offset : x_offset;
    int split_before = (dir == HMX_CVT_LEFT || dir == HMX_CVT_BOTTOM);

    for (int s = s_start; s < s_end; s++) {
        uint32_t sp_addr = is_cm ? hmx_act_offset_cm(s, 0)
                                 : hmx_act_offset_sm(s, 0);
        uint32_t split_bits = sp_addr & split_mask;
        if (split_before && split_bits >= split_offset) {
            continue;
        }
        if (!split_before && split_bits < split_offset) {
            continue;
        }

        /*
         * The spatial position stored here is rotated by the offset, in x
         * and in y separately.  The bits of a mask need not be contiguous:
         * subtracting the masked values borrows across the gaps.
         */
        uint32_t acc_addr =
            (((sp_addr & tile_x_mask) - x_offset) & tile_x_mask) |
            (((sp_addr & tile_y_mask) - y_offset) & tile_y_mask);
        int acc_s = is_cm ? (acc_addr >> 5)
                          : (((acc_addr >> 7) << 2) | (acc_addr & 3));

        /* Rows that wrapped around in y go dY further on. */
        uint32_t row_base = store_base;
        if ((sp_addr & tile_y_mask) < y_offset) {
            row_base += rt & 0xFFFFF800;
        }

        int cols = fmt == HMX_CVT_FMT_UH2X2 ? hmx_cfg->mx_cols / 2
                                            : hmx_cfg->mx_cols;
        for (int o = 0; o < cols; o++) {
            int offset = is_cm ? hmx_act_offset_cm(s, o)
                               : hmx_act_offset_sm(s, o);
            int ch = fmt == HMX_CVT_FMT_UH2X2 ? hmx_2x2_channel(o) : o;
            uint8_t val = (cvt->data[acc_s][ch] >> 4) & 0xFF;
            cpu_stb_data_ra(env, row_base + offset, val, ra);
        }
    }

    /* Clear accumulator and flip acc set, unless retaining. */
    if (!retain) {
        for (int s = s_start; s < s_end; s++) {
            memset(&acc->data[s], 0, sizeof(acc->data[s]));
            memset(&acc->high[s], 0, sizeof(acc->high[s]));
        }
        hmx->current_acc_set ^= 1;
    }
}

/*
 * Non-legacy FXP convert: acc -> cvt_future_fxp (deferred; not stored to
 * memory here -- see HELPER(hmx_cvt_rs) and gen_hmx_cvt_store()).
 *
 * Rs bitfield (convert control, read by HELPER(hmx_cvt_rs)):
 *   [0]   acc_clear: 0=clear acc, 1=retain
 *   [1]   relu: 0=apply ReLU (clip negatives), 1=no ReLU (active-low)
 *   [3:2] fb_dst: feedback destination (0=none, 1=out_bias, 2=scale)
 *   [4]   fb_limit: feedback limit mode
 *   [13:12] bias_sel
 */
static void hmx_fxp_convert(const HmxConfig *hmx_cfg, HmxState *hmx,
                            int acc_set, int subcol, int relu,
                            int bias_set, int fb_dst, int fb_limit,
                            uint32_t cur_pc)
{
    HmxAccFxp *acc = &hmx->acc[acc_set & 1].fxp_primary;

    /*
     * Deferred pipeline aging (matching the reference's commit_regs):
     *
     * fb=0 sets cvt_advance=0 (age), fb!=0 sets cvt_advance=1 (don't
     * age). When fb=0 and fb!=0 both occur for the same PC (the same
     * packet), the fb!=0 pass suppresses the aging fb=0 requested.
     *
     * The age+copy itself is deferred until the next consumer (store
     * or the next fb=0 convert) needs the committed data -- see
     * hmx_flush_cvt_fxp().
     */
    if (fb_dst == 0) {
        hmx_flush_cvt_fxp(hmx);
        hmx->cvt_fxp_pending = 1;
        hmx->cvt_fxp_pending_age = 1;
        hmx->cvt_fxp_pending_pc = cur_pc;
    } else {
        if (hmx->cvt_fxp_pending && cur_pc == hmx->cvt_fxp_pending_pc) {
            hmx->cvt_fxp_pending_age = 0;
        } else {
            hmx_flush_cvt_fxp(hmx);
            hmx->cvt_fxp_pending = 1;
            hmx->cvt_fxp_pending_age = 0;
            hmx->cvt_fxp_pending_pc = cur_pc;
        }
    }

    /* Feedback reads from the working buffer (cvt_future_fxp). */
    HmxCvtStateFxp *feedback_buf = &hmx->cvt_future_fxp;

    int32_t  bias_input[HMX_OUTPUT_CHANNELS];
    int16_t  bias_exp[HMX_OUTPUT_CHANNELS];
    int16_t  bias_shape[HMX_OUTPUT_CHANNELS];
    int16_t  bias_scale[HMX_OUTPUT_CHANNELS];
    uint16_t bias_out[HMX_OUTPUT_CHANNELS];

    for (int o = 0; o < hmx_cfg->mx_cols; o++) {
        uint64_t raw = hmx->bias_raw[bias_set][o];
        bias_input[o] = hmx_bias_input_bias(raw);
        /* :sc0 and :sc1 add bias >> 4 to the sub-column itself */
        if (subcol != HMX_SUBCOL_BOTH) {
            bias_input[o] &= ~0xf;
        }
        bias_exp[o]   = (int16_t)hmx_bias_exponent(raw);
        bias_shape[o] = (int16_t)hmx_bias_shape(raw);
        bias_scale[o] = (int16_t)hmx_bias_scale(raw);
        bias_out[o]   = hmx_bias_output_bias_unsigned(raw);
    }

    HmxCvtStateFxp *cvt_out = &hmx->cvt_future_fxp;

    for (int s = 0; s < (int)hmx_cfg->mx_rows; s++) {
        for (int o = 0; o < hmx_cfg->mx_cols; o++) {
            int64_t acc_combined = hmx_fxp_acc_value(hmx_cfg, acc, s, o, subcol);
            int16_t scale = bias_scale[o];
            uint16_t out_bias = bias_out[o];

            if (fb_dst != 0) {
                uint16_t fb = feedback_buf->data[s][o];
                if (fb_dst == 1) {
                    out_bias = fb_limit ? (out_bias > fb ? out_bias : fb)
                                        : (out_bias > fb ? fb : out_bias);
                } else if (fb_dst == 2) {
                    int16_t fb16 = (int16_t)fb;
                    scale = fb_limit ? (scale > fb16 ? scale : fb16)
                                     : (scale > fb16 ? fb16 : scale);
                }
            }

            uint32_t result = hmx_u8_cvt(
                acc_combined, bias_input[o], bias_exp[o],
                bias_shape[o], scale, out_bias,
                /* sat */ relu, /* legacy */ 0);

            cvt_out->data[s][o] = (uint16_t)result;
        }
    }
}

/*
 * Non-legacy UH (2x1) convert: acc -> cvt_future_fxp, combining
 * adjacent spatial pairs via hmx_u16_cvt(). Same deferred-pipeline
 * aging as hmx_fxp_convert(); see that function's comment.
 */
static void hmx_fxp_convert_2x1(const HmxConfig *hmx_cfg, HmxState *hmx,
                                int acc_set, int subcol, int relu,
                                int bias_set, int fb_dst, int extra_8bit,
                                bool extra_scale, uint32_t cur_pc)
{
    HmxAccFxp *acc = &hmx->acc[acc_set & 1].fxp_primary;

    if (fb_dst == 0) {
        hmx_flush_cvt_fxp(hmx);
        hmx->cvt_fxp_pending = 1;
        hmx->cvt_fxp_pending_age = 1;
        hmx->cvt_fxp_pending_pc = cur_pc;
    } else {
        if (hmx->cvt_fxp_pending && cur_pc == hmx->cvt_fxp_pending_pc) {
            hmx->cvt_fxp_pending_age = 0;
        } else {
            hmx_flush_cvt_fxp(hmx);
            hmx->cvt_fxp_pending = 1;
            hmx->cvt_fxp_pending_age = 0;
            hmx->cvt_fxp_pending_pc = cur_pc;
        }
    }

    int32_t  bias_input[HMX_OUTPUT_CHANNELS];
    int16_t  bias_exp[HMX_OUTPUT_CHANNELS];
    int16_t  bias_shape[HMX_OUTPUT_CHANNELS];
    int16_t  bias_scale[HMX_OUTPUT_CHANNELS];
    uint16_t bias_rnd[HMX_OUTPUT_CHANNELS];

    for (int o = 0; o < hmx_cfg->mx_cols; o++) {
        uint64_t raw = hmx->bias_raw[bias_set][o];
        bias_input[o] = hmx_bias_input_bias(raw);
        bias_exp[o]   = (int16_t)hmx_bias_exponent(raw);
        bias_shape[o] = (int16_t)hmx_bias_shape(raw);
        bias_scale[o] = (int16_t)hmx_bias_scale(raw);
        /* UH 2x1 uses rnd_bit (BIAS[22]) instead of the full out_bias. */
        bias_rnd[o] = (raw >> 22) & 1;
    }

    HmxCvtStateFxp *cvt_out = &hmx->cvt_future_fxp;

    for (int s = 0; s < (int)hmx_cfg->mx_rows; s += 2) {
        for (int o = 0; o < hmx_cfg->mx_cols; o++) {
            int64_t acc_ll = hmx_fxp_acc_value(hmx_cfg, acc, s, o, subcol);
            int64_t acc_hl = hmx_fxp_acc_value(hmx_cfg, acc, s + 1, o, subcol);
            uint32_t poly_scale = hmx_u16_scale(bias_scale[o],
                                                hmx->bias_raw[bias_set][o],
                                                extra_scale);

            uint32_t result = hmx_u16_cvt(
                acc_hl, acc_ll, bias_input[o], bias_exp[o],
                bias_shape[o], poly_scale, bias_rnd[o],
                /* sat */ relu, /* legacy */ 0,
                /* has_feedback */ 0, /* has_extra_acc_bits */ extra_8bit);

            result >>= 4;
            cvt_out->data[s][o] = hmx_cvt_out_lo(result);
            cvt_out->data[s + 1][o] = hmx_cvt_out_hi(result);
        }
    }
}

/*
 * Non-legacy UH2X2 convert: acc -> cvt_future_fxp, combining 2x2
 * spatial+channel blocks via hmx_u16x16_cvt(). Same deferred-pipeline
 * aging as hmx_fxp_convert().
 *
 * ch_sel (cvt Rs[10:9]) selects which output channel of each 2x2
 * block the 16-bit result lands in, and which accumulators feed the
 * convert: ch_sel==2 shifts the "low" pair's accumulators into the
 * "high" (odd-channel) slot instead of using the real odd-channel
 * accumulators; any ch_sel != 3 zeroes the low-channel accumulators
 * before combining.
 */
static void hmx_fxp_convert_2x2(const HmxConfig *hmx_cfg, HmxState *hmx,
                                int acc_set, int relu,
                                int bias_set, int fb_dst, int ch_sel,
                                uint32_t cur_pc)
{
    HmxAccFxp *acc = &hmx->acc[acc_set & 1].fxp_primary;
    int output_adjust = (ch_sel == 2) ? 0 : 1;

    if (fb_dst == 0) {
        hmx_flush_cvt_fxp(hmx);
        hmx->cvt_fxp_pending = 1;
        hmx->cvt_fxp_pending_age = 1;
        hmx->cvt_fxp_pending_pc = cur_pc;
    } else {
        if (hmx->cvt_fxp_pending && cur_pc == hmx->cvt_fxp_pending_pc) {
            hmx->cvt_fxp_pending_age = 0;
        } else {
            hmx_flush_cvt_fxp(hmx);
            hmx->cvt_fxp_pending = 1;
            hmx->cvt_fxp_pending_age = 0;
            hmx->cvt_fxp_pending_pc = cur_pc;
        }
    }

    HmxCvtStateFxp *cvt_out = &hmx->cvt_future_fxp;

    for (int s = 0; s < (int)hmx_cfg->mx_rows; s += 2) {
        for (int o = 0; o < hmx_cfg->mx_cols; o += 2) {
            uint64_t raw_lo = hmx->bias_raw[bias_set][o];
            uint64_t raw_hi = hmx->bias_raw[bias_set][o + 1];

            int32_t input_bias = hmx_bias_input_bias(raw_lo);
            int16_t exp = (int16_t)hmx_bias_exponent(raw_lo);
            int16_t shape = (int16_t)hmx_bias_shape(raw_lo);

            uint32_t sig_lo = hmx_bias_scale(raw_lo);
            uint32_t sigmsb_hi = !((raw_hi >> 16) & 1);
            uint32_t sig_hi = raw_hi & 0x3FF;
            uint32_t scale = (((sigmsb_hi << 10) | sig_hi) << 11) |
                             (sig_lo & 0x7FF);

            uint32_t bias1_hi = (raw_hi >> 23) & 0xFF;
            int32_t bias_lo_val = hmx_bias_output_bias(raw_lo);
            uint32_t out_bias = (uint32_t)((bias1_hi << 12) +
                                (bias_lo_val & 0xFFF));

            int64_t bias48 = (int64_t)input_bias << 16;

            int64_t acc_ll = hmx_fxp_acc_value(hmx_cfg, acc, s, o,
                                                HMX_SUBCOL_BOTH);
            int64_t acc_hl = hmx_fxp_acc_value(hmx_cfg, acc, s + 1, o,
                                                HMX_SUBCOL_BOTH);
            int64_t acc_lh = hmx_fxp_acc_value(hmx_cfg, acc, s, o + 1,
                                                HMX_SUBCOL_BOTH);
            int64_t acc_hh = hmx_fxp_acc_value(hmx_cfg, acc, s + 1, o + 1,
                                                HMX_SUBCOL_BOTH);

            if (ch_sel != 3) {
                if (ch_sel == 2) {
                    acc_lh = acc_ll;
                    acc_hh = acc_hl;
                }
                acc_ll = 0;
                acc_hl = 0;
            }

            uint32_t result = hmx_u16x16_cvt(
                acc_hh, acc_hl, acc_lh, acc_ll,
                bias48, exp, shape, scale, out_bias,
                /* sat */ relu, /* legacy */ 0);

            result >>= 4;
            cvt_out->data[s][o + output_adjust] = hmx_cvt_out_lo(result);
            cvt_out->data[s + 1][o + output_adjust] = hmx_cvt_out_hi(result);
            if (!fb_dst) {
                cvt_out->data[s][o + !output_adjust] = 0;
                cvt_out->data[s + 1][o + !output_adjust] = 0;
            }
        }
    }
}

/*
 * M8_cvt_rs_{ub,uh_2x1}[_sc0,_sc1] and uh_2x2 - trigger the deferred FXP
 * convert (acc -> cvt_future_fxp, see hmx_fxp_convert()/
 * hmx_fxp_convert_2x1()/hmx_fxp_convert_2x2()).  The converted data isn't
 * read back through a GPR, it's read back from memory by a later
 * gen_hmx_cvt_store() (M8_mxmem/M8_mxmem_deep/M8_mxmem_2x2).
 */
void HELPER(hmx_cvt_rs)(CPUHexagonState *env, uint32_t rs, uint32_t type)
{
    HmxState *hmx = env->hmx_state;
    int relu = !((rs >> 1) & 1);
    int bias_sel = (rs >> 12) & 0x3;
    int fb_dst = (rs >> 2) & 0x3;
    int fb_limit = (rs >> 4) & 0x1;
    int acc_clear = !(rs & 1);
    uint32_t cur_pc = env->gpr[HEX_REG_PC];
    const HmxConfig *hmx_cfg = hmx_cfg_from_env(env);

    if (hmx_cpu_version(env) < HEX_VER_V75) {
        bias_sel = 0;
    }

    switch (type) {
    case HMX_CVT_RS_UB:
    case HMX_CVT_RS_UB_SC0:
    case HMX_CVT_RS_UB_SC1:
        hmx_fxp_convert(hmx_cfg, hmx, hmx->current_acc_set,
                        type == HMX_CVT_RS_UB_SC0 ? HMX_SUBCOL_LOW :
                        type == HMX_CVT_RS_UB_SC1 ? HMX_SUBCOL_HIGH :
                        HMX_SUBCOL_BOTH,
                        relu, bias_sel, fb_dst, fb_limit, cur_pc);
        if (acc_clear) {
            hmx->cvt_acc_clear_pending = HMX_ACC_CLEAR_FXP;
            hmx->cvt_acc_clear_set = hmx->current_acc_set;
        }
        return;
    case HMX_CVT_RS_UH_2X1:
    case HMX_CVT_RS_UH_2X1_SC0:
    case HMX_CVT_RS_UH_2X1_SC1:
        /* Rs[5]: extra_8bit_acc, see hmx_u16_cvt(). */
        hmx_fxp_convert_2x1(hmx_cfg, hmx, hmx->current_acc_set,
                            type == HMX_CVT_RS_UH_2X1_SC0 ? HMX_SUBCOL_LOW :
                            type == HMX_CVT_RS_UH_2X1_SC1 ? HMX_SUBCOL_HIGH :
                            HMX_SUBCOL_BOTH,
                            relu,
                            bias_sel, fb_dst,
                            ((rs >> 5) & 1) || type != HMX_CVT_RS_UH_2X1,
                            hmx_cpu_version(env) >= HEX_VER_V85, cur_pc);
        if (acc_clear) {
            hmx->cvt_acc_clear_pending = HMX_ACC_CLEAR_FXP;
            hmx->cvt_acc_clear_set = hmx->current_acc_set;
        }
        return;
    case HMX_CVT_RS_UH_2X2:
    {
        /* Rs[10:9]: ch_sel, see hmx_fxp_convert_2x2(). */
        int ch_sel = (rs >> 9) & 0x3;
        hmx_fxp_convert_2x2(hmx_cfg, hmx, hmx->current_acc_set, relu,
                            bias_sel, fb_dst, ch_sel, cur_pc);
        if (acc_clear) {
            hmx->cvt_acc_clear_pending = HMX_ACC_CLEAR_FXP;
            hmx->cvt_acc_clear_set = hmx->current_acc_set;
        }
        return;
    }
    default:
        return;
    }
}

/*
 * M8_commit_packet's HMX half: flush the deferred convert pipeline and
 * any deferred accumulator clear at the end of every packet that has
 * an HMX instruction (see translate.c's gen_commit_packet()). Mirrors
 * the reference's commit_regs + commit_mem.
 */
void HELPER(hmx_commit_packet)(CPUHexagonState *env)
{
    HmxState *hmx = env->hmx_state;

    hmx_flush_cvt_fxp(hmx);
    hmx_flush_acc_clear(env, hmx);
}
