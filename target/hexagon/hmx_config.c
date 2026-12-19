/*
 * Copyright (c) Qualcomm Technologies, Inc. and/or its subsidiaries.
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "cpu.h"
#include "decode.h"
#include "hmx_config.h"
#include "hmx_state.h"

void hmx_init_config(HexagonCPU *cpu)
{
    HexagonVersion ver = cpu->cfg.hex_def->hex_version;
    HmxConfig *hmx_cfg = &cpu->hmx_cfg;
    bool bf16;

    hmx_cfg->hmx_present            = ver >= HEX_VER_V68;

    /* The dimensions are the same on every revision */
    hmx_cfg->mx_rows                = HMX_SPATIAL_DIM_FXP;
    hmx_cfg->mx_cols                = HMX_OUTPUT_CHANNELS;
    hmx_cfg->mx_fp_cols             = HMX_OUTPUT_CHANNELS;
    hmx_cfg->mx_parallel_grps       = ver >= HEX_VER_V75 ? 2 : 4;
    hmx_cfg->mx_fp_rate             = 8;
    hmx_cfg->mx_fp_ch_start_align   = ver >= HEX_VER_V75 ? 8 : 4;
    hmx_cfg->mx_fp_ch_outside_macs  = ver >= HEX_VER_V75;
    hmx_cfg->mx_group_conv          = ver >= HEX_VER_V73;
    hmx_cfg->mx_fp_grp4_col8        = ver >= HEX_VER_V73 && ver < HEX_VER_V75;
    /*
     * FP accumulator: a signed int8.frac22 significand plus an exponent.
     * With v75/v79's 7-bit exponent that is the 37-bit accumulator the
     * HMX PRM (80-N2040-62) describes; v81 widens the exponent (below).
     */
    hmx_cfg->mx_fp_acc_exp          = 7;
    hmx_cfg->mx_fp_acc_frac         = 22;
    hmx_cfg->mx_fp_acc_int          = 8;
    hmx_cfg->mx_fp_acc_norm         = 3;
    hmx_cfg->mx_fp_sum_lanes        = ver >= HEX_VER_V75 ? 8 : 4;
    hmx_cfg->mx_fp_lza_msb          = ver >= HEX_VER_V75 ? 30 : 29;
    hmx_cfg->xfp_cvt_int            = 3;
    hmx_cfg->xfp_cvt_frac           = 13;
    hmx_cfg->xfp_cvt_exp            = 8;
    hmx_cfg->xfp_inexact_enable     = 1;
    hmx_cfg->mx_fp8_en              = false;
    /*
     * From v73 on, the bit-exact XFP MAC/convert path
     * (hmx_matmul_fp_xfp()/hmx_fp_convert_xfp()). Before that, the
     * fixed-point one.
     */
    hmx_cfg->hmx_fp_uses_xfp        = ver >= HEX_VER_V73;
    /* The fixed-point convert is also simpler before v73. */
    hmx_cfg->hmx_fxp_cvt_pre_v73    = ver < HEX_VER_V73;

    /*
     * BF16 needs the 8-bit exponent range of its inputs, so a core with it
     * has a 9-bit accumulator exponent (a 39-bit accumulator) and one without
     * it keeps the 7-bit one.  By default only v81 and later have BF16.
     */
    switch (cpu->cfg.hmx_bf16) {
    case ON_OFF_AUTO_ON:
        bf16 = true;
        break;
    case ON_OFF_AUTO_OFF:
        bf16 = false;
        break;
    default:
        bf16 = ver >= HEX_VER_V81;
        break;
    }
    bf16 = bf16 && hmx_cfg->hmx_fp_uses_xfp;
    if (bf16) {
        hmx_cfg->mx_fp_acc_exp      = 9;
    }
    if (ver >= HEX_VER_V81) {
        hmx_cfg->mx_fp8_en          = true;
    }

    /* A property of 0 keeps the default. */
    if (cpu->cfg.hmx_fp_rate) {
        hmx_cfg->mx_fp_rate = cpu->cfg.hmx_fp_rate;
    }
    if (cpu->cfg.hmx_fp_acc_int) {
        hmx_cfg->mx_fp_acc_int = cpu->cfg.hmx_fp_acc_int;
        hmx_cfg->mx_fp_lza_msb = hmx_cfg->mx_fp_acc_frac +
                                 cpu->cfg.hmx_fp_acc_int;
    }
    if (cpu->cfg.hmx_fp_acc_norm) {
        hmx_cfg->mx_fp_acc_norm = cpu->cfg.hmx_fp_acc_norm;
    }

    g_assert(hmx_cfg->mx_rows != 0 && hmx_cfg->mx_rows <= HMX_SPATIAL_DIM_FXP);
    g_assert(hmx_cfg->mx_cols != 0 && hmx_cfg->mx_cols <= HMX_OUTPUT_CHANNELS);
    g_assert(hmx_cfg->mx_fp_cols != 0 &&
             hmx_cfg->mx_fp_cols <= HMX_OUTPUT_CHANNELS);

    /*
     * The F8 convert helpers rely on mx_fp8_en, but it is
     * tag_rev_info.c.inc that makes the F8 convert instructions illegal
     * where FP8 conversion is absent, so the two must agree. Only the XFP
     * path implements F8 convert.  (F8 activations and weights are
     * available from v79 and work on both paths.)
     */
    g_assert(hmx_cfg->mx_fp8_en ==
             opcode_supported(M8_cvt_rs_f8, cpu->cfg.hex_def));
    /* The "hmx-fp" and "hmx-bf16" properties. */
    hmx_cfg->hmx_fp_en = cpu->cfg.hmx_fp;
    hmx_cfg->hmx_bf16_en = bf16;
    hmx_cfg->hmx_bth = cpu->cfg.hmx_bth;
    g_assert(!bf16 || hmx_cfg->mx_fp_acc_exp >= HMX_BF16_MIN_ACC_EXP);

    g_assert(!hmx_cfg->mx_fp8_en || hmx_cfg->hmx_fp_uses_xfp);
}
