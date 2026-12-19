/*
 * Copyright (c) Qualcomm Technologies, Inc. and/or its subsidiaries.
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#ifndef HEXAGON_HMX_CONFIG_H
#define HEXAGON_HMX_CONFIG_H

#include "cpu-qom.h"

/*
 * mx_fp_rate: FP MAC reduction-group size.
 * mx_fp_sum_lanes: the products of a reduction group are added to the
 *     accumulator this many at a time, normalizing it each time.
 * mx_fp_lza_msb: the bit of that sum from which the leading zeros are
 *     anticipated.
 * mx_fp_ch_start_align: the input channel start of an FP matrix multiply is
 *     rounded down to a multiple of this.
 * mx_fp_ch_outside_macs: the lanes of a batch that are outside the channel
 *     range multiply their activations by zero, so an Inf or NaN there
 *     reaches the accumulator.  Otherwise they take no part.
 * mx_group_conv: a channel start above the stop selects group convolution.
 * mx_parallel_grps: the output columns are split into this many blocks, and
 *     an FP group convolution multiplies an input channel into one of them.
 * mx_fp_grp4_col8: in an FP group convolution with groups of 4 channels, one
 *     group has the weights of all 8 columns of its block and the other one
 *     has none, instead of each having 4 of the columns.
 * hmx_fp_uses_xfp: selects the bit-exact XFP accumulator model (v73 and
 *     later) over the fixed-point one (see hmx_state.h's HmxAccFp).
 */
typedef struct HmxConfig {
    bool hmx_present;
    uint32_t mx_rows;
    uint32_t mx_cols;
    uint32_t mx_fp_cols;
    uint32_t mx_parallel_grps;
    uint32_t mx_fp_rate;
    uint32_t mx_fp_ch_start_align;
    bool mx_fp_ch_outside_macs;
    bool mx_group_conv;
    bool mx_fp_grp4_col8;
    uint32_t mx_fp_acc_exp;
    uint32_t mx_fp_acc_frac;
    uint32_t mx_fp_acc_int;
    uint32_t mx_fp_acc_norm;
    uint32_t mx_fp_sum_lanes;
    uint32_t mx_fp_lza_msb;
    uint32_t xfp_cvt_int;
    uint32_t xfp_cvt_frac;
    uint32_t xfp_cvt_exp;
    uint32_t xfp_inexact_enable;
    bool mx_fp8_en;
    /* Without floating point, the FP converts deliver zeros. */
    bool hmx_fp_en;
    /* Without BF16, the bits of Rs that select it are ignored. */
    bool hmx_bf16_en;
    /* The low nibble of a weight is signed, the high one takes the carry */
    bool hmx_bth;
    bool hmx_fp_uses_xfp;
    bool hmx_fxp_cvt_pre_v73;
} HmxConfig;

void hmx_init_config(HexagonCPU *cpu);

#endif /* HEXAGON_HMX_CONFIG_H */
