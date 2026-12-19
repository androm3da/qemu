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
#include "qemu/int128.h"
#include "cpu.h"
#include "macros.h"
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
 * Initialize one FP accumulator array to XFP true-zero.
 *
 * All-zero memory is not the reference XFP true-zero: a true zero has
 * sig=0, status.zero=1, exp=-(1<<(EXP-1)), and the shape fields filled.
 * Every FP accumulator reset site on the XFP path must use this rather
 * than memset(0). The pre-v73 path's accumulators are fixed point, for
 * which memset(0) already is zero, so it keeps using
 * plain memset. Only ever called when hmx_cfg->hmx_fp_uses_xfp (see every
 * call site), so hmx_xfp_zero()'s fixed
 * accumulator shape (int=8 frac=22 exp=9) is always the right one --
 * same reasoning as hmx_fp_mac_cache_zero() below.
 */
static void hmx_fp_acc_zero(HmxAccFp *acc)
{
    HmxXfp z = hmx_xfp_zero();
    for (int s = 0; s < HMX_SPATIAL_DIM_FP; s++) {
        for (int o = 0; o < HMX_OUTPUT_CHANNELS; o++) {
            acc->xfp_data[s][o] = z;
        }
    }
}

/*
 * Reset the FP MAC product scratch cache (hmx->fp_mac_cache) to
 * slots which take no part. Called once per rate-8 channel batch. Builds a
 * static zero template once (thread-safe one-time init) and
 * memcpy's it, instead of recomputing hmx_xfp_zero() per cell.
 */
static void hmx_fp_mac_cache_zero(HmxState *hmx)
{
    static HmxXfp template_zero[HMX_NUM_ACC_SETS][HMX_SPATIAL_DIM_FP]
                                    [HMX_OUTPUT_CHANNELS][8];
    static gsize template_filled;

    if (g_once_init_enter(&template_filled)) {
        HmxXfp z = hmx_xfp_no_part();
        for (int a = 0; a < HMX_NUM_ACC_SETS; a++) {
            for (int s = 0; s < HMX_SPATIAL_DIM_FP; s++) {
                for (int o = 0; o < HMX_OUTPUT_CHANNELS; o++) {
                    for (int g = 0; g < 8; g++) {
                        template_zero[a][s][o][g] = z;
                    }
                }
            }
        }
        g_once_init_leave(&template_filled, 1);
    }
    memcpy(hmx->fp_mac_cache, template_zero, sizeof(hmx->fp_mac_cache));
}

/*
 * Initialize all FP accumulators and the FP MAC scratch cache of a
 * zeroed HmxState to XFP true-zero.
 */
void hmx_init_fp_state(void *hmx_state)
{
    HmxState *hmx = hmx_state;
    for (int a = 0; a < HMX_NUM_ACC_SETS; a++) {
        hmx_fp_acc_zero(&hmx->acc[a].fp_primary);
        hmx_fp_acc_zero(&hmx->acc[a].fp_secondary);
    }
    hmx_fp_mac_cache_zero(hmx);
}

/*
 * Forward declaration: defined below, alongside the deferred-convert
 * flush helpers, but needed by the FP matmul path further up in the file.
 */
static void hmx_flush_acc_clear(CPUHexagonState *env, HmxState *hmx);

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
    const HmxConfig *hmx_cfg = hmx_cfg_from_env(env);

    if (hmx_cfg->hmx_fp_uses_xfp) {
        for (int a = 0; a < HMX_NUM_ACC_SETS; a++) {
            hmx_fp_acc_zero(&hmx->acc[a].fp_primary);
            hmx_fp_acc_zero(&hmx->acc[a].fp_secondary);
        }
        hmx_fp_mac_cache_zero(hmx);
    } else {
        memset(&hmx->acc[0].fp_primary, 0, sizeof(HmxAccFp));
        memset(&hmx->acc[0].fp_secondary, 0, sizeof(HmxAccFp));
        memset(&hmx->acc[1].fp_primary, 0, sizeof(HmxAccFp));
        memset(&hmx->acc[1].fp_secondary, 0, sizeof(HmxAccFp));
    }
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
    int is_flt = (act_type == HMX_ACT_HF) || (act_type == HMX_ACT_F8);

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

    /*
     * FP mode: clear LSB of tile masks so spatial iteration steps by 2.
     * Each FP16 value occupies 2 crouton bytes (adjacent spatial
     * positions), so the spatial loop must skip odd positions.
     */
    if (is_flt) {
        hmx->tile_x_mask &= ~1;
        hmx->tile_y_mask &= ~1;
    }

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

/*
 * The limits of an FP multiply: it reads at most 32 activation croutons and
 * sums at most 1024 input channels between its filter taps.  Channels that
 * its channel range leaves out of the first crouton are not summed.
 */
#define HMX_FP_MAX_CROUTONS 32
#define HMX_FP_MAX_CHANNELS 1024

/* Room for the largest accumulator array: 32 x 32 XFP cells of 16 bytes. */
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

/* In SM layout each little-endian halfword holds two FP8 activations. */
static void hmx_expand_f8(uint8_t *buf, unsigned odd)
{
    for (int i = 0; i < HMX_ACT_CROUTON_SIZE; i += 2) {
        unsigned f8 = buf[i + odd];
        uint16_t hf = f8 == 0x80 ? 0xfe00 :
                      ((f8 & 0x80) << 8) | ((f8 & 0x7f) << 7);

        stw_le_p(buf + i, hf);
    }
}

/*
 * Return the last crouton loaded. Expand the first before accessing the
 * second so a fault leaves the first crouton in its architectural form.
 */
static uint8_t *hmx_load_act(CPUHexagonState *env, uint32_t rs, uint32_t rt,
                             uint32_t params, uintptr_t ra)
{
    HmxState *hmx = env->hmx_state;
    int act_type = HMX_UNPACK_ACT_TYPE(params);
    int act_fmt = HMX_UNPACK_ACT_FMT(params);
    uint8_t *buf = hmx->act_buffer;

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
        return NULL;
    }

    /* The budget of an FXP multiply: one per weight vector. */
    hmx->mac_cycle_limit = 512;

    /*
     * FP8 odd-byte select: Rs[0] picks the even (0) or odd (1) byte of
     * each 16-bit activation word for F8 expansion.
     */
    hmx->is_f8_odd = (act_type == HMX_ACT_F8) ? (rs & 1) : 0;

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

    hmx_ld_bytes(env, base_addr, buf, HMX_ACT_CROUTON_SIZE, NULL, ra);
    if (need_second) {
        if (act_type == HMX_ACT_F8) {
            hmx_expand_f8(buf, hmx->is_f8_odd);
        }
        buf += HMX_ACT_CROUTON_SIZE;
        hmx_ld_bytes(env, base_addr + hmx->dY, buf, HMX_ACT_CROUTON_SIZE,
                     NULL, ra);
    }
    return buf;
}

void HELPER(hmx_act_load)(CPUHexagonState *env, uint32_t rs, uint32_t rt,
                          uint32_t params)
{
    uint8_t *buf = hmx_load_act(env, rs, rt, params, GETPC());

    if (buf && HMX_UNPACK_ACT_TYPE(params) == HMX_ACT_F8) {
        hmx_expand_f8(buf, rs & 1);
    }
}

void *HELPER(hmx_act_f8)(CPUHexagonState *env, uint32_t rs, uint32_t rt,
                         uint32_t params)
{
    return hmx_load_act(env, rs, rt, params, GETPC());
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

    if (act_type == HMX_ACT_F8) {
        hmx_expand_f8(hmx->act_buffer, hmx->is_f8_odd);
    }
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
 * Before v73 the FP accumulator is 64-bit fixed point with its least
 * significant bit at 2^-46, so it covers [-2^17, 2^17).  Exponent 31 of an
 * FP16 operand is an ordinary exponent: there is no Inf or NaN.
 *
 * Each product is checked against that range.  The sum is checked once for
 * each pair of input channels (2n, 2n + 1), or after each channel when the
 * rate is 1, so it may leave the range and come back within a pair.
 * Meanwhile HmxAccFp.carry holds what does not fit, in units of 2^64.
 *
 * Overflow is sticky: the sum of an overflowed accumulator is not checked
 * again, but a product which by itself overflows still adds its sign to the
 * overflow.  These are the bits of HmxAccFp.ovf.
 */
#define HMX_FP_FIX_OVF_POS 1
#define HMX_FP_FIX_OVF_NEG 2

/* v >> n, for n > 0, rounded to nearest with ties to even */
static uint64_t hmx_round_shift(uint64_t v, int n)
{
    uint64_t half, rem, q;

    if (n >= 64) {
        /* No caller has v above half of 2^64 */
        return 0;
    }
    half = UINT64_C(1) << (n - 1);
    rem = v & MAKE_64BIT_MASK(0, n);
    q = v >> n;
    return q + (rem > half || (rem == half && (q & 1)));
}

/* At the end of a pair of input channels: did the sum leave the range? */
static void hmx_fp_fix_check(uint8_t *ovf, int32_t *carry)
{
    if (*carry && !*ovf) {
        *ovf = *carry > 0 ? HMX_FP_FIX_OVF_POS : HMX_FP_FIX_OVF_NEG;
    }
    *carry = 0;
}

/*
 * Add the FP16 product a * b, rounded to the accumulator's least
 * significant bit.
 */
static void hmx_fp_fix_mac(uint64_t *acc, uint8_t *ovf, int32_t *carry,
                           uint16_t a, uint16_t b)
{
    uint32_t exp_a = extract32(a, 10, 5);
    uint32_t exp_b = extract32(b, 10, 5);
    uint64_t sig = (uint64_t)(extract32(a, 0, 10) | (exp_a ? 0x400 : 0)) *
                   (extract32(b, 0, 10) | (exp_b ? 0x400 : 0));
    /* The product is sig * 2^(shift - 46) */
    int shift = (int)MAX(exp_a, 1) + (int)MAX(exp_b, 1) - 4;
    bool sign = (a ^ b) & 0x8000;
    Int128 prod;
    uint64_t lo;
    int64_t sum, hi;

    if (shift < 0) {
        prod = int128_make64(hmx_round_shift(sig, -shift));
    } else {
        prod = int128_lshift(int128_make64(sig), shift);
    }
    if (sign) {
        prod = int128_neg(prod);
    }

    /* Split the product into hi * 2^64 + (int64_t)lo */
    lo = int128_getlo(prod);
    hi = int128_gethi(prod) + (lo >> 63);
    if (hi) {
        *ovf |= sign ? HMX_FP_FIX_OVF_NEG : HMX_FP_FIX_OVF_POS;
    }
    if (sadd64_overflow(*acc, lo, &sum)) {
        hi += (int64_t)lo < 0 ? -1 : 1;
    }
    *acc = sum;
    *carry += hi;
}

/*
 * Convert one accumulator to FP16, with the bias register as it is before
 * v73 (the high word is not used):
 *   [5:0]    signed exponent of a power of two scale
 *   [10:6]   saturation: lowers the largest exponent of the result
 *   [15:11]  more significand bits of the output bias
 *   [31:16]  FP16 output bias, added before the scale
 */
static uint16_t hmx_fp_fix_convert(uint64_t acc, uint8_t ovf, uint32_t bias)
{
    /* -32 acts as -31 */
    int shift = MAX(sextract32(bias, 0, 6), -31);
    uint16_t max = ((31 - extract32(bias, 6, 5)) << 10) | 0x3FF;
    uint32_t exp = extract32(bias, 26, 5);
    uint64_t sig = (extract32(bias, 16, 10) << 5) | extract32(bias, 11, 5) |
                   (exp ? 1 << 15 : 0);
    uint64_t out_bias = sig << (MAX(exp, 1) + 16);
    uint16_t sign;
    uint64_t mag, n;
    int64_t sum;
    int e, rshift;

    if (ovf & HMX_FP_FIX_OVF_NEG) {
        return 0x8000 | max;
    }
    if (ovf & HMX_FP_FIX_OVF_POS) {
        return max;
    }

    /* Unlike the accumulation, this sum wraps around. */
    sum = acc + (bias & 0x80000000 ? -out_bias : out_bias);
    if (sum == 0) {
        return 0;
    }
    sign = sum < 0 ? 0x8000 : 0;
    mag = sum < 0 ? -(uint64_t)sum : sum;

    /* Round mag * 2^(shift - 46) to FP16, ties to even. */
    e = MAX(63 - clz64(mag) + shift - 46, -14);
    if (e > 16) {
        return sign | max;
    }
    rshift = e - 10 - shift + 46;
    n = rshift > 0 ? hmx_round_shift(mag, rshift) : mag << -rshift;
    return sign | MIN(((e + 14) << 10) + n, max);
}

/*
 * FP spatial MAC, fixed-point-accumulator path (before v73). Same
 * tap/spatial-mask addressing as the integer multiply, but FP16
 * activations pack 2 bytes per spatial slot (half the density of FXP's
 * 1 byte/slot), so only even raw spatial positions map to a valid
 * fp_spatial cell.
 */
static void hmx_fp_spatial_mac_fixed(
    HmxState *hmx, const uint16_t *wei,
    const uint8_t *act_fp,
    int y_count, int x_count,
    const int *intra_y_array, const int *intra_x_array,
    int y_tap, int x_tap,
    int32_t tile_x_mask, int32_t tile_y_mask,
    int ch_addr, int drop, int deep,
    int current_acc, int format_mask,
    int input_channel_raw, bool check_each)
{
    for (int iy = 0; iy < y_count; iy++) {
        int intra_y = intra_y_array[iy];
        int32_t y_ovf = 0;
        int32_t act_y = hmx_inc_with_spatial_mask_ovf(
            y_tap, intra_y, tile_y_mask, &y_ovf);
        act_y = (act_y & 0x7FFFFFFF) + y_ovf * 0x800;

        for (int ix = 0; ix < x_count; ix++) {
            int intra_x = intra_x_array[ix];
            int32_t x_ovf = 0;
            int32_t output_idx = hmx_inc_with_spatial_mask_ovf(
                x_tap, intra_x, tile_x_mask, &x_ovf);
            int acc_sel = x_ovf
                ? (current_acc ^ 1) & 1
                : current_acc & 1;

            output_idx |= intra_y;

            int spatial = ((output_idx >> 5) & ~format_mask)
                        | (output_idx & format_mask);

            if (x_ovf && (drop || deep)) {
                continue;
            }

            if (spatial & 1) {
                continue;
            }
            int fp_spatial = spatial >> 1;
            if (fp_spatial < 0 || fp_spatial >= HMX_SPATIAL_DIM_FP) {
                continue;
            }

            int32_t act_idx = (act_y + intra_x + ch_addr) & 0xFFF;
            uint16_t act = lduw_le_p(act_fp + (act_idx & ~1));

            HmxAccFp *acc = &hmx->acc[acc_sel].fp_primary;

            for (int o = 0; o < HMX_OUTPUT_CHANNELS; o++) {
                uint8_t *ovf = &acc->ovf[fp_spatial][o];
                int32_t *carry = &acc->carry[fp_spatial][o];

                if (!check_each && !(input_channel_raw & 1)) {
                    hmx_fp_fix_check(ovf, carry);
                }
                hmx_fp_fix_mac(&acc->data[fp_spatial][o], ovf, carry, act,
                               wei[o]);
                if (check_each || (input_channel_raw & 1)) {
                    hmx_fp_fix_check(ovf, carry);
                }
            }
        }
    }
}

/*
 * M8_mxmem_wei_hf - FP weight load + matrix multiply against the
 * activation latched by the preceding act-load instruction, fixed-point-
 * accumulator path (!hmx_cfg->hmx_fp_uses_xfp, i.e. before v73).  There
 * is no BF16, F8 or group convolution on these versions, and they do not
 * negate the weights for Rs[5].
 *
 * Unlike the FXP path, weight-vector validity is a plain Rt-derived
 * bound (no MAC-cycle-budget/decompression-buffer clamp -- the
 * reference doesn't apply hmx_fxp_max_valid_vec()-style limits here).
 */
static void hmx_matmul_fp_fixed(CPUHexagonState *env, uint32_t rs,
                                uint32_t rt, uint32_t params, uintptr_t ra)
{
    HmxState *hmx = env->hmx_state;

    hmx_flush_acc_clear(env, hmx);

    int wei_mod = HMX_UNPACK_MOD(params);
    int current_acc = hmx->current_fp_acc_set;
    const HmxConfig *hmx_cfg = hmx_cfg_from_env(env);

    int wei_type = HMX_UNPACK_WEI_TYPE(params);

    /* FXP and FP use the same mx_cols-sized VTCM weight mapping. */
    uint32_t wei_base = rs & ~(hmx_cfg->mx_cols * HMX_OUTPUT_WORD_BYTES - 1);
    int max_valid_vec = rt / (hmx_cfg->mx_cols * HMX_OUTPUT_WORD_BYTES);

    hmx->is_bf16 = false;

    HmxUndo undo;
    hmx_undo_begin(&undo, hmx, &hmx->acc[current_acc].fp_primary.data,
                   wei_mod == HMX_MOD_DR
                       ? NULL : &hmx->acc[current_acc ^ 1].fp_primary.data,
                   sizeof(hmx->acc[0].fp_primary.data));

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

    int format_offset = hmx->format_offset;
    int32_t tile_x_mask = hmx->tile_x_mask;
    int32_t tile_y_mask = hmx->tile_y_mask;
    int32_t tile_x_mask_msb = tile_x_mask | (1 << 31);
    int32_t tile_y_mask_msb = tile_y_mask | (1 << 31);
    int32_t tile_x_inc = hmx->tile_x_inc;
    int32_t tile_y_inc = hmx->tile_y_inc;
    int format_mask = (1 << format_offset) - 1;

    int x_tap_array[HMX_MAX_TAP_ARRAY];
    int y_tap_array[HMX_MAX_TAP_ARRAY];
    int intra_x_array[HMX_MAX_TAP_ARRAY];
    int intra_y_array[HMX_MAX_TAP_ARRAY];

    int x_tap_count = hmx_compute_indices(
        x_start, x_stop, tile_x_inc, tile_x_mask_msb,
        x_dilate, x_tap_array, HMX_MAX_TAP_ARRAY);
    int y_tap_count = hmx_compute_indices(
        hmx->y_start, hmx->y_stop, tile_y_inc, tile_y_mask_msb,
        hmx->y_dilate, y_tap_array, HMX_MAX_TAP_ARRAY);
    int x_count = hmx_compute_indices(
        0, 0x7FFFFFFF, tile_x_inc, tile_x_mask_msb,
        0, intra_x_array, HMX_MAX_TAP_ARRAY);
    int y_count = hmx_compute_indices(
        0, 0x7FFFFFFF, tile_y_inc, tile_y_mask_msb,
        0, intra_y_array, HMX_MAX_TAP_ARRAY);

    int ch_start = hmx->ch_start;
    int ch_stop = hmx->ch_stop;

    /*
     * FP activations are loaded into act_buffer in raw crouton layout;
     * read a little-endian halfword at the even byte offset.
     */
    const uint8_t *act_fp = hmx->act_buffer;

    int wgt_stream_idx = 0;
    /* HF: 2 input channels per 128B vector; F8: 4. */
    const int cpv = (wei_type == HMX_WEI_HF) ? 2 : 4;
    uint32_t wei_words[HMX_OUTPUT_CHANNELS];
    int prev_vec_idx = -1;

    int num_deep_blk = deep ? 2 : 1;
    /* Past the limit, the last one read ends the channel range. */
    int num_croutons = MIN(hmx->blocks, HMX_FP_MAX_CROUTONS);
    uint32_t act_base = hmx->act_rs & 0xFFFFF800;

    /* The channel loop advances a batch of 8 at a time, or of 4. */
    const int rate = hmx_cfg->mx_fp_rate == 8 ? 8 : 4;
    int input_ch_stride = 1 << format_offset;
    int input_channels = hmx_cfg->mx_fp_cols << format_offset;

    for (int crouton_idx = 0; crouton_idx < num_croutons; crouton_idx++) {
        if (num_croutons > 1) {
            hmx_reload_act_crouton(env, hmx, act_base, crouton_idx,
                                   hmx->act_type, &undo, ra);
        }

        int crouton_ch_start, crouton_ch_stop;
        hmx_crouton_ch_range(crouton_idx, num_croutons, ch_start, ch_stop,
                             &crouton_ch_start, &crouton_ch_stop);

        int input_ch_start = crouton_ch_start << format_offset;
        int input_ch_end = crouton_ch_stop << format_offset;
        if (num_croutons > 1 && crouton_idx != num_croutons - 1) {
            input_ch_end = input_channels;
        }

        /*
         * The channels multiplied, which need not be whole batches of the
         * loop below: its other lanes add nothing and do not use up the
         * weight stream.
         */
        int ch_first = crouton_ch_start & ~3;
        int ch_limit = ROUND_UP(input_ch_end >> format_offset, 4);

        if (rate == 8) {
            int align_mask = 0xfff8 << format_offset;

            input_ch_start &= align_mask;
            input_ch_end = (input_ch_end & 0x1f)
                ? ((input_ch_end + 32) & align_mask)
                : (input_ch_end & align_mask);
        }

        for (int ytd = 0; ytd < y_tap_count; ytd++) {
            int y_tap = y_tap_array[ytd];

            for (int deep_blk = 0; deep_blk < num_deep_blk; deep_blk++) {
                for (int xtd = 0; xtd < x_tap_count; xtd++) {
                    int x_tap = x_tap_array[xtd];

                    for (int input_ch_idx = input_ch_start;
                         input_ch_idx < input_ch_end;
                         input_ch_idx += rate * input_ch_stride) {
                        /* The weight stream counts the channels summed. */
                        if (wgt_stream_idx >= HMX_FP_MAX_CHANNELS) {
                            return;
                        }

                        for (int lane = 0; lane < rate; lane++) {
                            int ch_addr = input_ch_idx +
                                          lane * input_ch_stride;
                            int input_channel_raw = ch_addr >> format_offset;
                            int vec_idx = wgt_stream_idx / cpv;

                            if (input_channel_raw < ch_first ||
                                input_channel_raw >= ch_limit) {
                                continue;
                            }

                            if (vec_idx <= max_valid_vec &&
                                wgt_stream_idx < HMX_FP_MAX_CHANNELS) {
                                if (vec_idx != prev_vec_idx) {
                                    hmx_preload_weight_vec(
                                        hmx_cfg, env, wei_base, vec_idx,
                                        wei_words, &undo, ra);
                                    prev_vec_idx = vec_idx;
                                }

                                uint16_t wei[HMX_OUTPUT_CHANNELS];
                                int sub_idx = wgt_stream_idx % cpv;
                                for (int o = 0; o < HMX_OUTPUT_CHANNELS; o++) {
                                    wei[o] = extract32(wei_words[o],
                                                       sub_idx * 16, 16);
                                }

                                hmx_fp_spatial_mac_fixed(
                                    hmx, wei, act_fp,
                                    y_count, x_count,
                                    intra_y_array, intra_x_array,
                                    y_tap, x_tap,
                                    tile_x_mask, tile_y_mask,
                                    ch_addr, drop, deep,
                                    current_acc, format_mask,
                                    input_channel_raw,
                                    hmx_cfg->mx_fp_rate == 1);
                            }
                            wgt_stream_idx++;
                        }
                    }
                }
                if (deep) {
                    current_acc = (current_acc ^ 1) & 1;
                }
            }
        }
    }
}

/*
 * Extract one weight column set for the XFP path
 * (hmx_cfg->hmx_fp_uses_xfp): HF (2 weights per 32-bit word) or F8 (4 per
 * word, expanded to FP16 via the same raw-bit-shift F8->FP16 mapping
 * HELPER(hmx_act_load) uses for F8 activations). Leaves each result as a
 * raw FP16/BF16 uint16_t
 * since hmx_fp_spatial_mac_xfp() decodes through hmx_xfp_decode_fp16()/
 * hmx_xfp_decode_bf16() instead -- the bit-exact flat XFP decode, not
 * a host floating-point approximation.
 */
static void hmx_fp_extract_weights_xfp(
    const uint32_t *wei_words, int sub_idx, int wei_type,
    int wei_negate, uint16_t *wei_raw)
{
    for (int o = 0; o < HMX_OUTPUT_CHANNELS; o++) {
        uint16_t f16;
        if (wei_type == HMX_WEI_HF) {
            f16 = (wei_words[o] >> (sub_idx * 16)) & 0xFFFF;
        } else {
            static const int f8_byte_order[4] = { 0, 2, 1, 3 };
            int byte_pos = f8_byte_order[sub_idx];
            uint8_t f8 = (wei_words[o] >> (byte_pos * 8)) & 0xFF;
            if (f8 == 0x80) {
                f16 = 0xFE00;
            } else {
                f16 = ((f8 & 0x80) << 8) | ((f8 & 0x7F) << 7);
            }
        }
        if (wei_negate) {
            f16 ^= 0x8000;
        }
        wei_raw[o] = f16;
    }
}

/*
 * Flat XFP MAC. Decodes each gated weight once per call and each
 * activation once per cell (both invariant across the inner loops);
 * the decode is a pure function of its args so this is bit-identical
 * regardless of how many times a given raw value is decoded.
 * is_bf16 selects the decode per site.
 */
static void hmx_fp_spatial_mac_xfp(
    const HmxConfig *hmx_cfg,
    HmxState *hmx, const uint16_t *wei_raw,
    const uint8_t *act_fp,
    int y_count, int x_count,
    const int *intra_y_array, const int *intra_x_array,
    int y_tap, int x_tap,
    int32_t tile_x_mask, int32_t tile_y_mask,
    int ch_addr, int drop, int deep,
    int current_acc, int format_mask,
    int group_idx, int group_size, int out_start, int out_end,
    HexagonXfpUsr mac_usr, int input_channel_raw, int force_zero_wgt,
    bool force_zero_act, int is_bf16)
{
    int rate = hmx_cfg->mx_fp_rate;
    int group_pos = input_channel_raw & (rate - 1);
    int parallel_group_size = hmx_cfg->mx_fp_cols / hmx_cfg->mx_parallel_grps;

    int chan_insert_zero =
        (rate == 8) && (group_size <= 4) &&
        ((input_channel_raw / group_size) != group_idx);
    bool col8 = hmx_cfg->mx_fp_grp4_col8 && group_size == 4;

    /*
     * MAC decode/mult forces nan_propagate=1 locally; batch8 uses the
     * caller's mac_usr.
     */
    HexagonXfpUsr mac_usr_mult = mac_usr;
    mac_usr_mult.nan_propagate = 1;

    HmxXfp wei_decoded[HMX_OUTPUT_CHANNELS];
    for (int o = out_start; o < out_end; o++) {
        int mod_col = o & (parallel_group_size - 1);
        uint16_t wgt = wei_raw[o];
        if (chan_insert_zero || force_zero_wgt) {
            wgt = 0;
        }
        if (col8) {
            /* Block j belongs to group 2j + (j & 1) */
            if ((group_idx & 1) != ((group_idx >> 1) & 1)) {
                wgt = 0;
            }
        } else if (parallel_group_size > 8) {
            if (group_size <= 8 &&
                mod_col / group_size !=
                    group_idx % (parallel_group_size / group_size)) {
                wgt = 0;
            }
        } else {
            if (group_size <= 4 &&
                mod_col / group_size !=
                    group_idx % (parallel_group_size / group_size)) {
                wgt = 0;
            }
        }
        wei_decoded[o] = is_bf16
            ? hmx_xfp_decode_bf16(mac_usr_mult, wgt)
            : hmx_xfp_decode_fp16(mac_usr_mult, wgt);
    }

    for (int iy = 0; iy < y_count; iy++) {
        int intra_y = intra_y_array[iy];
        int32_t y_ovf = 0;
        int32_t act_y = hmx_inc_with_spatial_mask_ovf(
            y_tap, intra_y, tile_y_mask, &y_ovf);
        act_y = (act_y & 0x7FFFFFFF) + y_ovf * 0x800;

        for (int ix = 0; ix < x_count; ix++) {
            int intra_x = intra_x_array[ix];
            int32_t x_ovf = 0;
            int32_t output_idx = hmx_inc_with_spatial_mask_ovf(
                x_tap, intra_x, tile_x_mask, &x_ovf);
            int acc_sel = x_ovf
                ? (current_acc ^ 1) & 1
                : current_acc & 1;

            output_idx |= intra_y;

            int spatial = ((output_idx >> 5) & ~format_mask)
                        | (output_idx & format_mask);

            if (x_ovf && (drop || deep)) {
                continue;
            }

            if (spatial & 1) {
                continue;
            }
            int fp_spatial = spatial >> 1;
            if (fp_spatial < 0 || fp_spatial >= HMX_SPATIAL_DIM_FP) {
                continue;
            }

            int32_t act_idx = (act_y + intra_x + ch_addr) & 0xFFF;
            uint16_t act = force_zero_act ? 0 :
                           lduw_le_p(act_fp + (act_idx & ~1));
            HmxXfp act_decoded = is_bf16
                ? hmx_xfp_decode_bf16(mac_usr_mult, act)
                : hmx_xfp_decode_fp16(mac_usr_mult, act);

            HmxAccFp *acc = &hmx->acc[acc_sel].fp_primary;

            for (int o = out_start; o < out_end; o++) {
                /*
                 * A lane which takes no part leaves a true zero.
                 *
                 * Grouped/depthwise gates most columns to zero but
                 * still needs a product per rate-8 slot; take the
                 * finite-activation shortcut. Must recheck
                 * act.status.inf: the shortcut is invalid for
                 * Inf/NaN.
                 */
                HmxXfp prod;
                if (force_zero_act && !hmx_cfg->mx_fp_ch_outside_macs) {
                    prod = hmx_xfp_no_part();
                } else if (wei_decoded[o].status.zero &&
                           !act_decoded.status.inf) {
                    prod = hmx_xfp_mult_zero_weight(act_decoded);
                } else {
                    prod = hmx_xfp_mult(mac_usr_mult, act_decoded,
                                        wei_decoded[o]);
                }
                /*
                 * Product cache and accumulator are flat-typed: write
                 * directly, no per-product HexagonXfp conversion.
                 */
                hmx->fp_mac_cache[acc_sel][fp_spatial][o][group_pos] = prod;

                if (group_pos == rate - 1) {
                    acc->xfp_data[fp_spatial][o] = hmx_xfp_batch8(
                        hmx_cfg, mac_usr,
                        hmx->fp_mac_cache[acc_sel][fp_spatial][o],
                        acc->xfp_data[fp_spatial][o]);
                }
            }
        }
    }
}

/*
 * M8_mxmem_wei_{hf,f8} - FP weight load + matrix multiply, bit-exact
 * XFP MAC path (hmx_cfg->hmx_fp_uses_xfp). Structurally the same tap/
 * channel/group loop nest as hmx_matmul_fp_fixed(), but the innermost MAC
 * goes through hmx_fp_spatial_mac_xfp()'s rate-8 product cache +
 * hmx_xfp_batch8() reduce instead of a running fixed-point sum.
 *
 * The "valid_fp8_batch" handling below is a real hardware quirk, not
 * an approximation: from v75 a rate-8 batch that started with a weight
 * vector still in range must keep running (with the out-of-range channels'
 * weight forced to zero) so hmx_xfp_batch8()'s reduction still fires
 * at group_pos==rate-1 -- skipping those channels entirely
 * would drop the final reduction for grouped/F8 convolutions whose
 * channel count isn't a multiple of the weight range, leaving that
 * accumulator cell stuck without its rate-8 reduce ever running.
 * v73 runs such a batch to its end too, but its lanes past the range
 * take no part once their block of 4 weight positions starts outside it.
 */
static void hmx_matmul_fp_xfp(CPUHexagonState *env, uint32_t rs, uint32_t rt,
                              uint32_t params, uintptr_t ra)
{
    HmxState *hmx = env->hmx_state;
    int wei_type = HMX_UNPACK_WEI_TYPE(params);
    const HmxConfig *hmx_cfg = hmx_cfg_from_env(env);

    hmx_flush_acc_clear(env, hmx);

    int wei_mod = HMX_UNPACK_MOD(params);
    int current_acc = hmx->current_fp_acc_set;

    HexagonXfpUsr mac_usr = {
        .inf_nan_enable = GET_USR_FIELD(USR_FPCOPROC_INFNAN),
        .nan_propagate = GET_USR_FIELD(USR_FPCOPROC_NANPROP),
    };

    int wei_negate = (rs >> 5) & 1;
    uint32_t wei_base = rs & ~(hmx_cfg->mx_cols * HMX_OUTPUT_WORD_BYTES - 1);
    int max_valid_vec = rt / (hmx_cfg->mx_cols * HMX_OUTPUT_WORD_BYTES);

    /*
     * Weights are loaded up to a multiple of 4 channels (2 vectors) when
     * less than 8 products are reduced at a time, the rest being zeros that
     * count as in range.  With 8 only whole vectors are loaded.
     */
    int max_fill_vec = max_valid_vec;
    if (hmx_cfg->mx_fp_rate != 8 && wei_type == HMX_WEI_HF) {
        max_fill_vec |= 1;
    }

    hmx->is_bf16 = ((rs >> HMX_MATMUL_RS_BF16_BIT) & 1)
                && (wei_type == HMX_WEI_HF)
                && hmx_cfg->hmx_bf16_en;

    HmxUndo undo;
    hmx_undo_begin(&undo, hmx, &hmx->acc[current_acc].fp_primary.xfp_data,
                   wei_mod == HMX_MOD_DR
                       ? NULL : &hmx->acc[current_acc ^ 1].fp_primary.xfp_data,
                   sizeof(hmx->acc[0].fp_primary.xfp_data));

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

    int format_offset = hmx->format_offset;
    int32_t tile_x_mask = hmx->tile_x_mask;
    int32_t tile_y_mask = hmx->tile_y_mask;
    int32_t tile_x_mask_msb = tile_x_mask | (1 << 31);
    int32_t tile_y_mask_msb = tile_y_mask | (1 << 31);
    int32_t tile_x_inc = hmx->tile_x_inc;
    int32_t tile_y_inc = hmx->tile_y_inc;
    int format_mask = (1 << format_offset) - 1;

    int x_tap_array[HMX_MAX_TAP_ARRAY];
    int y_tap_array[HMX_MAX_TAP_ARRAY];
    int intra_x_array[HMX_MAX_TAP_ARRAY];
    int intra_y_array[HMX_MAX_TAP_ARRAY];

    int x_tap_count = hmx_compute_indices(
        x_start, x_stop, tile_x_inc, tile_x_mask_msb,
        x_dilate, x_tap_array, HMX_MAX_TAP_ARRAY);
    int y_tap_count = hmx_compute_indices(
        hmx->y_start, hmx->y_stop, tile_y_inc, tile_y_mask_msb,
        hmx->y_dilate, y_tap_array, HMX_MAX_TAP_ARRAY);
    int x_count = hmx_compute_indices(
        0, 0x7FFFFFFF, tile_x_inc, tile_x_mask_msb,
        0, intra_x_array, HMX_MAX_TAP_ARRAY);
    int y_count = hmx_compute_indices(
        0, 0x7FFFFFFF, tile_y_inc, tile_y_mask_msb,
        0, intra_y_array, HMX_MAX_TAP_ARRAY);

    int ch_start = hmx->ch_start;
    int ch_stop = hmx->ch_stop;

    const uint8_t *act_fp = hmx->act_buffer;

    int wgt_stream_idx = 0;
    /* Channels that have done a MAC, against HMX_FP_MAX_CHANNELS. */
    int mac_channels = 0;
    /*
     * Rate-8 batch-start weight-vector index. Latched at the first
     * channel of each rate-8 batch; used to decide whether
     * out-of-range channels within a started batch still emit a
     * zero-weight MAC -- see this function's doc comment.
     */
    int fp8_batch_start_vec = 0;
    int cpv = (wei_type == HMX_WEI_HF) ? 2 : 4;
    uint32_t wei_words[HMX_OUTPUT_CHANNELS];
    int prev_vec_idx = -1;

    int num_deep_blk = deep ? 2 : 1;
    /* Past the limit, the last one read ends the channel range. */
    int num_croutons = MIN(hmx->blocks, HMX_FP_MAX_CROUTONS);
    uint32_t act_base = hmx->act_rs & 0xFFFFF800;

    int group_count = hmx->group_count;
    int group_size = hmx->group_size;
    int parallel_group_size = hmx_cfg->mx_fp_cols / hmx_cfg->mx_parallel_grps;
    int input_ch_stride = 1 << format_offset;
    int input_channels = (hmx_cfg->mx_fp_cols << format_offset) / group_count;

    /*
     * FP rate-8 input-channel batch stride. For mx_fp_rate==8 (every
     * config -- see hmx_config.c) the outer channel loop
     * advances a whole rate-8 batch at a time.
     */
    int input_ch_fp_rate_stride = 4 * input_ch_stride;
    if (hmx_cfg->mx_fp_rate == 2 && group_size <= parallel_group_size / 2) {
        input_ch_fp_rate_stride = hmx_cfg->mx_fp_rate * input_ch_stride;
    } else if (hmx_cfg->mx_fp_rate == 8) {
        input_ch_fp_rate_stride = hmx_cfg->mx_fp_rate * input_ch_stride;
    }

    for (int crouton_idx = 0; crouton_idx < num_croutons; crouton_idx++) {
        if (num_croutons > 1) {
            hmx_reload_act_crouton(env, hmx, act_base, crouton_idx,
                                   hmx->act_type, &undo, ra);
        }

        int crouton_ch_start, crouton_ch_stop;
        hmx_crouton_ch_range(crouton_idx, num_croutons, ch_start, ch_stop,
                             &crouton_ch_start, &crouton_ch_stop);

        int input_ch_start = crouton_ch_start << format_offset;
        int input_ch_end = crouton_ch_stop << format_offset;
        if (num_croutons > 1 && crouton_idx != num_croutons - 1) {
            input_ch_end = input_channels;
        }

        /*
         * The channels multiplied, which need not be whole batches of the
         * loop below: its other lanes take a zero weight and do not use up
         * the weight stream.
         */
        int ch_first = crouton_ch_start &
                       ~(hmx_cfg->mx_fp_ch_start_align - 1);
        int ch_limit = ROUND_UP(input_ch_end >> format_offset, 4);

        if (hmx_cfg->mx_fp_rate == 8) {
            int align_mask = 0xfff8 << format_offset;
            input_ch_start &= align_mask;
            input_ch_end = (input_ch_end & 0x1f)
                ? ((input_ch_end + 32) & align_mask)
                : (input_ch_end & align_mask);
        }

        for (int ytd = 0; ytd < y_tap_count; ytd++) {
            int y_tap = y_tap_array[ytd];

            for (int deep_blk = 0; deep_blk < num_deep_blk; deep_blk++) {
                for (int xtd = 0; xtd < x_tap_count; xtd++) {
                    int x_tap = x_tap_array[xtd];

                    for (int input_ch_idx = input_ch_start;
                         input_ch_idx < input_ch_end;
                         input_ch_idx += input_ch_fp_rate_stride) {
                        if (mac_channels >= HMX_FP_MAX_CHANNELS) {
                            return;
                        }

                        int saved_wgt_stream_idx = wgt_stream_idx;
                        int saved_mac_channels = mac_channels;

                        /*
                         * Start of a new raw rate-8 channel batch:
                         * re-zero the FP MAC product scratch to XFP
                         * true-zero so channels skipped (e.g.
                         * weight-vector out of range) contribute a
                         * true-zero product to the reduction.
                         */
                        hmx_fp_mac_cache_zero(hmx);

                        for (int group_idx = 0; group_idx < group_count;
                             group_idx++) {
                            wgt_stream_idx = saved_wgt_stream_idx;
                            /* The groups run alongside each other. */
                            mac_channels = saved_mac_channels;

                            int input_ch_start_group = input_ch_idx +
                                (group_idx << format_offset) * group_size;
                            int input_ch_stop_group =
                                input_ch_start_group + 4 * input_ch_stride;
                            if (hmx_cfg->mx_fp_rate == 2 &&
                                group_size <= parallel_group_size / 2) {
                                input_ch_stop_group = input_ch_start_group +
                                    hmx_cfg->mx_fp_rate * input_ch_stride;
                            } else if (hmx_cfg->mx_fp_rate == 8 &&
                                       group_size > 4) {
                                input_ch_stop_group = input_ch_start_group +
                                    hmx_cfg->mx_fp_rate * input_ch_stride;
                            } else if (hmx_cfg->mx_fp_rate == 8 &&
                                       group_size <= 4) {
                                input_ch_stop_group =
                                    (group_idx << format_offset) * group_size +
                                    MIN(group_size << format_offset,
                                        input_ch_end);
                            }
                            if (group_size < 4) {
                                input_ch_stop_group =
                                    (group_idx << format_offset) * group_size +
                                    MIN(group_size << format_offset,
                                        input_ch_end);
                            }

                            int out_start = group_idx * group_size;
                            int out_end = out_start + group_size;
                            if (group_size <= parallel_group_size / 2) {
                                out_start =
                                    (group_idx /
                                     (parallel_group_size / group_size)) *
                                    parallel_group_size;
                                out_end = out_start + parallel_group_size;
                            }
                            out_start = MAX(out_start, 0);
                            out_end = MIN(out_end, (int)hmx_cfg->mx_fp_cols);

                            for (int input_ch_idx2 = input_ch_start_group;
                                 input_ch_idx2 < input_ch_stop_group;
                                 input_ch_idx2 += input_ch_stride) {
                                int input_channel_raw =
                                    input_ch_idx2 >> format_offset;
                                int vec_idx = wgt_stream_idx / cpv;

                                /*
                                 * See this function's doc comment:
                                 * valid = this weight vector is within
                                 * the loaded range; valid_fp8_batch =
                                 * the vector at the START of this
                                 * rate-8 batch was in range.
                                 */
                                if ((input_channel_raw &
                                     (hmx_cfg->mx_fp_rate - 1)) == 0) {
                                    fp8_batch_start_vec = vec_idx;
                                }
                                int valid = (vec_idx <= max_fill_vec);
                                int valid_fp8_batch =
                                    (fp8_batch_start_vec <= max_fill_vec);
                                int rel = input_channel_raw -
                                          group_idx * group_size;
                                bool outside = group_size > 4 &&
                                    (rel < ch_first || rel >= ch_limit);
                                /*
                                 * From v75 the channels outside the range
                                 * still do a MAC, of zero, which counts
                                 * towards the limit.  A batch that reaches
                                 * the limit has to run to its last lane,
                                 * which is where it is reduced.
                                 */
                                bool does_mac = !outside ||
                                    hmx_cfg->mx_fp_ch_outside_macs;
                                bool spent = does_mac &&
                                    mac_channels >= HMX_FP_MAX_CHANNELS;
                                mac_channels += does_mac;
                                int force_zero_wgt = outside || spent ||
                                    vec_idx > max_valid_vec;
                                /*
                                 * Past the weight range, v75 and later go on
                                 * multiplying by zero to the end of a batch
                                 * which started inside it.  v73 goes by
                                 * blocks of 4 weight positions, and then
                                 * the lanes take no part.
                                 */
                                bool past = false;
                                if (!valid) {
                                    if (hmx_cfg->mx_fp_ch_outside_macs) {
                                        if (!valid_fp8_batch) {
                                            goto fp_wgt_advance;
                                        }
                                    } else {
                                        int block = wgt_stream_idx &
                                            ~(hmx_cfg->mx_fp_sum_lanes - 1);

                                        past = block / cpv > max_fill_vec;
                                    }
                                    force_zero_wgt = 1;
                                }

                                int ch_addr = input_ch_idx2;

                                if (!force_zero_wgt &&
                                    vec_idx != prev_vec_idx) {
                                    hmx_preload_weight_vec(
                                        hmx_cfg, env, wei_base, vec_idx,
                                        wei_words, &undo, ra);
                                    prev_vec_idx = vec_idx;
                                }

                                uint16_t wei_raw[HMX_OUTPUT_CHANNELS];
                                if (force_zero_wgt) {
                                    memset(wei_raw, 0, sizeof(wei_raw));
                                } else {
                                    int sub_idx = wgt_stream_idx % cpv;
                                    hmx_fp_extract_weights_xfp(
                                        wei_words, sub_idx, wei_type,
                                        wei_negate, wei_raw);
                                }

                                hmx_fp_spatial_mac_xfp(
                                    hmx_cfg, hmx, wei_raw, act_fp,
                                    y_count, x_count,
                                    intra_y_array, intra_x_array,
                                    y_tap, x_tap,
                                    tile_x_mask, tile_y_mask,
                                    ch_addr, drop, deep,
                                    current_acc, format_mask,
                                    group_idx, group_size,
                                    out_start, out_end,
                                    mac_usr, input_channel_raw,
                                    force_zero_wgt,
                                    past || spent || (outside &&
                                    !hmx_cfg->mx_fp_ch_outside_macs),
                                    hmx->is_bf16);

fp_wgt_advance:
                                if (!outside) {
                                    wgt_stream_idx++;
                                }
                            }
                        }
                    }
                }
                if (deep) {
                    current_acc = (current_acc ^ 1) & 1;
                }
            }
        }
    }
}

/*
 * M8_mxmem_wei_{hf,f8} dispatcher: dispatch by CPU revision
 * (hmx_config.c's hmx_fp_uses_xfp). Before v73,
 * hmx_matmul_fp_fixed(); then the bit-exact XFP path,
 * hmx_matmul_fp_xfp().
 */
void HELPER(hmx_matmul_fp)(CPUHexagonState *env, uint32_t rs, uint32_t rt,
                           uint32_t params)
{
    const HmxConfig *hmx_cfg = hmx_cfg_from_env(env);
    uintptr_t ra = GETPC();

    hmx_check_wei(env, rs, rt, params, ra);
    if (params & HMX_WEI_NO_ACT) {
        hmx_wei_without_act(env, rs, ra);
        return;
    }
    if ((int32_t)rt < 0) {
        return;
    }

    if (hmx_cfg->hmx_fp_uses_xfp) {
        hmx_matmul_fp_xfp(env, rs, rt, params, ra);
    } else {
        hmx_matmul_fp_fixed(env, rs, rt, params, ra);
    }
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

static void hmx_fp_convert_hf(CPUHexagonState *env, HmxState *hmx,
                              int relu, int bias_sel, int maxnorm,
                              int is_bf16_out, int fb_dst, int fb_limit,
                              int fp_rnd);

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
    } else if (hmx->cvt_acc_clear_pending == HMX_ACC_CLEAR_FP) {
        /*
         * The pre-v73 fixed-point zero is a plain memset; the XFP path needs
         * hmx_fp_acc_zero()'s canonical zero, since all-zero bits are not
         * XFP's true-zero encoding.
         */
        if (hmx_cfg_from_env(env)->hmx_fp_uses_xfp) {
            hmx_fp_acc_zero(&hmx->acc[set].fp_primary);
        } else {
            memset(&hmx->acc[set].fp_primary, 0, sizeof(HmxAccFp));
        }
        hmx->current_fp_acc_set = set ^ 1;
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
 *
 * M8_mxcvt{l,r}_sat[_pos]_hf[_r] convert the FP accumulator instead,
 * as cvt.hf does with Rs naming bias set 0, no maxnorm and no feedback;
 * :pos is the ReLU.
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
             fmt == HMX_CVT_FMT_UH || fmt == HMX_CVT_FMT_UH2X2 ||
             fmt == HMX_CVT_FMT_HF);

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
    if (fmt == HMX_CVT_FMT_HF) {
        /* An FP16 element is not split: bit 0 of the offset is ignored. */
        x_offset &= ~1u;
        y_offset &= ~1u;
    }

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

    if (fmt == HMX_CVT_FMT_HF) {
        hmx_fp_convert_hf(env, hmx, relu, bias_set, /* maxnorm */ 0,
                          /* is_bf16_out */ 0, /* fb_dst */ 0,
                          /* fb_limit */ 0, /* fp_rnd */ 0);
        /* One byte per cell, like UB: the store below serves both. */
        *cvt = hmx->cvt_future_fxp;
    } else if (fmt == HMX_CVT_FMT_UH) {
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
        if (fmt == HMX_CVT_FMT_HF) {
            hmx->cvt_acc_clear_pending = HMX_ACC_CLEAR_FP;
            hmx->cvt_acc_clear_set = hmx->current_fp_acc_set;
            hmx_flush_acc_clear(env, hmx);
        } else {
            for (int s = s_start; s < s_end; s++) {
                memset(&acc->data[s], 0, sizeof(acc->data[s]));
                memset(&acc->high[s], 0, sizeof(acc->high[s]));
            }
            hmx->current_acc_set ^= 1;
        }
    }
}


/*
 * Fix up an FP16 result whose exponent field is all-ones (Inf or NaN)
 * per the USR overflow/NaN-propagation mode bits.
 */
static uint16_t hmx_fp16_fixup(uint16_t fp16, int inf_prop,
                                int nan_prop, int maxnorm)
{
    uint16_t sign = fp16 & 0x8000;
    int is_nan = ((fp16 & 0x7C00) == 0x7C00) && (fp16 & 0x03FF);

    if ((fp16 & 0x7C00) != 0x7C00) {
        return fp16;            /* Finite: no fixup */
    }

    if (is_nan) {
        if (!inf_prop) {
            return 0xFBFF;      /* Mode 0: -max_finite */
        }
        if (!maxnorm) {
            return 0xFFFF;      /* Mode 1: canonical NaN */
        }
        if (nan_prop) {
            return 0xFBFF;      /* Mode 3: -max_finite */
        }
        return 0xF7FF;          /* Mode 2: -max(emax-1) */
    }

    /* Inf (or overflow that became Inf) */
    if (!inf_prop) {
        return sign | 0x7BFF;   /* Mode 0: +/-max_finite */
    }
    if (!maxnorm) {
        return fp16;            /* Mode 1: +/-Inf */
    }
    return sign | 0x77FF;       /* Mode 2/3: +/-max(emax-1) */
}

/*
 * Fix up a BF16 result whose exponent field is all-ones (Inf or NaN)
 * per the USR overflow/NaN-propagation mode bits -- same structure as
 * hmx_fp16_fixup(), BF16 encoding widths.
 */
static uint16_t hmx_bf16_fixup(uint16_t bf16, int inf_prop,
                                int nan_prop, int maxnorm)
{
    uint16_t sign = bf16 & HMX_BF16_SIGN_MASK;
    int is_nan = ((bf16 & HMX_BF16_EXP_MASK) == HMX_BF16_EXP_MASK) &&
        (bf16 & HMX_BF16_FRAC_MASK);

    if ((bf16 & HMX_BF16_EXP_MASK) != HMX_BF16_EXP_MASK) {
        return bf16;            /* Finite: no fixup */
    }

    if (is_nan) {
        if (!inf_prop) {
            return HMX_BF16_NEG_MAX_FINITE;
        }
        if (!maxnorm) {
            return HMX_BF16_CANONICAL_NAN;
        }
        if (nan_prop) {
            return HMX_BF16_NEG_MAX_FINITE;
        }
        return HMX_BF16_NEG_MAX_EMAX_MINUS_1;
    }

    /* Inf (or overflow that became Inf) */
    if (!inf_prop) {
        return sign | HMX_BF16_MAX_FINITE;
    }
    if (!maxnorm) {
        return bf16;            /* Mode 1: +/-Inf */
    }
    return sign | HMX_BF16_MAX_EMAX_MINUS_1;
}

/*
 * Split a 20-bit FP convert result (fp16 << 4) into the same lo/hi
 * cvt_future_fxp cells the FXP UH 2x1 convert uses (hmx_cvt_out_lo()/
 * hmx_cvt_out_hi()): byte at fp_s*2 = FP16 low byte, byte at
 * fp_s*2+1 = FP16 high byte. This lets the existing, unmodified
 * gen_hmx_cvt_store() serve as the FP convert's store path too --
 * see hmx_fp_convert_fixed() below.
 */
static inline void hmx_fp_split_to_fxp(HmxCvtStateFxp *buf, int fp_s, int o,
                                       uint32_t result20)
{
    buf->data[fp_s * 2][o] = hmx_cvt_out_lo(result20);
    buf->data[fp_s * 2 + 1][o] = hmx_cvt_out_hi(result20);
}

/*
 * Recombine the split lo/hi cvt_future_fxp halves a prior convert pass
 * wrote (hmx_fp_split_to_fxp()) back into one 20-bit value, inverting
 * hmx_cvt_out_lo()/hmx_cvt_out_hi()'s split.
 */
static inline uint32_t hmx_cvt_combine_feedback(uint16_t hi, uint16_t lo)
{
    return ((uint32_t)(hi & 0xFF0) << 8) | ((uint32_t)lo & 0xFFF);
}

/*
 * Set up the deferred cvt_fxp pipeline aging for a convert that fills
 * the shared buffer (FP16/BF16 output, aliased in via
 * hmx_fp_split_to_fxp()). fb_dst==0 starts a new cycle that ages on
 * commit; a feedback pass (fb_dst!=0) at the same PC in the same
 * packet suppresses that aging instead of starting a new one --
 * mirrors hmx_fxp_convert()'s identical inline logic, factored out
 * here since both the HF and F8 convert dispatch need it.
 */
static void hmx_cvt_pipeline_begin(HmxState *hmx, int fb_dst, uint32_t cur_pc)
{
    if (fb_dst == 0) {
        hmx_flush_cvt_fxp(hmx);
        hmx->cvt_fxp_pending = 1;
        hmx->cvt_fxp_pending_age = 1;
        hmx->cvt_fxp_pending_pc = cur_pc;
    } else if (hmx->cvt_fxp_pending && cur_pc == hmx->cvt_fxp_pending_pc) {
        hmx->cvt_fxp_pending_age = 0;
    } else {
        hmx_flush_cvt_fxp(hmx);
        hmx->cvt_fxp_pending = 1;
        hmx->cvt_fxp_pending_age = 0;
        hmx->cvt_fxp_pending_pc = cur_pc;
    }
}

/*
 * The FP accumulator convert before v73, which only the legacy
 * convert-and-store instructions reach.  FP16 output is written into the
 * shared cvt_future_fxp pipeline via hmx_fp_split_to_fxp().
 */
static void hmx_fp_convert_fixed(CPUHexagonState *env, HmxState *hmx,
                                 int acc_set, int relu)
{
    HmxAccFp *acc_fp = &hmx->acc[acc_set & 1].fp_primary;
    const HmxConfig *hmx_cfg = hmx_cfg_from_env(env);

    for (int o = 0; o < (int)hmx_cfg->mx_fp_cols; o++) {
        uint32_t bias = hmx->bias_raw[0][o];

        for (int s = 0; s < HMX_SPATIAL_DIM_FP; s++) {
            hmx_fp_fix_check(&acc_fp->ovf[s][o], &acc_fp->carry[s][o]);
            uint16_t result = hmx_fp_fix_convert(acc_fp->data[s][o],
                                                 acc_fp->ovf[s][o], bias);

            if (relu && (result & 0x8000)) {
                result = 0;
            }
            hmx_fp_split_to_fxp(&hmx->cvt_future_fxp, s, o,
                                (uint32_t)result << 4);
        }
    }
}

/*
 * XFP FP convert path (v73 and later, hmx_cfg->hmx_fp_uses_xfp). Earlier
 * versions call hmx_fp_convert_fixed() instead.
 */

/*
 * Per-(bias_sel, o) state hoisted out of hmx_fp_convert_xfp()'s per-`s`
 * loop below -- the acc_bias/scale/out_bias decode depends on bias_reg
 * alone, with no dependency on the per-spatial-row accumulator or
 * convert feedback. hmx_fp_convert_xfp() calls hmx_cvt_col_apply()
 * once per (o, s) with the same bias_reg for all 32 values of s (bias_reg
 * comes from hmx->bias_raw[bias_sel][o], indexed by o only), so decoding
 * acc_bias/scale/out_bias from their raw bit patterns is redundantly
 * repeated up to 32x per o for no reason.
 *
 * Split at exactly the acc/cvt_feedback dependency boundary:
 *
 *   - acc_bias's decode never depends on acc/cvt_feedback/shape --
 *     always hoistable.
 *   - out_bias's pre-feedback-clamp decode never depends on
 *     acc/shape/negate either -- always hoistable; only the optional
 *     feedback clamp (rs.fb_dst == FB_OUTBIAS) stays per-s
 *     (cvt_feedback varies by s).
 *   - scale's decode XORs in scale_negate = (bias.negate ^ abs_negate)
 *     << 19, and abs_negate is 0 UNLESS bias.shape == 3 (the "abs"
 *     shape), in which case it is the per-s acc_normalized.status.
 *     negative. Hoistable iff bias.shape != 3; when it is 3, scale is
 *     fully recomputed every s in hmx_cvt_col_apply() below.
 *   - The bits_frac--/sig>>=1/bits_exp++ postprocessing on scale is left
 *     per-s uniformly (three cheap ops) rather than special-cased on
 *     fb_dst, to keep the split simple -- only the decode itself (a real
 *     hexagon_xfp_from_fp() call) is hoisted.
 *   - The accumulator shape/clip step is reproduced here via the
 *     public hexagon_xfp_cmp()/hexagon_xfp_zero() -- always
 *     acc-dependent (shape 1/2 clip the per-s accumulator), no hoist
 *     attempted.
 */
typedef struct HmxCvtColState {
    HexagonXfp acc_bias;
    HexagonXfp out_bias_base;
    HexagonXfp scale_pre;      /* valid only if scale_ready */
    uint32_t scale_negate;     /* valid only if scale_ready */
    int scale_ready;           /* false iff bias.shape == 3 */
    HexagonXfpBias bias;
    HexagonXfpUsr usr, usr_internal;
    HexagonXfpCvtRs rs;
    uint32_t fp_frac, fp_exp, int_out, frac_out, exp_out;
    int is_f8;
} HmxCvtColState;

static void hmx_cvt_col_setup(const HmxConfig *hmx_cfg, int is_f8,
                               HexagonXfpUsr usr, HexagonXfpBias bias,
                               HexagonXfpCvtRs rs, uint32_t fp_frac,
                               uint32_t fp_exp, HmxCvtColState *st)
{
    const uint32_t exp_out = hmx_cfg->xfp_cvt_exp;
    const uint32_t frac_out = hmx_cfg->xfp_cvt_frac;
    const uint32_t int_out = hmx_cfg->xfp_cvt_int;
    const uint32_t input_norm = 0;

    st->bias = bias;
    st->usr = usr;
    st->usr_internal = usr;
    st->usr_internal.inf_nan_enable = 1;
    st->usr_internal.nan_propagate = 1;
    st->rs = rs;
    st->fp_frac = fp_frac;
    st->fp_exp = fp_exp;
    st->int_out = int_out;
    st->frac_out = frac_out;
    st->exp_out = exp_out;
    st->is_f8 = is_f8;

    uint32_t val_ab = ((uint32_t)bias.acc_bias << 5) |
                       (uint32_t)bias.acc_bias_extra;
    st->acc_bias = hexagon_xfp_from_fp(hmx_cfg, usr, val_ab, fp_frac + 5,
                                        fp_exp, int_out,
                                        hmx_cfg->mx_fp_acc_frac,
                                        hmx_cfg->mx_fp_acc_exp, input_norm);

    uint32_t val_ob = ((uint32_t)bias.out_bias << 4) |
                        (uint32_t)bias.out_bias_extra;
    st->out_bias_base = hexagon_xfp_from_fp(hmx_cfg, usr, val_ob, fp_frac + 4,
                                             fp_exp, int_out, frac_out,
                                             exp_out, input_norm);

    st->scale_ready = (bias.shape != 3);
    if (st->scale_ready) {
        st->scale_negate = ((uint32_t)bias.negate) << 19;
        uint32_t val_sc = (((uint32_t)bias.scale << 4) |
                           (uint32_t)bias.scale_extra) ^ st->scale_negate;
        st->scale_pre = hexagon_xfp_from_fp(hmx_cfg, usr, val_sc, fp_frac + 4,
                                            fp_exp, int_out, frac_out + 1,
                                            exp_out, input_norm);
    }
}

static uint32_t hmx_cvt_col_apply(const HmxConfig *hmx_cfg,
                                   const HmxCvtColState *st,
                                   HexagonXfp acc, uint32_t cvt_feedback)
{
    HexagonXfpBias bias = st->bias;
    HexagonXfpUsr usr = st->usr;
    HexagonXfpUsr usr_internal = st->usr_internal;
    HexagonXfpCvtRs rs = st->rs;
    uint32_t fp_frac = st->fp_frac, fp_exp = st->fp_exp;
    uint32_t int_out = st->int_out, frac_out = st->frac_out,
             exp_out = st->exp_out;
    const uint32_t input_norm = 0;

    HexagonXfp acc_biased = hexagon_xfp_add(hmx_cfg, usr_internal, acc,
                                             st->acc_bias);
    HexagonXfp acc_normalized = hexagon_xfp_cvt_normalize(
        hmx_cfg, usr_internal, acc_biased, int_out, frac_out, exp_out);

    HexagonXfp scale;
    uint32_t abs_negate, scale_negate;
    if (st->scale_ready) {
        abs_negate = 0;
        scale_negate = st->scale_negate;
        scale = st->scale_pre;
    } else {
        abs_negate = acc_normalized.status.negative;
        scale_negate = (bias.negate ^ abs_negate) << 19;
        uint32_t val_sc = (((uint32_t)bias.scale << 4) |
                           (uint32_t)bias.scale_extra) ^ scale_negate;
        scale = hexagon_xfp_from_fp(hmx_cfg, usr, val_sc, fp_frac + 4, fp_exp,
                                    int_out, frac_out + 1, exp_out,
                                    input_norm);
    }

    if (rs.fb_dst == HEXAGON_XFP_FB_SCALE) {
        uint32_t fb = cvt_feedback ^ scale_negate;
        HexagonXfp feedback = hexagon_xfp_from_fp(
            hmx_cfg, usr, fb, fp_frac + 4, fp_exp, int_out, frac_out + 1,
            exp_out, input_norm);
        scale = hexagon_xfp_cmp(hmx_cfg, usr, scale, feedback,
                                 rs.fb_limit ^ (bias.negate ^ abs_negate));
    }

    scale.bits_frac--;
    scale.sig >>= 1;

    HexagonXfp acc_shaped = acc_normalized;
    if (bias.shape == 1 || bias.shape == 2) {
        HexagonXfp zero;
        hexagon_xfp_zero(hmx_cfg, &zero);
        acc_shaped = hexagon_xfp_cmp(hmx_cfg, usr, acc_normalized, zero,
                                      bias.shape == 1 ? HEXAGON_XFP_MIN
                                                       : HEXAGON_XFP_MAX);
    }

    scale.bits_exp++;
    HexagonXfp acc_scaled = hexagon_xfp_mult(hmx_cfg, usr_internal, acc_shaped,
                                              scale, scale.bits_exp);
    acc_scaled.bits_exp = scale.bits_exp;

    HexagonXfp out_bias = st->out_bias_base;
    if (rs.fb_dst == HEXAGON_XFP_FB_OUTBIAS) {
        HexagonXfp feedback = hexagon_xfp_from_fp(
            hmx_cfg, usr, cvt_feedback, fp_frac + 4, fp_exp, int_out, frac_out,
            exp_out, input_norm);
        out_bias = hexagon_xfp_cmp(hmx_cfg, usr, out_bias, feedback,
                                   rs.fb_limit);
    }
    out_bias.sig <<= (acc_scaled.bits_frac - out_bias.bits_frac);

    HexagonXfp acc_final = hexagon_xfp_add(hmx_cfg, usr_internal, acc_scaled,
                                            out_bias);

    if (st->is_f8) {
        return hexagon_xfp_to_fp(hmx_cfg, 1, usr, acc_final, 3, 4, rs);
    } else {
        return hexagon_xfp_to_fp(hmx_cfg, 0, usr, acc_final,
                                  fp_frac + rs.fp_rnd * 4, fp_exp, rs);
    }
}

/*
 * M8_cvt_rs_{hf,f8}, XFP path -- the bit-exact counterpart of
 * hmx_fp_convert_fixed() above, dispatched instead of it when
 * hmx_cfg->hmx_fp_uses_xfp (see HELPER(hmx_cvt_rs)'s HF/F8 cases).
 * Reads the flat XFP accumulator (HmxAccFp.xfp_data, populated by
 * hmx_matmul_fp_xfp()) rather than the fixed-point `data` field.
 *
 * fb_dst/fb_limit implement the relaxed-precision convert feedback: a
 * first convert at some PC with fb_dst==0 writes its result into
 * cvt_future_fxp as usual; a second convert at the *same* PC (a
 * hardware-loop idiom) with fb_dst!=0 recombines those split cells
 * (hmx_cvt_combine_feedback()) and clamps either the scale or the
 * out_bias field against the recovered value (fb_limit selects
 * max-clamp vs min-clamp) before applying it. cvt_future_fxp is a
 * persistent scratch buffer -- hmx_flush_cvt_fxp() only ever copies
 * out of it, never clears it -- so the first pass's cells are still
 * there for the second pass to read even though a packet-boundary
 * HELPER(hmx_commit_packet) flush runs in between on real compiled
 * code.
 */
static void hmx_fp_convert_xfp(CPUHexagonState *env, HmxState *hmx,
                            int acc_set, int is_f8,
                            int relu, int bias_sel, int maxnorm,
                            int fp8_odd_sel, int is_bf16_out,
                            int fb_dst, int fb_limit, int fp_rnd)
{
    /* See HmxState.cvt_future_fp. */
    HmxCvtStateFxp *work = hmx_cpu_version(env) >= HEX_VER_V75
        ? &env->hmx_state->cvt_future_fp : &env->hmx_state->cvt_future_fxp;
    HmxAccFp *acc_fp = &hmx->acc[acc_set].fp_primary;
    HmxCvtStateFp *cvt = &hmx->cvt_fp[0];
    const HmxConfig *hmx_cfg = hmx_cfg_from_env(env);

    /*
     * Final-output USR (the convert internally overrides inf/nan for the
     * bias/scale/add arithmetic; hmx_cvt_col_setup/apply() handle that).
     */
    HexagonXfpUsr usr = {
        .inf_nan_enable = GET_USR_FIELD(USR_FPCOPROC_INFNAN),
        .nan_propagate = GET_USR_FIELD(USR_FPCOPROC_NANPROP),
    };

    /*
     * rs.relu is the instruction's bit, which is clear to clip negative
     * results, whereas `relu` here is set to clip them.  The other fields
     * are passed on as they are.
     */
    HexagonXfpCvtRs rs = {
        .relu = !relu,
        .fp_rnd = fp_rnd,
        .fp_maxnorm = maxnorm,
        .fb_dst = fb_dst,
        .fb_limit = fb_limit,
        .is_bf16 = is_bf16_out,
    };

    /* Mirrors hmx_cvt_col_setup()'s mantissa_bits/exp_bits mapping. */
    const uint32_t fp_frac = is_bf16_out ? 7 : 10;
    const uint32_t fp_exp = is_bf16_out ? 8 : 5;

    for (int o = 0; o < (int)hmx_cfg->mx_fp_cols; o++) {
        uint64_t raw = hmx->bias_raw[bias_sel][o];

        HexagonXfpBias bias = {
            .scale = raw & 0xFFFF,
            .out_bias = (raw >> 16) & 0xFFFF,
            .scale_extra = (raw >> 32) & 0xF,
            .out_bias_extra = (raw >> 36) & 0xF,
            .shape = (raw >> 40) & 0x3,
            .negate = (raw >> 42) & 0x1,
            .acc_bias_extra = (raw >> 43) & 0x1F,
            .acc_bias = (raw >> 48) & 0xFFFF,
        };

        HmxCvtColState cvt_st;
        hmx_cvt_col_setup(hmx_cfg, is_f8, usr, bias, rs, fp_frac, fp_exp,
                          &cvt_st);

        for (int s = 0; s < HMX_SPATIAL_DIM_FP; s++) {
            /*
             * acc->xfp_data is flat-typed (HmxXfp) for the MAC path's
             * benefit; widen it to HexagonXfp here, once per cell.
             */
            HexagonXfp acc = hmx_xfp_to_xfp(acc_fp->xfp_data[s][o],
                                             8, 22, 9);

            /*
             * Recombine the 20-bit convert feedback from the split low/high
             * cells written by a previous convert pass (reference
             * convert feedback combine).
             */
            uint32_t cvt_feedback = 0;
            if (fb_dst != 0) {
                uint16_t lo = work->data[s * 2][o];
                uint16_t hi = work->data[s * 2 + 1][o];
                cvt_feedback = hmx_cvt_combine_feedback(hi, lo);
            }

            uint32_t result = hmx_cvt_col_apply(hmx_cfg, &cvt_st, acc,
                                                cvt_feedback);

            if (is_f8) {
                /*
                 * cvt_fp holds packed raw F8 bytes.  Store the raw 8-bit
                 * result in the selected half, preserving the other.
                 */
                uint8_t f8 = (uint8_t)(result & 0xFF);
                uint16_t prev = cvt->data[s][o];
                if (fp8_odd_sel) {
                    cvt->data[s][o] = (prev & 0x00FF) | ((uint16_t)f8 << 8);
                } else {
                    cvt->data[s][o] = (prev & 0xFF00) | (uint16_t)f8;
                }
                /*
                 * The convert-future half, which the F8 store and the
                 * feedback read, holds the result <<4 so that >>4 recovers
                 * the byte; the un-selected half is preserved.
                 */
                uint16_t result16 = (uint16_t)((result & 0xFF) << 4);
                if (fp8_odd_sel) {
                    work->data[s * 2 + 1][o] = result16;
                } else {
                    work->data[s * 2][o] = result16;
                }
            } else {
                /* Top 16-bit FP value for the legacy HF store path. */
                uint16_t fp = (uint16_t)((result >> 4) & 0xFFFF);
                fp = is_bf16_out
                    ? hmx_bf16_fixup(fp, usr.inf_nan_enable,
                                     usr.nan_propagate, maxnorm)
                    : hmx_fp16_fixup(fp, usr.inf_nan_enable,
                                     usr.nan_propagate, maxnorm);
                cvt->data[s][o] = fp;
                hmx_fp_split_to_fxp(work, s, o, result);
            }
        }
    }
    if (work != &hmx->cvt_future_fxp) {
        hmx->cvt_future_fxp = *work;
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
 * An FP convert without HMX floating point: it delivers zeros.  The converts
 * are the only way to see the FP accumulators, so nothing else about the FP
 * instructions needs to change.
 */
static void hmx_fp_convert_none(HmxState *hmx)
{
    memset(&hmx->cvt_fp[0], 0, sizeof(hmx->cvt_fp[0]));
    memset(&hmx->cvt_future_fxp, 0, sizeof(hmx->cvt_future_fxp));
    memset(&hmx->cvt_future_fp, 0, sizeof(hmx->cvt_future_fp));
}

/* Convert the FP accumulator to FP16/BF16 in cvt_future_fxp. */
static void hmx_fp_convert_hf(CPUHexagonState *env, HmxState *hmx,
                              int relu, int bias_sel, int maxnorm,
                              int is_bf16_out, int fb_dst, int fb_limit,
                              int fp_rnd)
{
    if (!hmx_cfg_from_env(env)->hmx_fp_en) {
        hmx_fp_convert_none(hmx);
    } else if (hmx_cfg_from_env(env)->hmx_fp_uses_xfp) {
        hmx_fp_convert_xfp(env, hmx, hmx->current_fp_acc_set,
                           /* is_f8 */ 0, relu, bias_sel, maxnorm,
                           /* fp8_odd_sel */ 0, is_bf16_out,
                           fb_dst, fb_limit, fp_rnd);
    } else {
        hmx_fp_convert_fixed(env, hmx, hmx->current_fp_acc_set, relu);
    }
}

/*
 * M8_cvt_rs_{ub,uh_2x1}[_sc0,_sc1] and uh_2x2 - trigger the deferred FXP
 * convert (acc -> cvt_future_fxp, see hmx_fxp_convert()/
 * hmx_fxp_convert_2x1()/hmx_fxp_convert_2x2()).  The converted data isn't
 * read back through a GPR, it's read back from memory by a later
 * gen_hmx_cvt_store() (M8_mxmem/M8_mxmem_deep/M8_mxmem_2x2).
 *
 * HF and F8 trigger the FP convert (see hmx_fp_convert_xfp(); cvt_rs
 * does not exist before v73).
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
    case HMX_CVT_RS_HF:
    {
        /*
         * Rs[6]: maxnorm, see hmx_fp16_fixup()/hmx_bf16_fixup(). Rs[7]:
         * is_bf16_out (BF16 output instead of FP16), gated the same
         * way as the matmul's BF16 select. Rs[8]: fp_rnd, the XFP
         * convert's output rounding bit (only meaningful on the XFP
         * path -- see hmx_fp_convert_xfp()'s doc comment). fb_dst/
         * fb_limit: relaxed-precision convert feedback, see
         * hmx_fp_convert_xfp()'s doc comment.
         */
        int maxnorm = (rs >> 6) & 1;
        int is_bf16_out = ((rs >> HMX_CVT_RS_BF16_BIT) & 1) &&
            hmx_cfg->hmx_bf16_en;
        hmx_cvt_pipeline_begin(hmx, fb_dst, cur_pc);
        hmx_fp_convert_hf(env, hmx, relu, bias_sel, maxnorm, is_bf16_out,
                          fb_dst, fb_limit, /* fp_rnd */ (rs >> 8) & 1);
        if (acc_clear) {
            hmx->cvt_acc_clear_pending = HMX_ACC_CLEAR_FP;
            hmx->cvt_acc_clear_set = hmx->current_fp_acc_set;
        }
        return;
    }
    case HMX_CVT_RS_F8:
    {
        /*
         * Rs[6]: maxnorm. Rs[8]: fp_rnd. Rs[11]: fp8_odd_sel (which
         * byte of each halfword this call writes).
         * fb_dst/fb_limit: relaxed-precision convert feedback.
         *
         * F8 is v81-only (tag_rev_info.c.inc) and v81 uses the
         * XFP path, so there is no other F8 convert (hmx_config.c
         * checks both against mx_fp8_en).
         *
         * The result goes into the same pipeline as the other converts,
         * which keeps the byte this call does not write.
         */
        int maxnorm = (rs >> 6) & 1;
        int fp8_odd_sel = (rs >> 11) & 1;
        int fp_rnd = (rs >> 8) & 1;
        g_assert(hmx_cfg->mx_fp8_en);
        hmx_cvt_pipeline_begin(hmx, fb_dst, cur_pc);
        hmx->cvt_fp[2] = hmx->cvt_fp[1];
        hmx->cvt_fp[1] = hmx->cvt_fp[0];
        hmx_fp_convert_xfp(env, hmx, hmx->current_fp_acc_set,
                           /* is_f8 */ 1, relu, bias_sel, maxnorm,
                           fp8_odd_sel, /* is_bf16_out */ 0,
                           fb_dst, fb_limit, fp_rnd);
        if (!hmx_cfg->hmx_fp_en) {
            hmx_fp_convert_none(hmx);
        }
        if (acc_clear) {
            hmx->cvt_acc_clear_pending = HMX_ACC_CLEAR_FP;
            hmx->cvt_acc_clear_set = hmx->current_fp_acc_set;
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
