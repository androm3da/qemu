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
    /* The fixed-point convert is also simpler before v73. */
    hmx_cfg->hmx_fxp_cvt_pre_v73    = ver < HEX_VER_V73;

    g_assert(hmx_cfg->mx_rows != 0 && hmx_cfg->mx_rows <= HMX_SPATIAL_DIM_FXP);
    g_assert(hmx_cfg->mx_cols != 0 && hmx_cfg->mx_cols <= HMX_OUTPUT_CHANNELS);
    hmx_cfg->hmx_bth = cpu->cfg.hmx_bth;
}
