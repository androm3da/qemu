/*
 * QTest testcase for the I2C protocol of the QUP GENI serial engine
 *
 * Copyright (c) Qualcomm Technologies, Inc. and/or its subsidiaries.
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "libqtest.h"
#include "qemu/bswap.h"
#include "qobject/qdict.h"
#include "qup-geni-se-regs.h"

/* The engines on the hexagon virt machine */
#define I2C_BASE                    0x10010000
#define UART_BASE                   0x10004000

#define TEST_RAM                    0x00010000

#define EEPROM_ADDR                 0x50
#define TMP105_ADDR                 0x48
#define ECHO_ADDR                   0x60
#define NO_DEVICE_ADDR              0x23

#define SE_I2C_TX_TRANS_LEN         0x26c
#define SE_I2C_RX_TRANS_LEN         0x270

#define M_GP_IRQ_NACK               (1U << 10)
#define M_NACKED                    (M_CMD_DONE | M_CMD_FAILURE | \
                                     M_GP_IRQ_NACK)

#define FIFO_WORDS                  64

#define I2C_WRITE                   0x1
#define I2C_READ                    0x2
#define I2C_ADDR_ONLY               0x4
#define I2C_STOP_STRETCH            (1U << 2)
#define I2C_SLV_ADDR_SHFT           9

#define UART_FW_REVISION            0x0201
#define I2C_FW_REVISION             0x0301

#define EEPROM_ARGS \
    "-device at24c-eeprom,bus=i2c,address=0x50,rom-size=512,address-size=2 "

static uint32_t se_read(QTestState *qts, uint32_t off)
{
    return qtest_readl(qts, I2C_BASE + off);
}

static void se_write(QTestState *qts, uint32_t off, uint32_t val)
{
    qtest_writel(qts, I2C_BASE + off, val);
}

static void i2c_cmd(QTestState *qts, uint32_t base, uint32_t opcode,
                    uint8_t addr, uint32_t params)
{
    qtest_writel(qts, base + SE_GENI_M_IRQ_CLEAR, UINT32_MAX);
    qtest_writel(qts, base + SE_GENI_M_CMD0,
                 (opcode << M_OPCODE_SHFT) | (addr << I2C_SLV_ADDR_SHFT) |
                 params);
}

static bool i2c_active(QTestState *qts, uint32_t base)
{
    return qtest_readl(qts, base + SE_GENI_STATUS) & M_GENI_CMD_ACTIVE;
}

static void fifo_push(QTestState *qts, uint32_t base, const uint8_t *buf,
                      size_t len)
{
    for (size_t i = 0; i < len; i += 4) {
        uint8_t word[4] = { 0 };

        memcpy(word, buf + i, MIN(4, len - i));
        qtest_writel(qts, base + SE_GENI_TX_FIFOn, ldl_le_p(word));
    }
}

static void fifo_write(QTestState *qts, uint32_t base, uint8_t addr,
                       const uint8_t *buf, size_t len, uint32_t params)
{
    qtest_writel(qts, base + SE_I2C_TX_TRANS_LEN, len);
    i2c_cmd(qts, base, I2C_WRITE, addr, params);
    fifo_push(qts, base, buf, len);
}

/* Drain the RX FIFO the way Linux does, a word count at a time */
static size_t fifo_drain(QTestState *qts, uint32_t base, uint8_t *buf,
                         size_t len)
{
    size_t got = 0;
    uint32_t words;

    while (got < len &&
           (words = qtest_readl(qts, base + SE_GENI_RX_FIFO_STATUS) &
            RX_FIFO_WC_MSK)) {
        for (uint32_t i = 0; i < words && got < len; i++) {
            uint8_t word[4];
            size_t n = MIN(4, len - got);

            stl_le_p(word, qtest_readl(qts, base + SE_GENI_RX_FIFOn));
            memcpy(buf + got, word, n);
            got += n;
        }
    }
    return got;
}

static void fifo_read(QTestState *qts, uint32_t base, uint8_t addr,
                      uint8_t *buf, size_t len, uint32_t params)
{
    qtest_writel(qts, base + SE_I2C_RX_TRANS_LEN, len);
    i2c_cmd(qts, base, I2C_READ, addr, params);
    g_assert_cmpuint(fifo_drain(qts, base, buf, len), ==, len);
}

/* Read the EEPROM from @offset with a repeated start */
static void eeprom_read(QTestState *qts, uint32_t base, uint16_t offset,
                        uint8_t *buf, size_t len)
{
    uint8_t pointer[2] = { offset >> 8, offset };

    fifo_write(qts, base, EEPROM_ADDR, pointer, sizeof(pointer),
               I2C_STOP_STRETCH);
    fifo_read(qts, base, EEPROM_ADDR, buf, len, 0);
}

static void dma_write(QTestState *qts, uint32_t ptr, uint32_t len)
{
    se_write(qts, SE_DMA_TX_PTR_L, ptr);
    se_write(qts, SE_DMA_TX_PTR_H, 0);
    se_write(qts, SE_DMA_TX_LEN, len);
}

static void dma_read(QTestState *qts, uint32_t ptr, uint32_t len)
{
    se_write(qts, SE_DMA_RX_PTR_L, ptr);
    se_write(qts, SE_DMA_RX_PTR_H, 0);
    se_write(qts, SE_DMA_RX_LEN, len);
}

static void fill_pattern(uint8_t *buf, size_t len, uint8_t seed)
{
    for (size_t i = 0; i < len; i++) {
        buf[i] = seed + i * 7;
    }
}

static void test_fifo_write_read(void)
{
    /* Two address bytes and 6 data bytes: not a whole number of words */
    const uint8_t tx[] = { 0x00, 0x10, 'q', 'e', 'm', 'u', 'i', '2' };
    uint8_t rx[6];
    QTestState *qts = qtest_init("-machine virt " EEPROM_ARGS);

    g_assert_cmphex(se_read(qts, GENI_FW_REVISION_RO), ==, I2C_FW_REVISION);

    fifo_write(qts, I2C_BASE, EEPROM_ADDR, tx, sizeof(tx), 0);
    g_assert_false(i2c_active(qts, I2C_BASE));
    g_assert_cmphex(se_read(qts, SE_GENI_M_IRQ_STATUS), ==, M_CMD_DONE);
    g_assert_cmpuint(se_read(qts, SE_GENI_M_GP_LENGTH), ==, sizeof(tx));

    eeprom_read(qts, I2C_BASE, 0x10, rx, sizeof(rx));
    g_assert_cmpmem(rx, sizeof(rx), tx + 2, sizeof(rx));
    g_assert_cmphex(se_read(qts, SE_GENI_M_IRQ_STATUS), ==, M_CMD_DONE);

    qtest_quit(qts);
}

static void test_fifo_tx_watermark(void)
{
    const uint8_t tx[8] = { 0 };
    QTestState *qts = qtest_init("-machine virt " EEPROM_ARGS);

    se_write(qts, SE_GENI_TX_WATERMARK_REG, 1);
    g_assert_cmphex(se_read(qts, SE_GENI_M_IRQ_STATUS), ==, 0);

    se_write(qts, SE_I2C_TX_TRANS_LEN, sizeof(tx));
    i2c_cmd(qts, I2C_BASE, I2C_WRITE, EEPROM_ADDR, 0);
    g_assert_true(i2c_active(qts, I2C_BASE));
    g_assert_cmphex(se_read(qts, SE_GENI_M_IRQ_STATUS), ==,
                    M_TX_FIFO_WATERMARK);
    /* It is a level, so clearing it does nothing while data is wanted */
    se_write(qts, SE_GENI_M_IRQ_CLEAR, M_TX_FIFO_WATERMARK);
    g_assert_cmphex(se_read(qts, SE_GENI_M_IRQ_STATUS), ==,
                    M_TX_FIFO_WATERMARK);

    fifo_push(qts, I2C_BASE, tx, sizeof(tx));
    g_assert_cmphex(se_read(qts, SE_GENI_M_IRQ_STATUS), ==, M_CMD_DONE);

    qtest_quit(qts);
}

/* A read that is bigger than the RX FIFO */
static void test_fifo_rx_refill(void)
{
    g_autofree uint8_t *tx = g_malloc(302);
    g_autofree uint8_t *rx = g_malloc(300);
    QTestState *qts = qtest_init("-machine virt " EEPROM_ARGS);

    tx[0] = 0;
    tx[1] = 0;
    fill_pattern(tx + 2, 300, 3);
    fifo_write(qts, I2C_BASE, EEPROM_ADDR, tx, 302, 0);

    se_write(qts, SE_GENI_RX_WATERMARK_REG, FIFO_WORDS - 1);
    fifo_write(qts, I2C_BASE, EEPROM_ADDR, tx, 2, I2C_STOP_STRETCH);
    se_write(qts, SE_I2C_RX_TRANS_LEN, 300);
    i2c_cmd(qts, I2C_BASE, I2C_READ, EEPROM_ADDR, 0);
    g_assert_true(i2c_active(qts, I2C_BASE));
    g_assert_cmphex(se_read(qts, SE_GENI_M_IRQ_STATUS), ==,
                    M_RX_FIFO_WATERMARK);

    g_assert_cmpuint(fifo_drain(qts, I2C_BASE, rx, 300), ==, 300);
    g_assert_cmpmem(rx, 300, tx + 2, 300);
    g_assert_false(i2c_active(qts, I2C_BASE));
    g_assert_cmphex(se_read(qts, SE_GENI_M_IRQ_STATUS), ==, M_CMD_DONE);

    /* The tail of a short read is flagged until it is taken */
    fifo_write(qts, I2C_BASE, EEPROM_ADDR, tx, 2, I2C_STOP_STRETCH);
    se_write(qts, SE_I2C_RX_TRANS_LEN, 3);
    i2c_cmd(qts, I2C_BASE, I2C_READ, EEPROM_ADDR, 0);
    g_assert_cmphex(se_read(qts, SE_GENI_M_IRQ_STATUS), ==,
                    M_CMD_DONE | M_RX_FIFO_LAST);
    se_read(qts, SE_GENI_RX_FIFOn);
    se_write(qts, SE_GENI_M_IRQ_CLEAR, UINT32_MAX);
    g_assert_cmphex(se_read(qts, SE_GENI_M_IRQ_STATUS), ==, 0);

    qtest_quit(qts);
}

static void test_addr_nack(void)
{
    QTestState *qts = qtest_init("-machine virt " EEPROM_ARGS);

    for (uint32_t op = I2C_WRITE; op <= I2C_READ; op++) {
        se_write(qts, SE_I2C_TX_TRANS_LEN, 4);
        se_write(qts, SE_I2C_RX_TRANS_LEN, 4);
        i2c_cmd(qts, I2C_BASE, op, NO_DEVICE_ADDR, 0);
        g_assert_false(i2c_active(qts, I2C_BASE));
        g_assert_cmphex(se_read(qts, SE_GENI_M_IRQ_STATUS), ==, M_NACKED);
        g_assert_cmpuint(se_read(qts, SE_GENI_M_GP_LENGTH), ==, 0);
        g_assert_cmpuint(se_read(qts, SE_GENI_RX_FIFO_STATUS), ==, 0);
    }

    qtest_quit(qts);
}

static void test_data_nack(void)
{
    /* i2c-echo takes 3 bytes, and then sends them to the first one */
    const uint8_t tx[] = { NO_DEVICE_ADDR, 1, 2, 3, 4, 5, 6, 7 };
    QTestState *qts = qtest_init("-machine virt "
                                 "-device i2c-echo,bus=i2c,address=0x60");

    fifo_write(qts, I2C_BASE, ECHO_ADDR, tx, sizeof(tx), 0);
    g_assert_false(i2c_active(qts, I2C_BASE));
    g_assert_cmphex(se_read(qts, SE_GENI_M_IRQ_STATUS), ==, M_NACKED);
    g_assert_cmpuint(se_read(qts, SE_GENI_M_GP_LENGTH), ==, 4);

    qtest_quit(qts);
}

static void test_addr_only(void)
{
    QTestState *qts = qtest_init("-machine virt " EEPROM_ARGS);

    i2c_cmd(qts, I2C_BASE, I2C_ADDR_ONLY, EEPROM_ADDR, 0);
    g_assert_cmphex(se_read(qts, SE_GENI_M_IRQ_STATUS), ==, M_CMD_DONE);
    i2c_cmd(qts, I2C_BASE, I2C_ADDR_ONLY, NO_DEVICE_ADDR, 0);
    g_assert_cmphex(se_read(qts, SE_GENI_M_IRQ_STATUS), ==, M_NACKED);

    qtest_quit(qts);
}

static void test_cancel_abort(void)
{
    const uint8_t tx[] = { 0, 0, 0xaa, 0xbb };
    uint8_t rx[2];
    QTestState *qts = qtest_init("-machine virt " EEPROM_ARGS);

    for (int i = 0; i < 2; i++) {
        uint32_t ctrl = i ? GENI_CMD_ABORT : GENI_CMD_CANCEL;
        uint32_t status = i ? M_CMD_ABORT : M_CMD_CANCEL;

        se_write(qts, SE_I2C_TX_TRANS_LEN, 16);
        i2c_cmd(qts, I2C_BASE, I2C_WRITE, EEPROM_ADDR, 0);
        g_assert_true(i2c_active(qts, I2C_BASE));
        se_write(qts, SE_GENI_M_CMD_CTRL, ctrl);
        g_assert_false(i2c_active(qts, I2C_BASE));
        g_assert_cmphex(se_read(qts, SE_GENI_M_IRQ_STATUS), ==, status);
    }

    /* The engine and the bus are usable again */
    fifo_write(qts, I2C_BASE, EEPROM_ADDR, tx, sizeof(tx), 0);
    eeprom_read(qts, I2C_BASE, 0, rx, sizeof(rx));
    g_assert_cmpmem(rx, sizeof(rx), tx + 2, sizeof(rx));

    qtest_quit(qts);
}

static void test_dma_write_read(void)
{
    uint8_t tx[130], rx[128];
    QTestState *qts = qtest_init("-machine virt " EEPROM_ARGS);

    tx[0] = 0;
    tx[1] = 0x20;
    fill_pattern(tx + 2, sizeof(tx) - 2, 11);
    qtest_memwrite(qts, TEST_RAM, tx, sizeof(tx));

    se_write(qts, SE_GENI_DMA_MODE_EN, 1);
    se_write(qts, SE_I2C_TX_TRANS_LEN, sizeof(tx));
    i2c_cmd(qts, I2C_BASE, I2C_WRITE, EEPROM_ADDR, 0);
    g_assert_true(i2c_active(qts, I2C_BASE));
    dma_write(qts, TEST_RAM, sizeof(tx));
    g_assert_false(i2c_active(qts, I2C_BASE));
    g_assert_cmphex(se_read(qts, SE_DMA_TX_IRQ_STAT), ==, DMA_DONE);
    g_assert_cmphex(se_read(qts, SE_GENI_M_IRQ_STATUS), ==, M_CMD_DONE);
    se_write(qts, SE_DMA_TX_IRQ_CLR, DMA_DONE);

    qtest_memwrite(qts, TEST_RAM, tx, 2);
    se_write(qts, SE_I2C_TX_TRANS_LEN, 2);
    i2c_cmd(qts, I2C_BASE, I2C_WRITE, EEPROM_ADDR, I2C_STOP_STRETCH);
    dma_write(qts, TEST_RAM, 2);
    se_write(qts, SE_I2C_RX_TRANS_LEN, sizeof(rx));
    i2c_cmd(qts, I2C_BASE, I2C_READ, EEPROM_ADDR, 0);
    dma_read(qts, TEST_RAM + 0x1000, sizeof(rx));
    g_assert_cmphex(se_read(qts, SE_DMA_RX_IRQ_STAT), ==, DMA_DONE);
    g_assert_cmpuint(se_read(qts, SE_DMA_RX_LEN_IN), ==, sizeof(rx));
    g_assert_cmphex(se_read(qts, SE_GENI_M_IRQ_STATUS), ==, M_CMD_DONE);
    qtest_memread(qts, TEST_RAM + 0x1000, rx, sizeof(rx));
    g_assert_cmpmem(rx, sizeof(rx), tx + 2, sizeof(rx));

    qtest_quit(qts);
}

/* A NACKed DMA command must not leave its buffer for the next one */
static void test_dma_nack(void)
{
    const uint8_t stale[] = { 0, 0, 's', 't', 'a', 'l', 'e' };
    const uint8_t fresh[] = { 0, 0, 'f', 'r', 'e', 's', 'h' };
    uint8_t rx[5];
    QTestState *qts = qtest_init("-machine virt " EEPROM_ARGS);

    qtest_memwrite(qts, TEST_RAM, stale, sizeof(stale));
    qtest_memwrite(qts, TEST_RAM + 0x100, fresh, sizeof(fresh));
    se_write(qts, SE_GENI_DMA_MODE_EN, 1);

    se_write(qts, SE_I2C_TX_TRANS_LEN, sizeof(stale));
    i2c_cmd(qts, I2C_BASE, I2C_WRITE, NO_DEVICE_ADDR, 0);
    /* Nothing happens until there is data to send */
    g_assert_cmphex(se_read(qts, SE_GENI_M_IRQ_STATUS), ==, 0);
    dma_write(qts, TEST_RAM, sizeof(stale));
    g_assert_cmphex(se_read(qts, SE_GENI_M_IRQ_STATUS), ==, M_NACKED);
    g_assert_cmphex(se_read(qts, SE_DMA_TX_IRQ_STAT), ==, 0);

    i2c_cmd(qts, I2C_BASE, I2C_WRITE, EEPROM_ADDR, 0);
    g_assert_true(i2c_active(qts, I2C_BASE));
    dma_write(qts, TEST_RAM + 0x100, sizeof(fresh));
    g_assert_false(i2c_active(qts, I2C_BASE));

    se_write(qts, SE_GENI_DMA_MODE_EN, 0);
    eeprom_read(qts, I2C_BASE, 0, rx, sizeof(rx));
    g_assert_cmpmem(rx, sizeof(rx), fresh + 2, sizeof(rx));

    qtest_quit(qts);
}

static void test_dma_fault(void)
{
    QTestState *qts = qtest_init("-machine virt " EEPROM_ARGS);

    se_write(qts, SE_GENI_DMA_MODE_EN, 1);
    se_write(qts, SE_I2C_TX_TRANS_LEN, 32);
    i2c_cmd(qts, I2C_BASE, I2C_WRITE, EEPROM_ADDR, 0);
    se_write(qts, SE_DMA_TX_PTR_L, 0);
    se_write(qts, SE_DMA_TX_PTR_H, UINT32_MAX);
    se_write(qts, SE_DMA_TX_LEN, 32);
    g_assert_cmphex(se_read(qts, SE_DMA_TX_IRQ_STAT), ==, DMA_ERROR);
    g_assert_true(i2c_active(qts, I2C_BASE));
    se_write(qts, SE_GENI_M_CMD_CTRL, GENI_CMD_CANCEL);
    g_assert_false(i2c_active(qts, I2C_BASE));

    qtest_quit(qts);
}

/* Loading I2C firmware turns the UART's engine into an I2C controller */
static void test_load_firmware(void)
{
    const uint8_t tx[] = { 0, 0, 'f', 'w' };
    uint8_t rx[2];
    QTestState *qts = qtest_init("-machine virt "
                                 "-device at24c-eeprom,bus=i2c-bus.0,"
                                 "address=0x50,rom-size=512,address-size=2");

    g_assert_cmphex(qtest_readl(qts, UART_BASE + GENI_FW_REVISION_RO), ==,
                    UART_FW_REVISION);
    qtest_writel(qts, UART_BASE + SE_GENI_FW_REVISION, I2C_FW_REVISION);
    g_assert_cmphex(qtest_readl(qts, UART_BASE + GENI_FW_REVISION_RO), ==,
                    I2C_FW_REVISION);

    fifo_write(qts, UART_BASE, EEPROM_ADDR, tx, sizeof(tx), 0);
    eeprom_read(qts, UART_BASE, 0, rx, sizeof(rx));
    g_assert_cmpmem(rx, sizeof(rx), tx + 2, sizeof(rx));

    /* Reset brings back the firmware the machine started with */
    qtest_system_reset(qts);
    g_assert_cmphex(qtest_readl(qts, UART_BASE + GENI_FW_REVISION_RO), ==,
                    UART_FW_REVISION);

    qtest_quit(qts);
}

static void test_no_firmware(void)
{
    QTestState *qts = qtest_init("-machine virt "
                                 "-global qup-geni-se.protocol=none");

    g_assert_cmphex(qtest_readl(qts, UART_BASE + GENI_FW_REVISION_RO), ==,
                    0xff00);
    i2c_cmd(qts, UART_BASE, I2C_ADDR_ONLY, NO_DEVICE_ADDR, 0);
    g_assert_cmphex(qtest_readl(qts, UART_BASE + SE_GENI_M_IRQ_STATUS), ==,
                    0);
    /* The machine chose this engine's protocol itself */
    g_assert_cmphex(se_read(qts, GENI_FW_REVISION_RO), ==, I2C_FW_REVISION);

    qtest_quit(qts);
}

static QTestState *migrate(QTestState *src, const char *args)
{
    g_autofree char *dir = g_dir_make_tmp("qtest-qup-i2c-XXXXXX", NULL);
    g_autofree char *file = g_strdup_printf("%s/state", dir);
    g_autofree char *uri = g_strdup_printf("exec:cat > %s", file);
    QTestState *dst;

    g_assert_nonnull(dir);
    qtest_qmp_assert_success(src, "{'execute': 'migrate', 'arguments': "
                             "{'uri': %s}}", uri);
    for (int i = 0; i < 1000; i++) {
        QDict *rsp = qtest_qmp(src, "{'execute': 'query-migrate'}");
        const char *status = qdict_get_str(qdict_get_qdict(rsp, "return"),
                                           "status");
        bool done = !strcmp(status, "completed");

        g_assert_cmpstr(status, !=, "failed");
        qobject_unref(rsp);
        if (done) {
            break;
        }
        g_usleep(10000);
    }
    qtest_quit(src);

    dst = qtest_initf("%s -incoming 'exec:cat %s'", args, file);
    for (int i = 0; i < 1000; i++) {
        QDict *rsp = qtest_qmp(dst, "{'execute': 'query-status'}");
        const char *status = qdict_get_str(qdict_get_qdict(rsp, "return"),
                                           "status");
        bool done = strcmp(status, "inmigrate");

        qobject_unref(rsp);
        if (done) {
            break;
        }
        g_usleep(10000);
    }

    unlink(file);
    rmdir(dir);
    return dst;
}

/* Migrate between the two halves of a transaction, with the bus held */
static void test_migrate(void)
{
    const char *args = "-machine virt "
                       "-device tmp105,bus=i2c,address=0x48";
    /* The low temperature limit register, then its value */
    const uint8_t tx[] = { 0x02, 0x12, 0x30 };
    uint8_t rx[2];
    QTestState *qts = qtest_init(args);

    fifo_write(qts, I2C_BASE, TMP105_ADDR, tx, sizeof(tx), 0);

    /* The pointer write waits for its DMA buffer */
    qtest_memwrite(qts, TEST_RAM, tx, 1);
    se_write(qts, SE_GENI_DMA_MODE_EN, 1);
    se_write(qts, SE_I2C_TX_TRANS_LEN, 1);
    i2c_cmd(qts, I2C_BASE, I2C_WRITE, TMP105_ADDR, I2C_STOP_STRETCH);

    qts = migrate(qts, args);
    g_assert_true(i2c_active(qts, I2C_BASE));
    dma_write(qts, TEST_RAM, 1);
    g_assert_cmphex(se_read(qts, SE_GENI_M_IRQ_STATUS), ==, M_CMD_DONE);

    qts = migrate(qts, args);
    se_write(qts, SE_GENI_DMA_MODE_EN, 0);
    fifo_read(qts, I2C_BASE, TMP105_ADDR, rx, sizeof(rx), 0);
    g_assert_cmpmem(rx, sizeof(rx), tx + 1, sizeof(rx));

    qtest_quit(qts);
}

int main(int argc, char **argv)
{
    g_test_init(&argc, &argv, NULL);

    qtest_add_func("/qup-geni-i2c/fifo-write-read", test_fifo_write_read);
    qtest_add_func("/qup-geni-i2c/fifo-tx-watermark", test_fifo_tx_watermark);
    qtest_add_func("/qup-geni-i2c/fifo-rx-refill", test_fifo_rx_refill);
    qtest_add_func("/qup-geni-i2c/addr-nack", test_addr_nack);
    if (qtest_has_device("i2c-echo")) {
        qtest_add_func("/qup-geni-i2c/data-nack", test_data_nack);
    }
    qtest_add_func("/qup-geni-i2c/addr-only", test_addr_only);
    qtest_add_func("/qup-geni-i2c/cancel-abort", test_cancel_abort);
    qtest_add_func("/qup-geni-i2c/dma-write-read", test_dma_write_read);
    qtest_add_func("/qup-geni-i2c/dma-nack", test_dma_nack);
    qtest_add_func("/qup-geni-i2c/dma-fault", test_dma_fault);
    qtest_add_func("/qup-geni-i2c/load-firmware", test_load_firmware);
    qtest_add_func("/qup-geni-i2c/no-firmware", test_no_firmware);
    qtest_add_func("/qup-geni-i2c/migrate", test_migrate);

    return g_test_run();
}
