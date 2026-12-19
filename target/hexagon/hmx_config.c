/*
 * Copyright (c) Qualcomm Technologies, Inc. and/or its subsidiaries.
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "cpu.h"
#include "hmx_config.h"
#include "hmx_state.h"

void hmx_init_config(HexagonCPU *cpu)
{
    HexagonVersion ver = cpu->cfg.hex_def->hex_version;
    HmxConfig *hmx_cfg = &cpu->hmx_cfg;

    hmx_cfg->hmx_present            = ver >= HEX_VER_V68;

    /* The dimensions are the same on every revision */
    hmx_cfg->mx_rows                = HMX_SPATIAL_DIM_FXP;
    hmx_cfg->mx_cols                = HMX_OUTPUT_CHANNELS;
    hmx_cfg->mx_group_conv          = ver >= HEX_VER_V73;
    /*
     * FP accumulator: a signed int8.frac22 significand plus an exponent.
     * With v75/v79's 7-bit exponent that is the 37-bit accumulator the
     * HMX PRM (80-N2040-62) describes; v81 widens the exponent (below).
     */
    hmx_cfg->mx_fp_rate             = 8;
    hmx_cfg->mx_fp_acc_exp          = 7;
    hmx_cfg->mx_fp_acc_frac         = 22;
    hmx_cfg->mx_fp_acc_int          = 8;
    hmx_cfg->mx_fp_acc_norm         = 3;
    hmx_cfg->mx_fp_sum_lanes        = ver >= HEX_VER_V75 ? 8 : 4;
    hmx_cfg->mx_fp_lza_msb          = ver >= HEX_VER_V75 ? 30 : 29;
    hmx_cfg->xfp_inexact_enable     = 1;
    /* The fixed-point convert is also simpler before v73. */
    hmx_cfg->hmx_fxp_cvt_pre_v73    = ver < HEX_VER_V73;

    g_assert(hmx_cfg->mx_rows != 0 && hmx_cfg->mx_rows <= HMX_SPATIAL_DIM_FXP);
    g_assert(hmx_cfg->mx_cols != 0 && hmx_cfg->mx_cols <= HMX_OUTPUT_CHANNELS);
    hmx_cfg->hmx_bth = cpu->cfg.hmx_bth;
}
