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
