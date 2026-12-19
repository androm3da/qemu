/*
 * HMX reaches memory in VTCM only.  Run the guest in hexagon-hmx-vtcm.S, and
 * check which of its accesses raised the coprocessor memory exception, and
 * what it reported.  The expected results are those of hexagon-sim.
 *
 * Copyright (c) Qualcomm Technologies, Inc. and/or its subsidiaries.
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "qemu/bswap.h"
#include "libqtest.h"

#include "hexagon-hmx-vtcm.h"

/* Where the guest leaves its results, and the end marker after them */
#define RESULTS     0x1000000
#define DONE        0x600d
#define DDR         0x1100000
/* The virt machine's VTCM */
#define V           0xd8400000
#define VTCM_SIZE   0x400000

/* SSR: the cause, BADVA valid bits and which of BADVA0 and 1 faulted */
#define NONE        0
#define ONE         0x00100026      /* BADVA0 */
#define PAIR_WEI    0x00300026      /* BADVA0 weights, BADVA1 activations */
#define PAIR_ACT    0x00700026      /* the same, activations at fault */

static const struct {
    const char *name;
    uint32_t ssr, badva0, badva1, data;
} cases[] = {
    { "multiply in VTCM",          NONE, 0, 0, 0x1e1e1e1e },
    { "bias load",                 ONE, DDR },
    { "bias2 load",                ONE, DDR },
    { "bias store",                ONE, DDR },
    { "activation load alone",     ONE, DDR },
    { "weight load alone",         ONE, DDR },
    { "weights outside",           PAIR_WEI, DDR, V },
    { "both outside",              PAIR_ACT, DDR + 0x1000, DDR },
    { "converting store",          ONE, DDR },
    { "legacy converting store",   ONE, DDR },
    { "range leaves page",         ONE, V },
    { "range ends in page",        NONE },
    { "range from 2KB boundary",   NONE },
    { "range from there leaves",   ONE, V + 0x810 },
    { "range below the page",      ONE, V + 0x800 },
    { "weight range leaves page",  PAIR_WEI, V + 0xf80, V },
    { "weight range in page",      NONE },
    { "weight load alone, range",  NONE },
    { "store range",               ONE, V + 0x2000 },
    { "legacy store range",        ONE, V + 0x2000 },
    { "past the end of VTCM",      ONE, V + VTCM_SIZE },
    { "end of VTCM",               NONE },
    { "faulting multiply",         PAIR_WEI, DDR, V, 0x1e1e1e1e },
    { "faulting store",            ONE, DDR, 0, 0x1e1e1e1e },
    { "faulting bias load",        ONE, DDR, 0, 0x1e1e1e1e },
    { "faulting store writes nothing", ONE, V + 0x2000, 0, 0x11111111 },
};

static void test_vtcm(void)
{
    g_autofree char *bios = NULL;
    g_autofree uint32_t *image = g_new(uint32_t,
                                       ARRAY_SIZE(hmx_vtcm_guest));
    QTestState *qts;
    int fd;

    for (int i = 0; i < ARRAY_SIZE(hmx_vtcm_guest); i++) {
        image[i] = cpu_to_le32(hmx_vtcm_guest[i]);
    }
    fd = g_file_open_tmp("qtest-hmx-vtcm-XXXXXX", &bios, NULL);
    g_assert(fd >= 0);
    g_assert(qemu_write_full(fd, image, sizeof(hmx_vtcm_guest)) ==
             sizeof(hmx_vtcm_guest));
    close(fd);

    qts = qtest_initf("-M virt -cpu v73 -accel tcg -bios %s", bios);

    for (int tries = 0;
         qtest_readl(qts, RESULTS + ARRAY_SIZE(cases) * 16) != DONE;
         tries++) {
        g_assert_cmpint(tries, <, 6000);
        g_usleep(10 * 1000);
    }

    for (int i = 0; i < ARRAY_SIZE(cases); i++) {
        uint32_t at = RESULTS + i * 16;

        g_test_message("%s", cases[i].name);
        g_assert_cmphex(qtest_readl(qts, at), ==, cases[i].ssr);
        if (cases[i].ssr != NONE) {
            g_assert_cmphex(qtest_readl(qts, at + 4), ==, cases[i].badva0);
        }
        if (cases[i].ssr == PAIR_WEI || cases[i].ssr == PAIR_ACT) {
            g_assert_cmphex(qtest_readl(qts, at + 8), ==, cases[i].badva1);
        }
        g_assert_cmphex(qtest_readl(qts, at + 12), ==, cases[i].data);
    }

    qtest_quit(qts);
    unlink(bios);
}

int main(int argc, char **argv)
{
    g_test_init(&argc, &argv, NULL);

    if (qtest_has_accel("tcg")) {
        qtest_add_func("/hexagon/hmx/vtcm", test_vtcm);
    }

    return g_test_run();
}
