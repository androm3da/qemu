/*
 * Qualcomm QUP GENI serial engine: I2C controller protocol
 *
 * Commands complete as soon as the data they need can be moved: nothing
 * models the bus clock.
 *
 * Copyright (c) Qualcomm Technologies, Inc. and/or its subsidiaries.
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "qemu/log.h"
#include "hw/i2c/i2c.h"
#include "hw/misc/qup-geni-se-internal.h"
#include "migration/vmstate.h"

/* I2C specific registers */
#define SE_I2C_TX_TRANS_LEN             0x26c
#define SE_I2C_RX_TRANS_LEN             0x270
#define SE_I2C_SCL_COUNTERS             0x278

#define I2C_TRANS_LEN_MSK               0x00ffffffU

/* I2C M_CMD op codes */
#define I2C_WRITE                       0x1
#define I2C_READ                        0x2
#define I2C_ADDR_ONLY                   0x4
#define I2C_BUS_CLEAR                   0x6
#define I2C_STOP_ON_BUS                 0x7

/* I2C M_CMD parameters */
#define I2C_STOP_STRETCH                (1U << 2)
#define I2C_SLV_ADDR_SHFT               9
#define I2C_SLV_ADDR_MSK                0x7fU

/* The general purpose interrupt that reports a NACK */
#define M_GP_IRQ_NACK                   (1U << 10)

static bool qup_i2c_data_cmd(const QupGeniI2cRegs *i)
{
    return i->cmd == I2C_WRITE || i->cmd == I2C_READ;
}

/* Send a stop condition, if the bus is ours */
static void qup_i2c_release(QupGeniSeState *s)
{
    if (i2c_bus_busy(s->i2c.bus)) {
        i2c_end_transfer(s->i2c.bus);
    }
}

/* The FIFO status bits follow the state of the FIFOs */
static void qup_i2c_latch_irqs(QupGeniSeState *s)
{
    QupGeniSeRegs *r = &s->regs;
    QupGeniI2cRegs *i = &s->i2c.regs;
    uint32_t status = 0;

    if (i->cmd == I2C_WRITE && !r->dma_mode_enabled && i->remaining > 0 &&
        r->geni_tx_watermark > 0) {
        status |= M_TX_FIFO_WATERMARK;
    }
    if (r->geni_rx_watermark > 0 && r->rx_fifo_len >= r->geni_rx_watermark) {
        status |= M_RX_FIFO_WATERMARK;
    }
    /* The end of the data is in the FIFO */
    if (r->rx_fifo_len > 0 && i->cmd != I2C_READ) {
        status |= M_RX_FIFO_LAST;
    }

    r->geni_m_irq_status &= ~(M_TX_FIFO_WATERMARK | M_RX_FIFO_WATERMARK |
                              M_RX_FIFO_LAST);
    r->geni_m_irq_status |= status;
}

/* End the current command, setting @status in M_IRQ_STATUS */
static void qup_i2c_finish(QupGeniSeState *s, uint32_t status)
{
    s->i2c.regs.cmd = 0;
    s->i2c.regs.remaining = 0;
    qup_geni_se_m_cmd_done(&s->regs, status);
    qup_i2c_latch_irqs(s);
}

static void qup_i2c_complete(QupGeniSeState *s)
{
    if (!s->i2c.regs.stretch) {
        qup_i2c_release(s);
    }
    qup_i2c_finish(s, M_CMD_DONE);
}

/* Give up on the current command and whatever it was moving */
static void qup_i2c_stop_cmd(QupGeniSeState *s, uint32_t status)
{
    qup_i2c_release(s);
    qup_geni_se_rx_flush(&s->regs);
    s->regs.dma_tx.armed = false;
    s->regs.dma_rx.armed = false;
    qup_i2c_finish(s, status);
}

static void qup_i2c_nack(QupGeniSeState *s)
{
    qup_i2c_stop_cmd(s, M_CMD_FAILURE | M_GP_IRQ_NACK | M_CMD_DONE);
}

/* Put a start or repeated start and the address on the bus */
static bool qup_i2c_address(QupGeniSeState *s, bool is_recv)
{
    return !i2c_start_transfer(s->i2c.bus, s->i2c.regs.address, is_recv);
}

static void qup_i2c_m_cmd(QupGeniSeState *s, uint32_t opcode, uint32_t value)
{
    QupGeniSeRegs *r = &s->regs;
    QupGeniI2cRegs *i = &s->i2c.regs;
    uint8_t address = (value >> I2C_SLV_ADDR_SHFT) & I2C_SLV_ADDR_MSK;

    if (i->cmd) {
        r->geni_m_irq_status |= M_CMD_OVERRUN;
        return;
    }

    /* A repeated start cannot change which device the bus is talking to */
    if (address != i->address) {
        qup_i2c_release(s);
    }
    qup_geni_se_rx_flush(r);
    i->address = address;
    i->stretch = value & I2C_STOP_STRETCH;
    i->addressed = false;
    /* The count of data bytes that reached the bus */
    r->geni_m_gp_length = 0;

    switch (opcode) {
    case I2C_WRITE:
        i->remaining = i->tx_trans_len;
        break;
    case I2C_READ:
        i->remaining = i->rx_trans_len;
        break;
    case I2C_ADDR_ONLY:
        if (qup_i2c_address(s, false)) {
            qup_i2c_complete(s);
        } else {
            qup_i2c_nack(s);
        }
        return;
    case I2C_BUS_CLEAR:
    case I2C_STOP_ON_BUS:
        qup_i2c_release(s);
        qup_i2c_finish(s, M_CMD_DONE);
        return;
    default:
        qemu_log_mask(LOG_UNIMP,
                      "qup-geni-se: unsupported I2C command opcode 0x%"
                      PRIx32 "\n", opcode);
        qup_i2c_stop_cmd(s, M_ILLEGAL_CMD | M_CMD_FAILURE | M_CMD_DONE);
        return;
    }

    i->cmd = opcode;
    r->geni_status |= M_GENI_CMD_ACTIVE;
}

/* Read from the bus for as long as the command and the RX FIFO have room */
static void qup_i2c_fill_rx(QupGeniSeState *s)
{
    QupGeniSeRegs *r = &s->regs;
    QupGeniI2cRegs *i = &s->i2c.regs;

    while (i->remaining > 0 && qup_geni_se_rx_room(r) > 0) {
        qup_geni_se_rx_push_byte(r, i2c_recv(s->i2c.bus));
        i->remaining--;
        r->geni_m_gp_length++;
    }
}

/*
 * The DMA helpers below re-check the command and the DMA after each access
 * to guest memory, which may have written to this device's registers.
 */
static void qup_i2c_dma_tx(QupGeniSeState *s)
{
    QupGeniSeRegs *r = &s->regs;
    QupGeniI2cRegs *i = &s->i2c.regs;
    QupGeniSeDma *dma = &r->dma_tx;
    uint8_t buf[DMA_CHUNK_SIZE];

    while (i->cmd == I2C_WRITE && dma->armed) {
        hwaddr addr = qup_geni_se_dma_addr(dma) + dma->done;
        size_t count = MIN(MIN(dma->len - dma->done, i->remaining),
                           DMA_CHUNK_SIZE);
        bool ok;

        if (count == 0) {
            qup_geni_se_dma_finish(dma, true);
            return;
        }

        ok = qup_geni_se_dma_read(s, addr, buf, count);
        if (i->cmd != I2C_WRITE || !dma->armed) {
            return;
        }
        if (!ok) {
            qup_geni_se_dma_finish(dma, false);
            return;
        }

        for (size_t n = 0; n < count; n++) {
            r->geni_m_gp_length++;
            if (i2c_send(s->i2c.bus, buf[n])) {
                qup_i2c_nack(s);
                return;
            }
            i->remaining--;
            dma->done++;
        }
    }
}

static void qup_i2c_dma_rx(QupGeniSeState *s)
{
    QupGeniSeRegs *r = &s->regs;
    QupGeniI2cRegs *i = &s->i2c.regs;
    QupGeniSeDma *dma = &r->dma_rx;
    uint8_t buf[DMA_CHUNK_SIZE];

    while (i->cmd == I2C_READ && dma->armed) {
        hwaddr addr = qup_geni_se_dma_addr(dma) + dma->done;
        size_t count = MIN(MIN(dma->len - dma->done, i->remaining),
                           DMA_CHUNK_SIZE);
        bool ok;

        if (count == 0) {
            qup_geni_se_dma_finish(dma, true);
            return;
        }

        for (size_t n = 0; n < count; n++) {
            buf[n] = i2c_recv(s->i2c.bus);
        }
        ok = qup_geni_se_dma_write(s, addr, buf, count);
        if (i->cmd != I2C_READ || !dma->armed) {
            return;
        }
        if (!ok) {
            qup_geni_se_dma_finish(dma, false);
            return;
        }

        dma->done += count;
        i->remaining -= count;
        r->geni_m_gp_length += count;
    }
}

static void qup_i2c_dma(QupGeniSeState *s)
{
    qup_i2c_dma_tx(s);
    qup_i2c_dma_rx(s);
}

/*
 * Software programs DMA after it issues the command, and reuses neither on
 * failure.  Wait for the DMA before putting anything on the bus, so that a
 * NACK cannot leave a stale buffer armed for the next command.
 */
static bool qup_i2c_waiting_for_dma(const QupGeniSeState *s)
{
    const QupGeniI2cRegs *i = &s->i2c.regs;

    if (!s->regs.dma_mode_enabled || i->remaining == 0) {
        return false;
    }
    return i->cmd == I2C_WRITE ? !s->regs.dma_tx.armed
                               : !s->regs.dma_rx.armed;
}

/* Make whatever progress the current command can */
static void qup_i2c_run(QupGeniSeState *s)
{
    QupGeniI2cRegs *i = &s->i2c.regs;

    if (!qup_i2c_data_cmd(i)) {
        return;
    }
    if (qup_i2c_waiting_for_dma(s)) {
        return;
    }
    if (!i->addressed) {
        if (!qup_i2c_address(s, i->cmd == I2C_READ)) {
            qup_i2c_nack(s);
            return;
        }
        i->addressed = true;
    }
    if (s->regs.dma_mode_enabled) {
        if (!qup_geni_se_run_dma(s, qup_i2c_dma)) {
            return;
        }
    } else if (i->cmd == I2C_READ) {
        qup_i2c_fill_rx(s);
    }
    /* A NACK ends the command inside the data movers */
    if (qup_i2c_data_cmd(i) && i->remaining == 0) {
        qup_i2c_complete(s);
    }
}

static void qup_i2c_run_and_latch(QupGeniSeState *s)
{
    qup_i2c_run(s);
    qup_i2c_latch_irqs(s);
}

static void qup_i2c_tx_fifo_write(QupGeniSeState *s, uint32_t word)
{
    QupGeniI2cRegs *i = &s->i2c.regs;
    uint8_t data[BYTES_PER_FIFO_WORD];
    uint32_t len;

    if (i->cmd != I2C_WRITE || s->regs.dma_mode_enabled) {
        qemu_log_mask(LOG_GUEST_ERROR,
                      "qup-geni-se: TX FIFO write with no I2C FIFO write "
                      "command active\n");
        return;
    }

    stl_le_p(data, word);
    len = MIN(i->remaining, BYTES_PER_FIFO_WORD);
    for (uint32_t n = 0; n < len; n++) {
        s->regs.geni_m_gp_length++;
        if (i2c_send(s->i2c.bus, data[n])) {
            qup_i2c_nack(s);
            return;
        }
        i->remaining--;
    }
    if (i->remaining == 0) {
        qup_i2c_complete(s);
    } else {
        qup_i2c_latch_irqs(s);
    }
}

static bool qup_i2c_read(QupGeniSeState *s, hwaddr offset, uint32_t *value)
{
    QupGeniI2cRegs *i = &s->i2c.regs;

    switch (offset) {
    case SE_I2C_TX_TRANS_LEN:
        *value = i->tx_trans_len;
        break;
    case SE_I2C_RX_TRANS_LEN:
        *value = i->rx_trans_len;
        break;
    case SE_I2C_SCL_COUNTERS:
        *value = i->scl_counters;
        break;
    default:
        return false;
    }
    return true;
}

static bool qup_i2c_write(QupGeniSeState *s, hwaddr offset, uint32_t value)
{
    QupGeniI2cRegs *i = &s->i2c.regs;

    switch (offset) {
    case SE_I2C_TX_TRANS_LEN:
        i->tx_trans_len = value & I2C_TRANS_LEN_MSK;
        break;
    case SE_I2C_RX_TRANS_LEN:
        i->rx_trans_len = value & I2C_TRANS_LEN_MSK;
        break;
    case SE_I2C_SCL_COUNTERS:
        i->scl_counters = value;
        break;
    default:
        return false;
    }
    return true;
}

static void qup_i2c_reset(QupGeniSeState *s)
{
    memset(&s->i2c.regs, 0, sizeof(s->i2c.regs));
}

static void qup_i2c_stop(QupGeniSeState *s)
{
    qup_i2c_release(s);
    s->i2c.regs.cmd = 0;
    s->i2c.regs.remaining = 0;
}

static bool qup_i2c_post_load(QupGeniSeState *s)
{
    return s->i2c.regs.address <= I2C_SLV_ADDR_MSK;
}

static bool qup_i2c_needed(void *opaque)
{
    QupGeniSeState *s = opaque;

    return ((s->regs.fw_revision & FW_REV_PROTOCOL_MSK) >>
            FW_REV_PROTOCOL_SHFT) == GENI_SE_I2C;
}

static const VMStateDescription vmstate_qup_geni_i2c_regs = {
    .name = "qup_geni_se/i2c/regs",
    .version_id = 1,
    .minimum_version_id = 1,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT32(tx_trans_len, QupGeniI2cRegs),
        VMSTATE_UINT32(rx_trans_len, QupGeniI2cRegs),
        VMSTATE_UINT32(scl_counters, QupGeniI2cRegs),
        VMSTATE_UINT32(cmd, QupGeniI2cRegs),
        VMSTATE_UINT32(remaining, QupGeniI2cRegs),
        VMSTATE_UINT8(address, QupGeniI2cRegs),
        VMSTATE_BOOL(stretch, QupGeniI2cRegs),
        VMSTATE_BOOL(addressed, QupGeniI2cRegs),
        VMSTATE_END_OF_LIST()
    },
};

const VMStateDescription vmstate_qup_geni_i2c = {
    .name = "qup_geni_se/i2c",
    .version_id = 1,
    .minimum_version_id = 1,
    .needed = qup_i2c_needed,
    .fields = (const VMStateField[]) {
        VMSTATE_STRUCT(i2c.regs, QupGeniSeState, 1,
                       vmstate_qup_geni_i2c_regs, QupGeniI2cRegs),
        VMSTATE_END_OF_LIST()
    },
};

const QupGeniSeProtocol qup_geni_i2c_protocol = {
    .read = qup_i2c_read,
    .write = qup_i2c_write,
    .reset = qup_i2c_reset,
    .latch_irqs = qup_i2c_latch_irqs,
    .m_cmd = qup_i2c_m_cmd,
    .tx_fifo_write = qup_i2c_tx_fifo_write,
    .stop = qup_i2c_stop,
    .rx_popped = qup_i2c_run_and_latch,
    .rx_watermark_changed = qup_i2c_latch_irqs,
    .run = qup_i2c_run_and_latch,
    .m_stop = qup_i2c_stop_cmd,
    .post_load = qup_i2c_post_load,
};
