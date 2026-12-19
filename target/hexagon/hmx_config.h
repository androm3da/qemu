/*
 * Copyright (c) Qualcomm Technologies, Inc. and/or its subsidiaries.
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#ifndef HEXAGON_HMX_CONFIG_H
#define HEXAGON_HMX_CONFIG_H

#include "cpu-qom.h"

/*
 * mx_group_conv: a channel start above the stop selects group convolution.
 */
typedef struct HmxConfig {
    bool hmx_present;
    uint32_t mx_rows;
    uint32_t mx_cols;
    bool mx_group_conv;
    /* The low nibble of a weight is signed, the high one takes the carry */
    bool hmx_bth;
    bool hmx_fxp_cvt_pre_v73;
} HmxConfig;

void hmx_init_config(HexagonCPU *cpu);

#endif /* HEXAGON_HMX_CONFIG_H */
