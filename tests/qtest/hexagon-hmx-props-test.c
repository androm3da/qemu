/*
 * The HMX core variant properties of the Hexagon CPU: what the machines
 * and the version set them to, what -cpu overrides, and what is refused.
 *
 * Copyright (c) Qualcomm Technologies, Inc. and/or its subsidiaries.
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "libqtest.h"
#include "qobject/qdict.h"
#include "qobject/qlist.h"
#include "qobject/qnum.h"
#include "qobject/qbool.h"
#include "qobject/qstring.h"

typedef struct {
    const char *name;
    const char *args;
    bool bth;
    bool fp;
    const char *bf16;
    int64_t rate;
    int64_t acc_int;
    int64_t acc_norm;
} Case;

static const Case cases[] = {
    /* BTHENC and BF16 from the version, the rate from the table */
    { "v81qa", "-machine V81QA_1", true, true, "on", 8, 0, 0 },
    /* The table says no floating point, and no BF16 */
    { "v81dgb", "-machine V81DGB_1", true, false, "off", 0, 0, 0 },
    /* v85 has no BTHENC */
    { "v85na", "-machine V85NA_1", false, true, "on", 8, 0, 0 },
    /* The table does not describe v73, and BF16 is not there by default */
    { "v73nc", "-machine V73NC_1", true, true, "auto", 0, 0, 0 },
    { "v68n", "-machine V68N_1024", true, true, "auto", 0, 0, 0 },
    /* A CPU newer than the table, whose FP16 rate is not one it can have */
    { "newer than table", "-machine V73NC_1 -cpu v81",
      true, true, "off", 0, 0, 0 },
    /* -cpu wins over version and table */
    { "override",
      "-machine V81QA_1 -cpu v81,hmx-bth=off,hmx-bf16=off,hmx-fp-rate=4,"
      "hmx-fp-acc-int=7,hmx-fp-acc-norm=2",
      false, true, "off", 4, 7, 2 },
    { "v85 with bth", "-machine V85NA_1 -cpu v85,hmx-bth=on",
      true, true, "on", 8, 0, 0 },
    { "v73 with bf16", "-machine V73NC_1 -cpu v73,hmx-bf16=on,hmx-fp-rate=1,"
      "hmx-fp-acc-int=5", true, true, "on", 1, 5, 0 },
};

static char *cpu_path(QTestState *qts)
{
    QDict *resp = qtest_qmp(qts, "{ 'execute': 'query-cpus-fast' }");
    QList *list = qdict_get_qlist(resp, "return");
    QDict *cpu = qobject_to(QDict, qlist_first(list)->value);
    char *path = g_strdup(qdict_get_str(cpu, "qom-path"));

    qobject_unref(resp);
    return path;
}

static QObject *get_prop(QTestState *qts, const char *path, const char *prop)
{
    QDict *resp = qtest_qmp(qts, "{ 'execute': 'qom-get',"
                            " 'arguments': { 'path': %s, 'property': %s } }",
                            path, prop);
    QObject *val = qdict_get(resp, "return");

    g_assert_nonnull(val);
    qobject_ref(val);
    qobject_unref(resp);
    return val;
}

static void check_int(QTestState *qts, const char *path, const char *prop,
                      int64_t expected)
{
    QObject *val = get_prop(qts, path, prop);

    g_assert_cmpint(qnum_get_int(qobject_to(QNum, val)), ==, expected);
    qobject_unref(val);
}

static void check_bool(QTestState *qts, const char *path, const char *prop,
                       bool expected)
{
    QObject *val = get_prop(qts, path, prop);

    g_assert_cmpint(qbool_get_bool(qobject_to(QBool, val)), ==, expected);
    qobject_unref(val);
}

static void test_props(gconstpointer data)
{
    const Case *c = data;
    QTestState *qts = qtest_init(c->args);
    g_autofree char *path = cpu_path(qts);
    QObject *val;

    check_bool(qts, path, "hmx-bth", c->bth);
    check_bool(qts, path, "hmx-fp", c->fp);
    val = get_prop(qts, path, "hmx-bf16");
    g_assert_cmpstr(qstring_get_str(qobject_to(QString, val)), ==, c->bf16);
    qobject_unref(val);
    check_int(qts, path, "hmx-fp-rate", c->rate);
    check_int(qts, path, "hmx-fp-acc-int", c->acc_int);
    check_int(qts, path, "hmx-fp-acc-norm", c->acc_norm);

    qtest_quit(qts);
}

/* A value that no core has is refused, with a message that says why. */
static void test_refused(gconstpointer data)
{
    const char *args = data;
    const char *prop = strstr(args, "hmx-fp-acc-int") ? "hmx-fp-acc-int must"
                                                       : "hmx-fp-rate must";
    g_autofree char *pattern = g_strdup_printf("*%s*", prop);

    if (g_test_subprocess()) {
        qtest_init(args);
        return;
    }
    g_test_trap_subprocess(NULL, 0, 0);
    g_test_trap_assert_failed();
    g_test_trap_assert_stderr(pattern);
}

int main(int argc, char **argv)
{
    static const char *refused[] = {
        "-machine V81QA_1 -cpu v81,hmx-fp-rate=3",
        "-machine V81QA_1 -cpu v81,hmx-fp-rate=16",
        "-machine V81QA_1 -cpu v81,hmx-fp-acc-int=4",
        "-machine V81QA_1 -cpu v81,hmx-fp-acc-int=9",
    };

    g_test_init(&argc, &argv, NULL);

    for (int i = 0; i < ARRAY_SIZE(cases); i++) {
        g_autofree char *name = g_strdup_printf("hmx-props/%s",
                                                cases[i].name);
        qtest_add_data_func(name, &cases[i], test_props);
    }
    for (int i = 0; i < ARRAY_SIZE(refused); i++) {
        g_autofree char *name = g_strdup_printf("hmx-props/refused/%d",
                                                i);
        qtest_add_data_func(name, refused[i], test_refused);
    }

    return g_test_run();
}
