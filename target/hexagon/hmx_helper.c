/*
 * Hexagon HMX (Matrix eXtensions) Helper Functions
 *
 * Copyright (c) Qualcomm Technologies, Inc. and/or its subsidiaries.
 * SPDX-License-Identifier: GPL-2.0-or-later
 *
 * TCG helper implementations for HMX coprocessor instructions.
 */

#include "qemu/osdep.h"
#include "cpu.h"
#include "exec/helper-proto.h"
#include "hmx_state.h"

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

#ifndef CONFIG_USER_ONLY
/*
 * HMX reaches memory in VTCM only, and raises the coprocessor memory
 * exception for anything else.  User mode emulation has no VTCM.
 */
static bool hmx_vtcm_ok(CPUHexagonState *env, uint32_t rs, uint32_t end,
                        MMUAccessType access_type, uintptr_t ra)
{
    return hexagon_hmx_vtcm_ok(env, rs, end, access_type, ra);
}

/* An instruction with a single memory access, from @slot */
static void hmx_check_vtcm(CPUHexagonState *env, uint32_t rs, uint32_t end,
                           MMUAccessType access_type, int slot, uintptr_t ra)
{
    if (!hmx_vtcm_ok(env, rs, end, access_type, ra)) {
        hexagon_hmx_fault(env, rs, slot, ra);
    }
}

void HELPER(hmx_check_bias)(CPUHexagonState *env, uint32_t rs, uint32_t store)
{
    hmx_check_vtcm(env, rs, rs, store ? MMU_DATA_STORE : MMU_DATA_LOAD,
                   0, GETPC());
}
#endif
