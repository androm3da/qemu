/*
 * Copyright (c) Qualcomm Technologies, Inc. and/or its subsidiaries.
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#ifndef HEXAGON_HMX_CONFIG_H
#define HEXAGON_HMX_CONFIG_H

#include "cpu-qom.h"

/*
 * mx_fp_sum_lanes: the products of a reduction group are added to the
 *     accumulator this many at a time, normalizing it each time.
 * mx_fp_lza_msb: the bit of that sum from which the leading zeros are
 *     anticipated.
 * mx_group_conv: a channel start above the stop selects group convolution.
 */
typedef struct HmxConfig {
    bool hmx_present;
    uint32_t mx_rows;
    uint32_t mx_cols;
    uint32_t mx_fp_rate;
    bool mx_group_conv;
    uint32_t mx_fp_acc_exp;
    uint32_t mx_fp_acc_frac;
    uint32_t mx_fp_acc_int;
    uint32_t mx_fp_acc_norm;
    uint32_t mx_fp_sum_lanes;
    uint32_t mx_fp_lza_msb;
    uint32_t xfp_inexact_enable;
    /* The low nibble of a weight is signed, the high one takes the carry */
    bool hmx_bth;
    bool hmx_fxp_cvt_pre_v73;
} HmxConfig;

void hmx_init_config(HexagonCPU *cpu);

#endif /* HEXAGON_HMX_CONFIG_H */
