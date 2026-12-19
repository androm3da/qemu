/*
 * TCG translation for Hexagon Matrix Extensions.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "cpu.h"
#include "tcg/tcg-op.h"
#include "tcg/tcg-op-gvec.h"
#include "exec/helper-gen.h"
#include "translate.h"
#include "genptr.h"

static TCGv_ptr gen_hmx_state(void)
{
    TCGv_ptr hmx = tcg_temp_new_ptr();

    tcg_gen_ld_ptr(hmx, tcg_env, offsetof(CPUHexagonState, hmx_state));
    return hmx;
}

/*
 * XFP cells have a 128-bit zero encoding. Seed a vector from the native
 * cell representation and repeat it across the array. The MAC scratch
 * uses a distinct encoding for a product that did not participate.
 */
static void gen_hmx_fill_xfp(TCGv_ptr hmx, int offset, int size,
                             HmxXfp value, TCGType type)
{
    TCGv_ptr p = tcg_temp_new_ptr(), seed = tcg_temp_new_ptr();
    TCGv_i32 n = tcg_temp_new_i32();
    TCGLabel *loop = gen_new_label();
    TCGv_vec pattern = tcg_temp_new_vec(type);
    int bytes = type == TCG_TYPE_V256 ? 32 : 16;
    uint64_t words[2];

    QEMU_BUILD_BUG_ON(sizeof(words) != sizeof(HmxXfp));
    assert(QEMU_IS_ALIGNED(size, 256));
    memcpy(words, &value, sizeof(words));
    tcg_gen_addi_ptr(seed, hmx, offset);
    for (int i = 0; i < bytes; i += sizeof(value)) {
        tcg_gen_st_i64(tcg_constant_i64(words[0]), seed, i);
        tcg_gen_st_i64(tcg_constant_i64(words[1]), seed, i + sizeof(words[0]));
    }
    tcg_gen_mov_ptr(p, seed);
    tcg_gen_movi_i32(n, size / 256);
    gen_set_label(loop);
    tcg_gen_ld_vec(pattern, seed, 0);
    for (int i = 0; i < 256; i += bytes) {
        tcg_gen_st_vec(pattern, p, i);
    }
    tcg_gen_addi_ptr(p, p, 256);
    tcg_gen_subi_i32(n, n, 1);
    tcg_gen_brcondi_i32(TCG_COND_NE, n, 0, loop);
}

void gen_hmx_clracc_hf(DisasContext *ctx)
{
    TCGType vec = tcg_op_supported(INDEX_op_ld_vec, TCG_TYPE_V256, 0) ?
                  TCG_TYPE_V256 : TCG_TYPE_V128;

    if (ctx->hex_def->hex_version < HEX_VER_V73 ||
        !tcg_op_supported(INDEX_op_ld_vec, vec, 0)) {
        gen_helper_hmx_clracc_hf(tcg_env);
        return;
    }

    TCGv_ptr hmx = gen_hmx_state();
    for (int i = 0; i < HMX_NUM_ACC_SETS; i++) {
        int base = offsetof(HmxState, acc) + i * sizeof(HmxAccSet);
        int len = sizeof_field(HmxAccFp, xfp_data);

        gen_hmx_fill_xfp(hmx, base + offsetof(HmxAccSet, fp_primary.xfp_data),
                         len, hmx_xfp_zero(), vec);
        gen_hmx_fill_xfp(hmx, base + offsetof(HmxAccSet, fp_secondary.xfp_data),
                         len, hmx_xfp_zero(), vec);
    }
    gen_hmx_fill_xfp(hmx, offsetof(HmxState, fp_mac_cache),
                     sizeof_field(HmxState, fp_mac_cache), hmx_xfp_no_part(),
                     vec);
}

/* Both fixed-point accumulators of a set consist of 32-bit lanes. */
void gen_hmx_accshl(void)
{
    TCGv_ptr hmx = gen_hmx_state();
    TCGv_ptr p = tcg_temp_new_ptr();
    TCGv_i32 n = tcg_temp_new_i32();
    TCGv_i32 set = tcg_temp_new_i32();
    TCGLabel *loop = gen_new_label();
    int chunk = tcg_op_supported(INDEX_op_ld_vec, TCG_TYPE_V256, 0) ? 128 : 64;

    QEMU_BUILD_BUG_ON(offsetof(HmxAccSet, fxp_secondary) !=
                      offsetof(HmxAccSet, fxp_primary) + sizeof(HmxAccFxp));
    QEMU_BUILD_BUG_ON(sizeof(HmxAccFxp) % 128 != 0);
    tcg_gen_ld_i32(set, hmx, offsetof(HmxState, current_acc_set));
    tcg_gen_muli_i32(set, set, sizeof(HmxAccSet));
    tcg_gen_ext_i32_ptr(p, set);
    tcg_gen_add_ptr(p, hmx, p);
    tcg_gen_addi_ptr(p, p, offsetof(HmxState, acc[0].fxp_primary));
    tcg_gen_movi_i32(n, 2 * sizeof(HmxAccFxp) / chunk);
    gen_set_label(loop);
    tcg_gen_gvec_shli_var(MO_32, p, 0, p, 0, 16, chunk, chunk);
    tcg_gen_addi_ptr(p, p, chunk);
    tcg_gen_subi_i32(n, n, 1);
    tcg_gen_brcondi_i32(TCG_COND_NE, n, 0, loop);
}

/*
 * mxmem2 splits a bias across two 128-byte vectors. Access the low and
 * high words of each channel in order and publish the entry after both
 * loads. mxmem zero-extends its single word.
 */
void gen_hmx_bias(DisasContext *ctx, TCGv_i32 rs, bool store, bool wide)
{
    TCGv_ptr hmx = gen_hmx_state();
    TCGv_ptr entry = tcg_temp_new_ptr();
    TCGv_i32 n = tcg_temp_new_i32();
    TCGv_i32 addr = tcg_temp_new_i32();
    TCGv_i32 high_addr = tcg_temp_new_i32();
    TCGv_i32 lo = tcg_temp_new_i32();
    TCGv_i32 hi = tcg_temp_new_i32();
    TCGv_i64 raw = tcg_temp_new_i64();
    TCGLabel *loop = gen_new_label();
    int bytes = HMX_OUTPUT_CHANNELS * HMX_OUTPUT_WORD_BYTES * (wide ? 2 : 1);

#ifndef CONFIG_USER_ONLY
    gen_helper_hmx_check_bias(tcg_env, rs, tcg_constant_i32(store));
#endif
    tcg_gen_andi_i32(addr, rs, -bytes);
    tcg_gen_addi_ptr(entry, hmx, offsetof(HmxState, bias_raw));
    if (ctx->hex_def->hex_version >= HEX_VER_V75) {
        TCGv_ptr offset = tcg_temp_new_ptr();

        tcg_gen_andi_i32(lo, rs, HMX_NUM_BIAS_SETS - 1);
        tcg_gen_muli_i32(lo, lo, sizeof_field(HmxState, bias_raw[0]));
        tcg_gen_ext_i32_ptr(offset, lo);
        tcg_gen_add_ptr(entry, entry, offset);
    }
    tcg_gen_movi_i32(n, HMX_OUTPUT_CHANNELS / 4);
    gen_set_label(loop);
    for (int i = 0; i < 4; i++) {
        if (wide) {
            tcg_gen_addi_i32(high_addr, addr, HMX_BIAS_HIGH_WORD_OFFSET);
        }
        if (store) {
            tcg_gen_ld_i64(raw, entry, i * sizeof(uint64_t));
            tcg_gen_extrl_i64_i32(lo, raw);
            tcg_gen_qemu_st_i32(lo, addr, ctx->mem_idx, MO_LEUL);
            if (wide) {
                tcg_gen_extrh_i64_i32(hi, raw);
                tcg_gen_qemu_st_i32(hi, high_addr, ctx->mem_idx, MO_LEUL);
            }
        } else {
            tcg_gen_qemu_ld_i32(lo, addr, ctx->mem_idx, MO_LEUL);
            if (wide) {
                tcg_gen_qemu_ld_i32(hi, high_addr, ctx->mem_idx, MO_LEUL);
                tcg_gen_concat_i32_i64(raw, lo, hi);
            } else {
                tcg_gen_extu_i32_i64(raw, lo);
            }
            tcg_gen_st_i64(raw, entry, i * sizeof(uint64_t));
        }
        tcg_gen_addi_i32(addr, addr, sizeof(uint32_t));
    }
    tcg_gen_addi_ptr(entry, entry, 4 * sizeof(uint64_t));
    tcg_gen_subi_i32(n, n, 1);
    tcg_gen_brcondi_i32(TCG_COND_NE, n, 0, loop);
}

/* The packed low and high sub-columns together form one 32-bit lane. */
#define HMX_UNSIGNED_LOW 0x100

static int hmx_weight_bits(int type)
{
    switch (type) {
    case HMX_WEI_B:
    case HMX_WEI_SM:
    case HMX_WEI_N_2X:
        return 8;
    case HMX_WEI_N:
        return 4;
    case HMX_WEI_C:
    case HMX_WEI_SC:
        return 2;
    default:
        return 1;
    }
}

static void gen_hmx_weight_i32(TCGv_i32 d, TCGv_i32 w, int32_t mode)
{
    int type = HMX_UNPACK_WEI_TYPE(mode);
    TCGv_i32 hi = tcg_temp_new_i32();
    TCGv_i32 tmp = tcg_temp_new_i32();

    tcg_gen_sextract_i32(d, w, 0, hmx_weight_bits(type));
    switch (type) {
    case HMX_WEI_SM:
        tcg_gen_sari_i32(tmp, d, 31);
        tcg_gen_andi_i32(tmp, tmp, 0x7f);
        tcg_gen_xor_i32(d, d, tmp);
        break;
    case HMX_WEI_SC:
        tcg_gen_setcondi_i32(TCG_COND_EQ, tmp, d, 0);
        tcg_gen_add_i32(d, d, tmp);
        tcg_gen_add_i32(d, d, tmp);
        break;
    case HMX_WEI_B1:
        tcg_gen_andi_i32(d, w, 1);
        return;
    case HMX_WEI_SB1:
        tcg_gen_add_i32(d, d, d);
        tcg_gen_addi_i32(d, d, 1);
        break;
    }
    if (!(mode & HMX_UNSIGNED_LOW) && type >= HMX_WEI_N &&
        type <= HMX_WEI_SB1) {
        return;
    }
    if (type == HMX_WEI_N_2X) {
        tcg_gen_sari_i32(hi, d, 4);
        tcg_gen_sextract_i32(d, d, 0, 4);
    } else {
        tcg_gen_addi_i32(hi, d, mode & HMX_UNSIGNED_LOW ? 0 : 8);
        tcg_gen_sari_i32(hi, hi, 4);
        tcg_gen_shli_i32(tmp, hi, 4);
        tcg_gen_sub_i32(d, d, tmp);
    }
    tcg_gen_shli_i32(hi, hi, 16);
    tcg_gen_add_i32(d, d, hi);
}

static void gen_hmx_weight_vec(unsigned vece, TCGv_vec d, TCGv_vec w,
                               int64_t mode)
{
    int type = HMX_UNPACK_WEI_TYPE(mode);
    int shift = 32 - hmx_weight_bits(type);
    TCGv_vec hi = tcg_temp_new_vec_matching(d);
    TCGv_vec tmp = tcg_temp_new_vec_matching(d);

    tcg_gen_shli_vec(vece, d, w, shift);
    tcg_gen_sari_vec(vece, d, d, shift);
    switch (type) {
    case HMX_WEI_SM:
        tcg_gen_sari_vec(vece, tmp, d, 31);
        tcg_gen_and_vec(vece, tmp, tmp,
                        tcg_constant_vec_matching(d, vece, 127));
        tcg_gen_xor_vec(vece, d, d, tmp);
        break;
    case HMX_WEI_SC:
        tcg_gen_cmp_vec(TCG_COND_EQ, vece, tmp, d,
                        tcg_constant_vec_matching(d, vece, 0));
        tcg_gen_sub_vec(vece, d, d, tmp);
        tcg_gen_sub_vec(vece, d, d, tmp);
        break;
    case HMX_WEI_B1:
        tcg_gen_and_vec(vece, d, w, tcg_constant_vec_matching(d, vece, 1));
        return;
    case HMX_WEI_SB1:
        tcg_gen_add_vec(vece, d, d, d);
        tcg_gen_add_vec(vece, d, d, tcg_constant_vec_matching(d, vece, 1));
        break;
    }
    if (!(mode & HMX_UNSIGNED_LOW) && type >= HMX_WEI_N &&
        type <= HMX_WEI_SB1) {
        return;
    }
    if (type == HMX_WEI_N_2X) {
        tcg_gen_sari_vec(vece, hi, d, 4);
        tcg_gen_shli_vec(vece, d, d, 28);
        tcg_gen_sari_vec(vece, d, d, 28);
    } else {
        tcg_gen_add_vec(vece, hi, d, tcg_constant_vec_matching(
                            d, vece, mode & HMX_UNSIGNED_LOW ? 0 : 8));
        tcg_gen_sari_vec(vece, hi, hi, 4);
        tcg_gen_shli_vec(vece, tmp, hi, 4);
        tcg_gen_sub_vec(vece, d, d, tmp);
    }
    tcg_gen_shli_vec(vece, hi, hi, 16);
    tcg_gen_add_vec(vece, d, d, hi);
}

/* Shift each word to its channel's field, then decode 32 output columns. */
static void gen_hmx_unpack(TCGv_ptr tile, TCGv_i32 channels, int type,
                           bool unsigned_low)
{
    static const TCGOpcode ops[] = {
        INDEX_op_shli_vec, INDEX_op_sari_vec, INDEX_op_add_vec,
        INDEX_op_sub_vec, INDEX_op_cmp_vec, 0
    };
    static const GVecGen2i unpack = {
        .fniv = gen_hmx_weight_vec, .fni4 = gen_hmx_weight_i32,
        .opt_opc = ops, .vece = MO_32,
    };
    TCGLabel *next_ch = gen_new_label();
    TCGLabel *next_col = gen_new_label();
    TCGv_ptr w = tcg_temp_new_ptr();
    TCGv_ptr field = tcg_temp_new_ptr();
    TCGv_i32 ch = tcg_temp_new_i32();
    TCGv_i32 col = tcg_temp_new_i32();
    TCGv_i32 shift = tcg_temp_new_i32();
    int bytes = 16;
    int mode = type | (unsigned_low ? HMX_UNSIGNED_LOW : 0);

    if (tcg_op_supported(INDEX_op_ld_vec, TCG_TYPE_V256, 0) &&
        tcg_can_emit_vecop_list(ops, TCG_TYPE_V256, MO_32)) {
        bytes = 32;
    }
    tcg_gen_addi_ptr(w, tile, offsetof(HmxFxpTile, weights));
    tcg_gen_addi_ptr(field, tile, offsetof(HmxFxpTile, shift));
    tcg_gen_movi_i32(ch, 0);
    gen_set_label(next_ch);
    tcg_gen_ld8u_i32(shift, field, 0);
    tcg_gen_movi_i32(col, 0);
    gen_set_label(next_col);
    tcg_gen_gvec_shrs_var(MO_32, w, 0, w, 0, shift, bytes, bytes);
    tcg_gen_gvec_2i_var(w, 0, w, 0, bytes, bytes, mode, &unpack);
    tcg_gen_addi_ptr(w, w, bytes);
    tcg_gen_addi_i32(col, col, bytes);
    tcg_gen_brcondi_i32(TCG_COND_LTU, col, sizeof_field(HmxFxpTile, weights[0]),
                        next_col);
    tcg_gen_addi_ptr(field, field, 1);
    tcg_gen_addi_i32(ch, ch, 1);
    tcg_gen_brcond_i32(TCG_COND_LTU, ch, channels, next_ch);
}

/* Four packed products fit before the signed low half carries into high. */
static const TCGOpcode hmx_mul_ops[] = {
    INDEX_op_mul_vec, INDEX_op_add_vec, 0
};

static void gen_hmx_acc_i32(TCGv_i32 d, TCGv_i32 sum, int32_t high_only)
{
    TCGv_i32 hi = tcg_temp_new_i32();

    tcg_gen_addi_i32(hi, sum, 0x8000);
    tcg_gen_sari_i32(hi, hi, 16);
    if (!high_only) {
        tcg_gen_ext16s_i32(sum, sum);
        tcg_gen_shli_i32(hi, hi, 4);
        tcg_gen_add_i32(hi, hi, sum);
    }
    tcg_gen_add_i32(d, d, hi);
}

static const TCGOpcode hmx_acc_ops[] = {
    INDEX_op_shli_vec, INDEX_op_sari_vec, INDEX_op_add_vec, 0
};

/* Recover the high and full dot products from a sum of packed products. */
static void gen_hmx_add_sum(TCGv_ptr acc, int o, TCGv_vec sum, bool low_only)
{
    TCGv_vec d = tcg_temp_new_vec_matching(sum);

    if (!low_only) {
        TCGv_vec hi = tcg_temp_new_vec_matching(sum);
        intptr_t h = offsetof(HmxAccFxp, high) + o;

        tcg_gen_add_vec(MO_32, hi, sum,
                        tcg_constant_vec_matching(sum, MO_32, 0x8000));
        tcg_gen_sari_vec(MO_32, hi, hi, 16);
        tcg_gen_ld_vec(d, acc, h);
        tcg_gen_add_vec(MO_32, d, d, hi);
        tcg_gen_st_vec(d, acc, h);
        tcg_gen_shli_vec(MO_32, hi, hi, 4);
        tcg_gen_shli_vec(MO_32, sum, sum, 16);
        tcg_gen_sari_vec(MO_32, sum, sum, 16);
        tcg_gen_add_vec(MO_32, sum, sum, hi);
    }
    tcg_gen_ld_vec(d, acc, o);
    tcg_gen_add_vec(MO_32, d, d, sum);
    tcg_gen_st_vec(d, acc, o);
}

/*
 * Keep the four broadcasts and partial dot products in host vector
 * registers while updating both accumulator planes.
 */
static void gen_hmx_dense(TCGv_ptr acc, TCGv_ptr weights, TCGv_ptr cache,
                          TCGv_i32 off, TCGv_i32 stride, TCGType type,
                          unsigned cols, bool low_only)
{
    int bytes = type == TCG_TYPE_V256 ? 32 : 16;
    TCGv_vec acts[4];
    TCGv_i32 idx = tcg_temp_new_i32();
    TCGv_i32 a = tcg_temp_new_i32();
    TCGv_ptr p = tcg_temp_new_ptr();

    tcg_gen_mov_i32(idx, off);
    for (int k = 0; k < 4; k++) {
        tcg_gen_andi_i32(a, idx, HMX_ACT_CACHE_SIZE - 1);
        tcg_gen_ext_i32_ptr(p, a);
        tcg_gen_add_ptr(p, cache, p);
        tcg_gen_ld8u_i32(a, p, 0);
        acts[k] = tcg_temp_new_vec(type);
        tcg_gen_dup_i32_vec(MO_32, acts[k], a);
        tcg_gen_add_i32(idx, idx, stride);
    }
    for (int o = 0; o < cols * sizeof(int32_t); o += bytes) {
        TCGv_vec sum = tcg_temp_new_vec(type);
        TCGv_vec w = tcg_temp_new_vec(type);

        for (int k = 0; k < 4; k++) {
            tcg_gen_ld_vec(w, weights,
                           k * sizeof_field(HmxFxpTile, weights[0]) + o);
            tcg_gen_mul_vec(MO_32, w, w, acts[k]);
            if (k == 0) {
                tcg_gen_mov_vec(sum, w);
            } else {
                tcg_gen_add_vec(MO_32, sum, sum, w);
            }
        }
        gen_hmx_add_sum(acc, o, sum, low_only);
    }
}

/*
 * In spatial-major layout, channel i and channel i+1 occupy corresponding
 * bytes of adjacent words. When each group consumes one or two channels,
 * load those bytes together and duplicate each pair's even and odd lanes.
 */
static void gen_hmx_small_sm(TCGv_ptr tile, TCGv_ptr cache, TCGv_ptr row,
                             bool pair, TCGType vec, bool low_only)
{
    TCGLabel *next = gen_new_label();
    TCGv_i32 off = tcg_temp_new_i32();
    TCGv_i32 shift = tcg_temp_new_i32();
    TCGv_i32 col = tcg_temp_new_i32();
    TCGv_ptr src = tcg_temp_new_ptr();
    TCGv_ptr acc = tcg_temp_new_ptr();
    TCGv_ptr w = tcg_temp_new_ptr();
    TCGv_vec a = tcg_temp_new_vec(vec);
    TCGv_vec even = tcg_temp_new_vec(vec);
    TCGv_vec odd = tcg_temp_new_vec(vec);
    TCGv_vec w0 = tcg_temp_new_vec(vec);
    TCGv_vec w1 = tcg_temp_new_vec(vec);
    TCGv_vec sum = tcg_temp_new_vec(vec);
    int bytes = vec == TCG_TYPE_V256 ? 32 : 16;

    tcg_gen_ld_i32(off, row, offsetof(HmxFxpRow, act_off));
    tcg_gen_andi_i32(shift, off, 3);
    if (HOST_BIG_ENDIAN) {
        tcg_gen_xori_i32(shift, shift, 3);
    }
    tcg_gen_shli_i32(shift, shift, 3);
    tcg_gen_andi_i32(off, off, HMX_ACT_CACHE_SIZE - 4);
    tcg_gen_ext_i32_ptr(src, off);
    tcg_gen_add_ptr(src, cache, src);
    tcg_gen_addi_ptr(w, tile, offsetof(HmxFxpTile, weights));
    tcg_gen_ld_ptr(acc, row, offsetof(HmxFxpRow, acc));
    tcg_gen_movi_i32(col, 0);
    gen_set_label(next);
    tcg_gen_ld_vec(a, src, 0);
    tcg_gen_shrs_vec(MO_32, a, a, shift);
    tcg_gen_and_vec(MO_32, a, a, tcg_constant_vec(vec, MO_32, 255));
    tcg_gen_ld_vec(w0, w, 0);
    if (pair) {
        TCGv_vec lo = tcg_constant_vec(vec, MO_64, UINT32_MAX);
        tcg_gen_shli_vec(MO_64, even, a, 32);
        tcg_gen_bitsel_vec(MO_64, even, lo, a, even);
        tcg_gen_shri_vec(MO_64, odd, a, 32);
        tcg_gen_bitsel_vec(MO_64, odd, lo, odd, a);
        tcg_gen_ld_vec(w1, w, sizeof_field(HmxFxpTile, weights[0]));
        tcg_gen_mul_vec(MO_32, sum, w0, HOST_BIG_ENDIAN ? odd : even);
        tcg_gen_mul_vec(MO_32, w1, w1, HOST_BIG_ENDIAN ? even : odd);
        tcg_gen_add_vec(MO_32, sum, sum, w1);
    } else {
        tcg_gen_mul_vec(MO_32, sum, w0, a);
    }
    gen_hmx_add_sum(acc, 0, sum, low_only);
    tcg_gen_addi_ptr(acc, acc, bytes);
    tcg_gen_addi_ptr(src, src, bytes);
    tcg_gen_addi_ptr(w, w, bytes);
    tcg_gen_addi_i32(col, col, bytes);
    tcg_gen_brcondi_i32(TCG_COND_LTU, col, sizeof_field(HmxFxpTile, weights[0]),
                        next);
}

static void gen_hmx_acc_vec(unsigned vece, TCGv_vec d, TCGv_vec sum,
                            int64_t high_only)
{
    TCGv_vec hi = tcg_temp_new_vec_matching(d);

    tcg_gen_add_vec(vece, hi, sum, tcg_constant_vec_matching(d, vece, 0x8000));
    tcg_gen_sari_vec(vece, hi, hi, 16);
    if (!high_only) {
        tcg_gen_shli_vec(vece, sum, sum, 16);
        tcg_gen_sari_vec(vece, sum, sum, 16);
        tcg_gen_shli_vec(vece, hi, hi, 4);
        tcg_gen_add_vec(vece, hi, hi, sum);
    }
    tcg_gen_add_vec(vece, d, d, hi);
}

/*
 * Gather activations for four adjacent outputs. A group of one or two
 * can select a different activation in each lane. Sixteen-byte GVec
 * operations also expand inline on scalar hosts.
 */
static void gen_hmx_columns(TCGv_ptr tile, TCGv_ptr acc, TCGv_ptr weights,
                            TCGv_ptr cache, TCGv_i32 off, TCGv_i32 fmt,
                            TCGv_i32 mask, bool low_only)
{
    static const GVecGen2i add = {
        .fniv = gen_hmx_acc_vec, .fni4 = gen_hmx_acc_i32,
        .load_dest = true, .opt_opc = hmx_acc_ops, .vece = MO_32,
    };
    int scratch = offsetof(HmxFxpTile, products);
    TCGv_i32 a = tcg_temp_new_i32();
    TCGv_ptr p = tcg_temp_new_ptr();

    for (int i = 0; i < 4; i++) {
        tcg_gen_andi_i32(a, mask, i);
        tcg_gen_shl_i32(a, a, fmt);
        tcg_gen_add_i32(a, off, a);
        tcg_gen_andi_i32(a, a, HMX_ACT_CACHE_SIZE - 1);
        tcg_gen_ext_i32_ptr(p, a);
        tcg_gen_add_ptr(p, cache, p);
        tcg_gen_ld8u_i32(a, p, 0);
        tcg_gen_st_i32(a, tile, scratch + i * sizeof(int32_t));
    }
    tcg_gen_gvec_mul_var(MO_32, tile, scratch, tile, scratch, weights, 0,
                         16, 16);
    if (low_only) {
        tcg_gen_gvec_add_var(MO_32, acc, 0, acc, 0, tile, scratch, 16, 16);
    } else {
        tcg_gen_gvec_2i_var(acc, 0, tile, scratch, 16, 16, 0, &add);
        tcg_gen_gvec_2i_var(acc, offsetof(HmxAccFxp, high), tile, scratch,
                            16, 16, 1, &add);
    }
}

static void gen_hmx_row(TCGv_ptr tile, TCGv_ptr cache, TCGv_ptr row,
                        TCGv_i32 fmt, TCGv_i32 stride, TCGv_i32 group_mask,
                        TCGv_i32 channels, int cols, TCGType vec, bool low_only)
{
    TCGLabel *next_ch = gen_new_label();
    TCGLabel *next_col = gen_new_label();
    TCGv_ptr w = tcg_temp_new_ptr();
    TCGv_ptr acc = tcg_temp_new_ptr();
    TCGv_ptr col_w = tcg_temp_new_ptr();
    TCGv_i32 col = tcg_temp_new_i32();
    TCGv_i32 ch = tcg_temp_new_i32();
    TCGv_i32 base = tcg_temp_new_i32();
    TCGv_i32 off = tcg_temp_new_i32();
    int step = vec ? 4 : 1;

    tcg_gen_ld_i32(base, row, offsetof(HmxFxpRow, act_off));
    tcg_gen_addi_ptr(w, tile, offsetof(HmxFxpTile, weights));
    tcg_gen_movi_i32(ch, 0);
    gen_set_label(next_ch);
    tcg_gen_ld_ptr(acc, row, offsetof(HmxFxpRow, acc));
    tcg_gen_mov_ptr(col_w, w);
    tcg_gen_movi_i32(col, 0);
    gen_set_label(next_col);
    tcg_gen_and_i32(off, col, group_mask);
    tcg_gen_add_i32(off, off, ch);
    tcg_gen_shl_i32(off, off, fmt);
    tcg_gen_add_i32(off, base, off);
    if (!vec) {
        gen_hmx_columns(tile, acc, col_w, cache, off, fmt, group_mask,
                        low_only);
    } else {
        gen_hmx_dense(acc, col_w, cache, off, stride, vec, cols, low_only);
    }
    tcg_gen_addi_ptr(acc, acc, cols * sizeof(int32_t));
    tcg_gen_addi_ptr(col_w, col_w, cols * sizeof(int32_t));
    tcg_gen_addi_i32(col, col, cols);
    tcg_gen_brcondi_i32(TCG_COND_LTU, col, HMX_OUTPUT_CHANNELS, next_col);
    tcg_gen_addi_ptr(w, w, step * sizeof_field(HmxFxpTile, weights[0]));
    tcg_gen_addi_i32(ch, ch, step);
    tcg_gen_brcond_i32(TCG_COND_LTU, ch, channels, next_ch);
}

void gen_hmx_fxp(DisasContext *ctx, TCGv_i32 rs, TCGv_i32 rt,
                 uint32_t params)
{
    TCGv_ptr tile = tcg_temp_new_ptr();
    gen_helper_hmx_fxp_begin(tile, tcg_env, rs, rt, tcg_constant_i32(params));
    if (params & HMX_WEI_NO_ACT) {
        return;
    }

    TCGLabel *tap = gen_new_label();
    TCGLabel *pos = gen_new_label();
    TCGLabel *grouped = gen_new_label();
    TCGLabel *small = gen_new_label();
    TCGLabel *done_row = gen_new_label();
    TCGLabel *done = gen_new_label();
    TCGv_ptr hmx = tcg_temp_new_ptr();
    TCGv_ptr cache = tcg_temp_new_ptr();
    TCGv_ptr row = tcg_temp_new_ptr();
    TCGv_i32 fmt = tcg_temp_new_i32();
    TCGv_i32 stride = tcg_temp_new_i32();
    TCGv_i32 group = tcg_temp_new_i32();
    TCGv_i32 mask = tcg_temp_new_i32();
    TCGv_i32 channels = tcg_temp_new_i32();
    TCGv_i32 nrows = tcg_temp_new_i32();
    int type = HMX_UNPACK_WEI_TYPE(params);
    bool low_only = type == HMX_WEI_B1 ||
        (type >= HMX_WEI_N && type <= HMX_WEI_SB1 && ctx->hmx_bth);

    tcg_gen_ld_ptr(hmx, tcg_env, offsetof(CPUHexagonState, hmx_state));
    tcg_gen_addi_ptr(cache, hmx, offsetof(HmxState, act_buffer));
    tcg_gen_ld_i32(fmt, hmx, offsetof(HmxState, format_offset));
    tcg_gen_shl_i32(stride, tcg_constant_i32(1), fmt);
    tcg_gen_ld_i32(group, hmx, offsetof(HmxState, group_size));
    tcg_gen_neg_i32(mask, group);

    gen_set_label(tap);
    gen_helper_hmx_fxp_load_tap(nrows, tcg_env);
    tcg_gen_brcondi_i32(TCG_COND_EQ, nrows, 0, done);
    tcg_gen_ld_i32(channels, tile, offsetof(HmxFxpTile, channels));
    gen_hmx_unpack(tile, channels, type, !ctx->hmx_bth);
    tcg_gen_addi_ptr(row, tile, offsetof(HmxFxpTile, rows));
    gen_set_label(pos);
    TCGType vec = 0;

    for (TCGType v = TCG_TYPE_V256; v >= TCG_TYPE_V128; v--) {
        if (tcg_op_supported(INDEX_op_ld_vec, v, 0) &&
            tcg_can_emit_vecop_list(hmx_mul_ops, v, MO_32) &&
            tcg_can_emit_vecop_list(hmx_acc_ops, v, MO_32)) {
            vec = v;
            break;
        }
    }
    if (vec) {
        const TCGOpcode *saved = tcg_swap_vecop_list(NULL);
        int cols = vec == TCG_TYPE_V256 ? 32 : 16;

        tcg_gen_brcondi_i32(TCG_COND_LTU, group, cols, grouped);
        gen_hmx_row(tile, cache, row, fmt, stride, mask, channels,
                    cols, vec, low_only);
        tcg_gen_br(done_row);
        gen_set_label(grouped);
        tcg_gen_brcondi_i32(TCG_COND_LTU, group, 4, small);
        gen_hmx_row(tile, cache, row, fmt, stride, mask, channels,
                    4, TCG_TYPE_V128, low_only);
        tcg_gen_br(done_row);
        gen_set_label(small);
        static const TCGOpcode shifts[] = {
            INDEX_op_shli_vec, INDEX_op_shri_vec, 0
        };
        static const TCGOpcode shr[] = { INDEX_op_shrs_vec, 0 };

        if (tcg_can_emit_vecop_list(shifts, vec, MO_64) &&
            tcg_can_emit_vecop_list(shr, vec, MO_32)) {
            TCGLabel *gather = gen_new_label();

            tcg_gen_brcondi_i32(TCG_COND_NE, fmt, 2, gather);
            tcg_gen_brcond_i32(TCG_COND_NE, group, channels, gather);
            TCGLabel *pair = gen_new_label();

            tcg_gen_brcondi_i32(TCG_COND_EQ, group, 2, pair);
            gen_hmx_small_sm(tile, cache, row, false, vec, low_only);
            tcg_gen_br(done_row);
            gen_set_label(pair);
            gen_hmx_small_sm(tile, cache, row, true, vec, low_only);
            tcg_gen_br(done_row);
            gen_set_label(gather);
        }
        tcg_swap_vecop_list(saved);
    }
    gen_hmx_row(tile, cache, row, fmt, stride, mask, channels, 4, 0, low_only);
    gen_set_label(done_row);
    tcg_gen_addi_ptr(row, row, sizeof(HmxFxpRow));
    tcg_gen_subi_i32(nrows, nrows, 1);
    tcg_gen_brcondi_i32(TCG_COND_NE, nrows, 0, pos);
    tcg_gen_br(tap);
    gen_set_label(done);
}

/* Skip the packet flush when no convert has deferred an update. */
void gen_hmx_commit(void)
{
    TCGv_ptr hmx = gen_hmx_state();
    TCGv_i32 pending = tcg_temp_new_i32();
    TCGv_i32 clear = tcg_temp_new_i32();
    TCGLabel *done = gen_new_label();

    tcg_gen_ld_i32(pending, hmx, offsetof(HmxState, cvt_fxp_pending));
    tcg_gen_ld_i32(clear, hmx, offsetof(HmxState, cvt_acc_clear_pending));
    tcg_gen_or_i32(pending, pending, clear);
    tcg_gen_brcondi_i32(TCG_COND_EQ, pending, 0, done);
    gen_helper_hmx_commit_packet(tcg_env);
    gen_set_label(done);
}

/*
 * Increment just the bits in a spatial mask, wrapping back to zero:
 * (i - mask) & mask == ((i | ~mask) + 1) & mask for a masked index.
 */
static void gen_hmx_next(TCGv_i32 i, TCGv_i32 mask)
{
    tcg_gen_sub_i32(i, i, mask);
    tcg_gen_and_i32(i, i, mask);
}

/* Store one spatial position, preserving the access width of each format. */
static void gen_hmx_store_row(DisasContext *ctx, TCGv_ptr row, TCGv_i32 addr,
                              int fmt)
{
    bool cm = fmt == HMX_CVTST_CM;
    bool paired = fmt == HMX_CVTST_2X2;
    int channels = paired ? HMX_OUTPUT_CHANNELS / 2 : HMX_OUTPUT_CHANNELS;
    int step = paired ? 2 : 1;
    TCGv_i32 val = tcg_temp_new_i32();
    TCGv_i32 word = tcg_temp_new_i32();
    TCGv_i32 n = tcg_temp_new_i32();
    TCGLabel *loop = gen_new_label();

    tcg_gen_movi_i32(n, channels);
    gen_set_label(loop);
    for (int i = 0; i < 4; i++) {
        int channel = i * step + paired;

        tcg_gen_ld16u_i32(val, row, channel * sizeof(uint16_t));
        tcg_gen_shri_i32(val, val, 4);
        if (cm) {
            if (i == 0) {
                tcg_gen_ext8u_i32(word, val);
            } else {
                tcg_gen_deposit_i32(word, word, val, i * 8, 8);
            }
        } else {
            tcg_gen_qemu_st_i32(val, addr, ctx->mem_idx, MO_UB);
            tcg_gen_addi_i32(addr, addr, 4);
        }
    }
    if (cm) {
        tcg_gen_qemu_st_i32(word, addr, ctx->mem_idx, MO_LEUL);
        tcg_gen_addi_i32(addr, addr, 4);
    }
    tcg_gen_addi_ptr(row, row, 4 * step * sizeof(uint16_t));
    tcg_gen_subi_i32(n, n, 4);
    tcg_gen_brcondi_i32(TCG_COND_NE, n, 0, loop);
}

void gen_hmx_cvt_store(DisasContext *ctx, TCGv_i32 rs, TCGv_i32 rt,
                       int fmt, int age)
{
    bool cm = fmt == HMX_CVTST_CM;
    bool f8 = fmt == HMX_CVTST_F8;
    int spatial = cm ? HMX_SPATIAL_MASK_BITS_CM : HMX_SPATIAL_MASK_BITS_SM;
    TCGv_ptr hmx = gen_hmx_state();
    TCGv_ptr cvt = tcg_temp_new_ptr();
    TCGv_ptr row = tcg_temp_new_ptr();
    TCGv_i32 base = tcg_temp_new_i32();
    TCGv_i32 dy = tcg_temp_new_i32();
    TCGv_i32 addr = tcg_temp_new_i32();
    TCGv_i32 ybase = tcg_temp_new_i32();
    TCGv_i32 xm = tcg_temp_new_i32(), ym = tcg_temp_new_i32();
    TCGv_i32 xoff = tcg_temp_new_i32(), yoff = tcg_temp_new_i32();
    TCGv_i32 x = tcg_temp_new_i32(), y = tcg_temp_new_i32();
    TCGv_i32 ax = tcg_temp_new_i32(), ay = tcg_temp_new_i32();
    TCGv_i32 first = tcg_temp_new_i32(), s = tcg_temp_new_i32();
    TCGv_i32 tmp = tcg_temp_new_i32();
    TCGLabel *next_y = gen_new_label(), *next_x = gen_new_label();

#ifndef CONFIG_USER_ONLY
    gen_helper_hmx_check_cvt_store(tcg_env, rs, rt);
#endif
    gen_hmx_commit();
    tcg_gen_addi_ptr(cvt, hmx, offsetof(HmxState, cvt_fxp));
    tcg_gen_andi_i32(base, rs, -HMX_ACT_CROUTON_SIZE);
    tcg_gen_andi_i32(dy, rt, -HMX_ACT_CROUTON_SIZE);
    if (f8) {
        /* Rs[0] selects the byte in each FP8 halfword. */
        spatial &= ~1;
        tcg_gen_andi_i32(tmp, rs, 1);
        tcg_gen_add_i32(base, base, tmp);
    }
    tcg_gen_andi_i32(ym, rt, spatial);
    tcg_gen_xori_i32(xm, ym, spatial);
    tcg_gen_and_i32(xoff, rs, xm);
    tcg_gen_and_i32(yoff, rs, ym);

    /* Rotate the convert row around (xoff, yoff), starting at memory x=0. */
    tcg_gen_neg_i32(first, xoff);
    tcg_gen_and_i32(first, first, xm);
    tcg_gen_mov_i32(y, yoff);
    tcg_gen_movi_i32(ay, 0);
    gen_set_label(next_y);
    tcg_gen_movcond_i32(TCG_COND_LTU, ybase, y, yoff, dy,
                        tcg_constant_i32(0));
    tcg_gen_add_i32(ybase, ybase, base);
    tcg_gen_add_i32(ybase, ybase, y);
    tcg_gen_movi_i32(x, 0);
    tcg_gen_mov_i32(ax, first);
    gen_set_label(next_x);
    tcg_gen_or_i32(s, ax, ay);
    if (cm) {
        tcg_gen_shri_i32(s, s, 5);
    } else {
        tcg_gen_andi_i32(tmp, s, 3);
        tcg_gen_extract_i32(s, s, 7, 4);
        tcg_gen_shli_i32(s, s, 2);
        tcg_gen_or_i32(s, s, tmp);
        if (f8) {
            tcg_gen_andi_i32(tmp, rs, 1);
            tcg_gen_or_i32(s, s, tmp);
        }
    }
    tcg_gen_muli_i32(s, s, sizeof_field(HmxCvtStateFxp, data[0]));
    tcg_gen_movcond_i32(TCG_COND_LTU, tmp, x, xoff,
                        tcg_constant_i32((1 + age) * sizeof(HmxCvtStateFxp)),
                        tcg_constant_i32(0));
    tcg_gen_add_i32(s, s, tmp);
    tcg_gen_ext_i32_ptr(row, s);
    tcg_gen_add_ptr(row, row, cvt);
    tcg_gen_add_i32(addr, ybase, x);
    gen_hmx_store_row(ctx, row, addr, fmt);
    gen_hmx_next(ax, xm);
    gen_hmx_next(x, xm);
    tcg_gen_brcondi_i32(TCG_COND_NE, x, 0, next_x);
    gen_hmx_next(y, ym);
    gen_hmx_next(ay, ym);
    tcg_gen_brcondi_i32(TCG_COND_NE, ay, 0, next_y);
}

/* Align the selected byte at bit 8, then expand its sign and magnitude. */
static void gen_hmx_expand_f8(unsigned vece, TCGv_vec d, TCGv_vec raw,
                              TCGv_vec scale)
{
    TCGv_vec byte = tcg_temp_new_vec_matching(d);
    TCGv_vec sign = tcg_temp_new_vec_matching(d);
    TCGv_vec bit7 = tcg_constant_vec_matching(d, vece, 0x80);

    tcg_gen_mul_vec(vece, byte, raw, scale);
    tcg_gen_shri_vec(vece, byte, byte, 8);
    tcg_gen_and_vec(vece, sign, byte, bit7);
    tcg_gen_add_vec(vece, d, byte, sign);
    tcg_gen_shli_vec(vece, d, d, 7);
    tcg_gen_cmpsel_vec(TCG_COND_EQ, vece, d, byte, bit7,
                       tcg_constant_vec_matching(d, vece, 0xfe00), d);
    if (HOST_BIG_ENDIAN) {
        tcg_gen_shli_vec(vece, sign, d, 8);
        tcg_gen_shri_vec(vece, d, d, 8);
        tcg_gen_or_vec(vece, d, d, sign);
    }
}

void gen_hmx_act_f8(TCGv_i32 rs, TCGv_i32 rt, uint32_t params)
{
    static const TCGOpcode ops[] = {
        INDEX_op_mul_vec, INDEX_op_shri_vec, INDEX_op_add_vec,
        INDEX_op_shli_vec, INDEX_op_cmpsel_vec, 0
    };
    static const GVecGen2s expand = {
        .fniv = gen_hmx_expand_f8, .opt_opc = ops, .vece = MO_16,
    };
    int bytes = 0;

    for (TCGType v = TCG_TYPE_V256; v >= TCG_TYPE_V128; v--) {
        if (tcg_op_supported(INDEX_op_ld_vec, v, 0) &&
            tcg_can_emit_vecop_list(ops, v, MO_16)) {
            bytes = v == TCG_TYPE_V256 ? 128 : 64;
            break;
        }
    }
    if (!bytes) {
        gen_helper_hmx_act_load(tcg_env, rs, rt, tcg_constant_i32(params));
        return;
    }

    TCGv_ptr buf = tcg_temp_new_ptr();
    TCGv_i32 odd = tcg_temp_new_i32(), n = tcg_temp_new_i32();
    TCGv_i64 scale = tcg_temp_new_i64();
    TCGLabel *loop = gen_new_label(), *done = gen_new_label();

    gen_helper_hmx_act_f8(buf, tcg_env, rs, rt, tcg_constant_i32(params));
    tcg_gen_brcondi_ptr(TCG_COND_EQ, buf, 0, done);
    tcg_gen_andi_i32(odd, rs, 1);
    tcg_gen_movcond_i32(TCG_COND_EQ, odd, odd,
                        tcg_constant_i32(HOST_BIG_ENDIAN),
                        tcg_constant_i32(256), tcg_constant_i32(1));
    tcg_gen_extu_i32_i64(scale, odd);
    tcg_gen_movi_i32(n, HMX_ACT_CROUTON_SIZE / bytes);
    gen_set_label(loop);
    tcg_gen_gvec_2s_var(buf, 0, buf, 0, bytes, bytes, scale, &expand);
    tcg_gen_addi_ptr(buf, buf, bytes);
    tcg_gen_subi_i32(n, n, 1);
    tcg_gen_brcondi_i32(TCG_COND_NE, n, 0, loop);
    gen_set_label(done);
}
