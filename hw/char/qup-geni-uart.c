/*
 * Qualcomm QUP GENI UART device model
 *
 * This is the C implementation.  It is built when QEMU is configured
 * without Rust support; rust/hw/char/qup_geni_uart/ is the equivalent
 * implementation for builds with Rust.  The two share the QOM type name,
 * the register behavior and the migration stream.
 *
 * Copyright (c) Qualcomm Technologies, Inc. and/or its subsidiaries.
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "qemu/log.h"
#include "qemu/module.h"
#include "qapi/error.h"
#include "chardev/char-fe.h"
#include "chardev/char.h"
#include "hw/core/irq.h"
#include "hw/core/qdev-properties.h"
#include "hw/core/qdev-properties-system.h"
#include "hw/core/resettable.h"
#include "hw/core/sysbus.h"
#include "hw/char/qup-geni-uart.h"
#include "migration/vmstate.h"
#include "qom/object.h"
#include "system/address-spaces.h"
#include "system/memory.h"

/* Common SE registers */
#define GENI_FORCE_DEFAULT              0x020
#define GENI_OUTPUT_CTRL                0x024
#define SE_GENI_STATUS                  0x040
#define GENI_SER_M_CLK_CFG              0x048
#define GENI_SER_S_CLK_CFG              0x04c
#define GENI_IF_DISABLE_RO              0x064
#define GENI_FW_REVISION_RO             0x068
#define SE_GENI_CLK_SEL                 0x07c
#define SE_GENI_CFG_SEQ_START           0x084
#define SE_GENI_DMA_MODE_EN             0x258
#define SE_GENI_TX_PACKING_CFG0         0x260
#define SE_GENI_TX_PACKING_CFG1         0x264
#define SE_GENI_RX_PACKING_CFG0         0x284
#define SE_GENI_RX_PACKING_CFG1         0x288
#define SE_GENI_M_CMD0                  0x600
#define SE_GENI_M_CMD_CTRL_REG          0x604
#define SE_GENI_M_IRQ_STATUS            0x610
#define SE_GENI_M_IRQ_EN                0x614
#define SE_GENI_M_IRQ_CLEAR             0x618
#define SE_GENI_M_IRQ_EN_SET            0x61c
#define SE_GENI_M_IRQ_EN_CLEAR          0x620
#define SE_GENI_S_CMD0                  0x630
#define SE_GENI_S_CMD_CTRL_REG          0x634
#define SE_GENI_S_IRQ_STATUS            0x640
#define SE_GENI_S_IRQ_EN                0x644
#define SE_GENI_S_IRQ_CLEAR             0x648
#define SE_GENI_S_IRQ_EN_SET            0x64c
#define SE_GENI_S_IRQ_EN_CLEAR          0x650
#define SE_GENI_TX_FIFO_N               0x700
#define SE_GENI_RX_FIFO_N               0x780
#define SE_GENI_TX_FIFO_STATUS          0x800
#define SE_GENI_RX_FIFO_STATUS          0x804
#define SE_GENI_TX_WATERMARK_REG        0x80c
#define SE_GENI_RX_WATERMARK_REG        0x810
#define SE_GENI_RX_RFR_WATERMARK_REG    0x814
#define SE_GENI_IOS                     0x908
#define SE_GENI_M_GP_LENGTH             0x910
#define SE_GENI_S_GP_LENGTH             0x914
#define SE_GSI_EVENT_EN                 0xe18
#define SE_IRQ_EN                       0xe1c
#define SE_HW_PARAM0                    0xe24
#define SE_HW_PARAM1                    0xe28

/* DMA registers */
#define SE_DMA_TX_PTR_L                 0xc30
#define SE_DMA_TX_PTR_H                 0xc34
#define SE_DMA_TX_ATTR                  0xc38
#define SE_DMA_TX_LEN                   0xc3c
#define SE_DMA_TX_IRQ_STAT              0xc40
#define SE_DMA_TX_IRQ_CLR               0xc44
#define SE_DMA_TX_IRQ_EN                0xc48
#define SE_DMA_TX_IRQ_EN_SET            0xc4c
#define SE_DMA_TX_IRQ_EN_CLR            0xc50
#define SE_DMA_TX_FSM_RST               0xc58
#define SE_DMA_RX_PTR_L                 0xd30
#define SE_DMA_RX_PTR_H                 0xd34
#define SE_DMA_RX_ATTR                  0xd38
#define SE_DMA_RX_LEN                   0xd3c
#define SE_DMA_RX_IRQ_STAT              0xd40
#define SE_DMA_RX_IRQ_CLR               0xd44
#define SE_DMA_RX_IRQ_EN                0xd48
#define SE_DMA_RX_IRQ_EN_SET            0xd4c
#define SE_DMA_RX_IRQ_EN_CLR            0xd50
#define SE_DMA_RX_LEN_IN                0xd54
#define SE_DMA_RX_FSM_RST               0xd58

/* UART specific registers */
#define SE_UART_LOOPBACK_CFG            0x22c
#define SE_UART_IO_MACRO_CTRL           0x240
#define SE_UART_TX_TRANS_CFG            0x25c
#define SE_UART_TX_WORD_LEN             0x268
#define SE_UART_TX_STOP_BIT_LEN         0x26c
#define SE_UART_TX_TRANS_LEN            0x270
#define SE_UART_RX_TRANS_CFG            0x280
#define SE_UART_RX_WORD_LEN             0x28c
#define SE_UART_RX_STALE_CNT            0x294
#define SE_UART_TX_PARITY_CFG           0x2a4
#define SE_UART_RX_PARITY_CFG           0x2a8
#define SE_UART_MANUAL_RFR              0x2ac

/* Status register fields */
#define M_GENI_CMD_ACTIVE               (1U << 0)
#define S_GENI_CMD_ACTIVE               (1U << 12)

/* GENI_M_CMD_CTRL_REG / GENI_S_CMD_CTRL_REG fields */
#define GENI_CMD_ABORT                  (1U << 1)
#define GENI_CMD_CANCEL                 (1U << 2)

/* FW revision fields */
#define FW_REV_PROTOCOL_SHFT            8

/* Protocol constants */
#define GENI_SE_UART                    2

/* M_CMD0 / S_CMD0 fields */
#define M_OPCODE_MSK                    0xf8000000U
#define M_OPCODE_SHFT                   27

/* UART M_CMD op codes */
#define UART_START_TX                   0x1
#define UART_ABORT                      0x2

/* UART S_CMD op codes */
#define UART_START_READ                 0x1
#define UART_ABORT_READ                 0x2

/* Main sequencer interrupt bits (IRQ_STATUS, IRQ_EN and IRQ_CLEAR) */
#define M_CMD_DONE                      (1U << 0)
#define M_CMD_CANCEL                    (1U << 4)
#define M_CMD_ABORT                     (1U << 5)
#define M_TX_FIFO_WATERMARK             (1U << 30)

/* Secondary sequencer interrupt bits */
#define S_CMD_DONE                      (1U << 0)
#define S_CMD_CANCEL                    (1U << 4)
#define S_CMD_ABORT                     (1U << 5)
#define S_RX_FIFO_WR_ERR                (1U << 25)
#define S_RX_FIFO_WATERMARK             (1U << 26)
#define S_RX_FIFO_LAST                  (1U << 27)

/* RX FIFO status fields */
#define RX_LAST                         (1U << 31)
#define RX_LAST_BYTE_VALID_MSK          0x70000000U
#define RX_LAST_BYTE_VALID_SHFT         28
#define RX_FIFO_WC_MSK                  0x01ffffffU

/* Hardware parameter register fields */
#define TX_FIFO_WIDTH_SHFT              24
#define TX_FIFO_DEPTH_SHFT              16
#define RX_FIFO_WIDTH_SHFT              24
#define RX_FIFO_DEPTH_SHFT              16

#define BYTES_PER_FIFO_WORD             4
#define UART_FIFO_DEPTH_WORDS           64
#define UART_FIFO_WIDTH_BITS            32
#define STALE_TIMEOUT                   160
#define DEF_TX_WM                       2
#define UART_RX_WM                      2

#define DMA_DONE                        (1U << 0)
#define DMA_EOT                         (1U << 1)
#define DMA_AHB_ERR                     (1U << 2)
#define DMA_RESET_DONE                  (1U << 3)

#define QUP_FIFO_DEPTH                  UART_FIFO_DEPTH_WORDS
#define TX_QUEUE_BYTES                  (UART_FIFO_DEPTH_WORDS * \
                                         BYTES_PER_FIFO_WORD)
#define DMA_CHUNK_SIZE                  4096

/*
 * Chunks of TX DMA to move before yielding to the main loop, so that a large
 * transfer does not hold the BQL for its whole length.
 */
#define DMA_TX_CHUNKS_PER_RUN           64

typedef struct QupGeniUartRegs {
    uint32_t geni_status;
    uint32_t geni_m_cmd0;
    uint32_t geni_m_irq_status;
    uint32_t geni_m_irq_en;
    uint32_t geni_s_cmd0;
    uint32_t geni_s_irq_status;
    uint32_t geni_s_irq_en;
    uint32_t geni_tx_watermark;
    uint32_t geni_rx_watermark;
    uint32_t geni_rx_rfr_watermark;
    uint32_t geni_m_gp_length;
    uint32_t geni_s_gp_length;
    uint32_t geni_tx_packing_cfg0;
    uint32_t geni_tx_packing_cfg1;
    uint32_t geni_rx_packing_cfg0;
    uint32_t geni_rx_packing_cfg1;

    uint32_t uart_tx_trans_cfg;
    uint32_t uart_rx_trans_cfg;
    uint32_t uart_tx_word_len;
    uint32_t uart_rx_word_len;
    uint32_t uart_tx_stop_bit_len;
    uint32_t uart_rx_stale_cnt;
    uint32_t uart_tx_parity_cfg;
    uint32_t uart_rx_parity_cfg;
    uint32_t uart_loopback_cfg;
    uint32_t uart_io_macro_ctrl;
    uint32_t uart_manual_rfr;
    uint32_t uart_tx_trans_len;

    /* Bytes written to the TX FIFO that the backend has not accepted yet */
    uint8_t tx_pending[TX_QUEUE_BYTES];
    uint32_t tx_pending_len;
    uint32_t rx_fifo[QUP_FIFO_DEPTH];
    uint32_t rx_fifo_len;
    /* Valid bytes in the final RX FIFO word; 0 means the word is full */
    uint32_t rx_last_byte_cnt;
    /* Set once the guest observes the size of a short final word */
    bool rx_tail_closed;
    uint32_t tx_remaining;

    uint32_t dma_tx_ptr_l;
    uint32_t dma_tx_ptr_h;
    uint32_t dma_tx_attr;
    uint32_t dma_tx_len;
    uint32_t dma_tx_sent;
    uint32_t dma_tx_irq_en;
    uint32_t dma_tx_irq_stat;
    uint32_t dma_rx_ptr_l;
    uint32_t dma_rx_ptr_h;
    uint32_t dma_rx_attr;
    uint32_t dma_rx_len;
    uint32_t dma_rx_len_in;
    uint32_t dma_rx_irq_en;
    uint32_t dma_rx_irq_stat;

    bool tx_enabled;
    bool rx_enabled;
    bool dma_mode_enabled;
    /* A TX DMA may be configured before its TX command is started */
    bool dma_tx_armed;
    bool dma_tx_active;
    bool dma_rx_active;
} QupGeniUartRegs;

struct QupGeniUartState {
    SysBusDevice parent_obj;

    MemoryRegion iomem;
    CharFrontend chr;
    QupGeniUartRegs regs;
    qemu_irq irq;
    guint tx_watch;

    /* The region DMA goes through; system memory unless set by the board */
    MemoryRegion *dma_mr;
    AddressSpace dma_as;
    bool dma_as_ready;
    /* Prevent DMA to this device's MMIO from recursively starting TX DMA */
    bool dma_tx_busy;
};

OBJECT_DECLARE_SIMPLE_TYPE(QupGeniUartState, QUP_GENI_UART)

/* A negative result is an errno: -EAGAIN if the backend would block */
static int qup_chr_write(QupGeniUartState *s, const uint8_t *buf, int len)
{
    int ret = qemu_chr_fe_write(&s->chr, buf, len);

    return ret < 0 ? -errno : ret;
}

static void qup_update_irq(QupGeniUartState *s)
{
    QupGeniUartRegs *r = &s->regs;
    bool active = (r->geni_m_irq_status & r->geni_m_irq_en) ||
                  (r->geni_s_irq_status & r->geni_s_irq_en) ||
                  (r->dma_tx_irq_stat & r->dma_tx_irq_en) ||
                  (r->dma_rx_irq_stat & r->dma_rx_irq_en);

    qemu_set_irq(s->irq, active);
}

static uint32_t qup_tx_pending_words(const QupGeniUartRegs *r)
{
    return DIV_ROUND_UP(r->tx_pending_len, BYTES_PER_FIFO_WORD);
}

/*
 * The TX FIFO holds only what the backend has not accepted yet, so the
 * watermark is reached while fewer words than the threshold are queued.
 */
static void qup_tx_watermark_latch(QupGeniUartRegs *r)
{
    if (r->geni_tx_watermark > qup_tx_pending_words(r)) {
        r->geni_m_irq_status |= M_TX_FIFO_WATERMARK;
    } else {
        r->geni_m_irq_status &= ~M_TX_FIFO_WATERMARK;
    }
}

static void qup_tx_queue(QupGeniUartRegs *r, const uint8_t *data, size_t len)
{
    size_t n = MIN(len, TX_QUEUE_BYTES - r->tx_pending_len);

    memcpy(&r->tx_pending[r->tx_pending_len], data, n);
    r->tx_pending_len += n;
    if (n < len) {
        qemu_log_mask(LOG_GUEST_ERROR,
                      "QUP GENI UART: TX FIFO overflow, %zu bytes dropped\n",
                      len - n);
    }
}

/*
 * A FIFO write cannot wait for a blocked backend while holding the BQL, so
 * keep what the backend refuses until it becomes writable again.
 */
static void qup_tx_send(QupGeniUartState *s, const uint8_t *data, size_t len)
{
    QupGeniUartRegs *r = &s->regs;
    size_t sent = 0;

    if (r->tx_pending_len == 0) {
        int ret = qup_chr_write(s, data, len);

        if (ret == 0) {
            /* Without a backend nothing would ever drain the queue */
            return;
        } else if (ret > 0) {
            sent = ret;
        } else if (ret != -EAGAIN) {
            return;
        }
    }
    qup_tx_queue(r, data + sent, len - sent);
}

static void qup_tx_flush(QupGeniUartState *s)
{
    QupGeniUartRegs *r = &s->regs;

    while (r->tx_pending_len > 0) {
        uint32_t len = r->tx_pending_len;
        int ret = qup_chr_write(s, r->tx_pending, len);

        if (ret > 0) {
            memmove(r->tx_pending, r->tx_pending + ret, len - ret);
            r->tx_pending_len -= ret;
        } else if (ret == -EAGAIN) {
            break;
        } else {
            r->tx_pending_len = 0;
        }
    }
    qup_tx_watermark_latch(r);
}

static void qup_clear_tx_watch(QupGeniUartState *s)
{
    Chardev *chr = qemu_chr_fe_get_driver(&s->chr);
    guint tag = s->tx_watch;

    s->tx_watch = 0;
    if (!tag || !chr) {
        return;
    }
    /*
     * Look the source up: the backend may already have torn it down, and
     * it may be attached to a context other than the default one.
     */
    GSource *src = g_main_context_find_source_by_id(chr->gcontext, tag);
    if (src) {
        g_source_destroy(src);
    }
}

static gboolean qup_tx_ready(void *do_not_use, GIOCondition cond, void *opaque);
static void qup_run_dma_tx(QupGeniUartState *s);

/* Returns false if the backend cannot report writability */
static bool qup_arm_tx_watch(QupGeniUartState *s)
{
    if (!s->tx_watch) {
        s->tx_watch = qemu_chr_fe_add_watch(&s->chr, G_IO_OUT | G_IO_HUP,
                                            qup_tx_ready, s);
    }
    return s->tx_watch != 0;
}

static void qup_update_tx_watch(QupGeniUartState *s)
{
    QupGeniUartRegs *r = &s->regs;
    bool wanted = r->tx_pending_len > 0 ||
                  (r->dma_tx_active && !(r->uart_loopback_cfg & 1));

    if (!wanted) {
        qup_clear_tx_watch(s);
        return;
    }
    if (qup_arm_tx_watch(s)) {
        return;
    }

    /* Such a backend, for instance UDP, is lossy anyway */
    if (r->tx_pending_len > 0) {
        qemu_log_mask(LOG_UNIMP,
                      "QUP GENI UART: backend cannot report writability, "
                      "dropping %u queued TX bytes\n", r->tx_pending_len);
        r->tx_pending_len = 0;
        qup_tx_watermark_latch(r);
        qup_update_irq(s);
    }
}

static gboolean qup_tx_ready(void *do_not_use, GIOCondition cond, void *opaque)
{
    QupGeniUartState *s = opaque;

    s->tx_watch = 0;
    qup_tx_flush(s);
    qup_update_irq(s);
    qup_run_dma_tx(s);
    qup_update_irq(s);
    qup_update_tx_watch(s);
    return G_SOURCE_REMOVE;
}

static void qup_dma_tx_stop(QupGeniUartRegs *r)
{
    r->dma_tx_armed = false;
    r->dma_tx_active = false;
}

static uint64_t qup_dma_rx_addr(const QupGeniUartRegs *r)
{
    return ((uint64_t)r->dma_rx_ptr_h << 32) | r->dma_rx_ptr_l;
}

static void qup_dma_rx_finish(QupGeniUartRegs *r, size_t len, bool ok)
{
    r->dma_rx_active = false;
    if (ok) {
        r->dma_rx_len_in = len;
        r->dma_rx_irq_stat |= DMA_DONE;
    } else {
        r->dma_rx_irq_stat |= DMA_AHB_ERR;
    }
}

static void qup_m_cmd_stop(QupGeniUartRegs *r, uint32_t irq)
{
    r->geni_status &= ~M_GENI_CMD_ACTIVE;
    r->tx_enabled = false;
    qup_dma_tx_stop(r);
    r->tx_remaining = 0;
    r->geni_m_irq_status |= irq;
}

static void qup_s_cmd_stop(QupGeniUartRegs *r, uint32_t irq)
{
    r->geni_status &= ~S_GENI_CMD_ACTIVE;
    r->rx_enabled = false;
    r->dma_rx_active = false;
    r->rx_fifo_len = 0;
    r->rx_last_byte_cnt = 0;
    r->rx_tail_closed = false;
    r->geni_s_irq_status &= ~(S_RX_FIFO_WATERMARK | S_RX_FIFO_LAST);
    r->geni_s_irq_status |= irq;
}

/*
 * RX_LAST_BYTE_VALID can describe only the last FIFO word, so fill a
 * partial word before appending another one.
 */
static bool qup_rx_push_byte(QupGeniUartRegs *r, uint8_t byte)
{
    if (r->rx_last_byte_cnt > 0 && r->rx_fifo_len > 0) {
        if (r->rx_tail_closed) {
            return false;
        }
        r->rx_fifo[r->rx_fifo_len - 1] |= (uint32_t)byte
                                          << (r->rx_last_byte_cnt * 8);
        r->rx_last_byte_cnt = (r->rx_last_byte_cnt + 1) % BYTES_PER_FIFO_WORD;
        return true;
    }
    if (r->rx_fifo_len >= QUP_FIFO_DEPTH) {
        return false;
    }
    r->rx_fifo[r->rx_fifo_len++] = byte;
    r->rx_last_byte_cnt = 1;
    return true;
}

static void qup_rx_data_pushed(QupGeniUartRegs *r)
{
    if (r->geni_rx_watermark > 0 && r->rx_fifo_len >= r->geni_rx_watermark) {
        r->geni_s_irq_status |= S_RX_FIFO_WATERMARK;
    }
    if (r->rx_last_byte_cnt > 0) {
        r->geni_s_irq_status |= S_RX_FIFO_LAST;
    }
}

static bool qup_dma_read(QupGeniUartState *s, uint64_t addr, uint8_t *buf,
                         size_t len)
{
    return address_space_read(&s->dma_as, addr, MEMTXATTRS_UNSPECIFIED,
                              buf, len) == MEMTX_OK;
}

static bool qup_dma_write(QupGeniUartState *s, uint64_t addr,
                          const uint8_t *data, size_t len)
{
    return address_space_write(&s->dma_as, addr, MEMTXATTRS_UNSPECIFIED,
                               data, len) == MEMTX_OK;
}

/*
 * Complete RX DMA on each delivery, as if the stale timeout expired.  The
 * target may be this device, so no register state is held across the access.
 */
static void qup_dma_rx_deliver(QupGeniUartState *s, const uint8_t *data,
                               size_t len)
{
    QupGeniUartRegs *r = &s->regs;
    uint64_t addr;
    bool ok;

    r->dma_rx_active = false;
    len = MIN(len, r->dma_rx_len);
    addr = qup_dma_rx_addr(r);

    ok = qup_dma_write(s, addr, data, len);
    qup_dma_rx_finish(r, len, ok);
}

/*
 * Plan the next chunk of TX DMA.  Guest memory may map this device, so the
 * caller performs the access and then re-checks the state.
 */
static bool qup_dma_tx_plan(QupGeniUartRegs *r, uint64_t *addr, size_t *count)
{
    uint32_t len = MIN(r->dma_tx_len, r->uart_tx_trans_len);
    uint64_t base;
    size_t n;

    if (!r->dma_tx_active) {
        return false;
    }
    if (r->dma_tx_sent >= len) {
        qup_dma_tx_stop(r);
        r->dma_tx_irq_stat |= DMA_DONE;
        if (r->tx_remaining == 0) {
            r->tx_enabled = false;
            r->geni_status &= ~M_GENI_CMD_ACTIVE;
            r->geni_m_irq_status |= M_CMD_DONE;
        }
        return false;
    }

    n = MIN(len - r->dma_tx_sent, DMA_CHUNK_SIZE);
    if ((r->uart_loopback_cfg & 1) && r->rx_enabled) {
        if (!r->dma_rx_active) {
            return false;
        }
        n = MIN(n, r->dma_rx_len);
    }
    base = ((uint64_t)r->dma_tx_ptr_h << 32) | r->dma_tx_ptr_l;
    if (base + r->dma_tx_sent < base) {
        r->dma_tx_irq_stat |= DMA_AHB_ERR;
        qup_dma_tx_stop(r);
        return false;
    }
    if (n == 0) {
        return false;
    }
    *addr = base + r->dma_tx_sent;
    *count = n;
    return true;
}

static void qup_run_dma_tx_chunks(QupGeniUartState *s)
{
    QupGeniUartRegs *r = &s->regs;
    uint8_t buf[DMA_CHUNK_SIZE];
    uint32_t budget = DMA_TX_CHUNKS_PER_RUN;

    for (;;) {
        uint64_t addr;
        size_t count;
        size_t sent;
        bool ok;

        if (budget == 0) {
            /*
             * Resume from the main loop.  Without a source to wake us keep
             * going rather than stall the transfer.
             */
            if (qup_arm_tx_watch(s)) {
                break;
            }
            budget = DMA_TX_CHUNKS_PER_RUN;
        }
        budget--;

        if (!qup_dma_tx_plan(r, &addr, &count)) {
            break;
        }
        ok = qup_dma_read(s, addr, buf, count);

        if (!r->dma_tx_active) {
            break;
        }
        if (!ok) {
            r->dma_tx_irq_stat |= DMA_AHB_ERR;
            qup_dma_tx_stop(r);
            break;
        }

        if (r->uart_loopback_cfg & 1) {
            if (r->rx_enabled && r->dma_rx_active) {
                qup_dma_rx_deliver(s, buf, count);
            }
            sent = count;
        } else {
            int ret;

            /* Bytes the FIFO could not hand to the backend go first */
            if (r->tx_pending_len > 0) {
                qup_tx_flush(s);
                if (r->tx_pending_len > 0) {
                    if (qup_arm_tx_watch(s)) {
                        break;
                    }
                    r->tx_pending_len = 0;
                    qup_tx_watermark_latch(r);
                }
            }
            ret = qup_chr_write(s, buf, count);
            if (ret == 0) {
                /*
                 * No backend: discard the rest without reading guest
                 * memory, as there is no source to wake us either.
                 */
                uint32_t len = MIN(r->dma_tx_len, r->uart_tx_trans_len);

                sent = len > r->dma_tx_sent ? len - r->dma_tx_sent : 0;
            } else if (ret > 0) {
                sent = ret;
            } else if (ret == -EAGAIN) {
                if (qup_arm_tx_watch(s)) {
                    break;
                }
                qemu_log_mask(LOG_UNIMP,
                              "QUP GENI UART: backend cannot report "
                              "writability, dropping %zu bytes of TX DMA "
                              "data\n", count);
                sent = count;
            } else {
                sent = count;
            }
        }
        r->dma_tx_sent = MIN((uint64_t)r->dma_tx_sent + sent, UINT32_MAX);
        r->tx_remaining -= MIN(r->tx_remaining, sent);
    }
}

static void qup_run_dma_tx(QupGeniUartState *s)
{
    if (s->dma_tx_busy) {
        return;
    }
    s->dma_tx_busy = true;
    qup_run_dma_tx_chunks(s);
    s->dma_tx_busy = false;
}

static uint64_t qup_read(void *opaque, hwaddr offset, unsigned size)
{
    QupGeniUartState *s = QUP_GENI_UART(opaque);
    QupGeniUartRegs *r = &s->regs;
    bool update_irq = false;
    uint32_t result = 0;

    switch (offset) {
    case SE_GENI_STATUS:
        result = r->geni_status;
        break;
    case GENI_FW_REVISION_RO:
        result = (GENI_SE_UART << FW_REV_PROTOCOL_SHFT) | 0x0001;
        break;
    case SE_GENI_M_IRQ_STATUS:
        result = r->geni_m_irq_status;
        break;
    case SE_GENI_M_IRQ_EN:
        result = r->geni_m_irq_en;
        break;
    case SE_GENI_M_CMD0:
        result = r->geni_m_cmd0;
        break;
    case SE_GENI_S_CMD0:
        result = r->geni_s_cmd0;
        break;
    case SE_GENI_TX_WATERMARK_REG:
        result = r->geni_tx_watermark;
        break;
    case SE_GENI_RX_WATERMARK_REG:
        result = r->geni_rx_watermark;
        break;
    case SE_GENI_RX_RFR_WATERMARK_REG:
        result = r->geni_rx_rfr_watermark;
        break;
    case SE_UART_TX_WORD_LEN:
        result = r->uart_tx_word_len;
        break;
    case SE_UART_RX_WORD_LEN:
        result = r->uart_rx_word_len;
        break;
    case SE_UART_TX_STOP_BIT_LEN:
        result = r->uart_tx_stop_bit_len;
        break;
    case SE_UART_RX_STALE_CNT:
        result = r->uart_rx_stale_cnt;
        break;
    case SE_UART_TX_TRANS_CFG:
        result = r->uart_tx_trans_cfg;
        break;
    case SE_UART_RX_TRANS_CFG:
        result = r->uart_rx_trans_cfg;
        break;
    case SE_UART_LOOPBACK_CFG:
        result = r->uart_loopback_cfg;
        break;
    case SE_UART_IO_MACRO_CTRL:
        result = r->uart_io_macro_ctrl;
        break;
    case SE_UART_MANUAL_RFR:
        result = r->uart_manual_rfr;
        break;
    case SE_GENI_TX_PACKING_CFG0:
        result = r->geni_tx_packing_cfg0;
        break;
    case SE_GENI_TX_PACKING_CFG1:
        result = r->geni_tx_packing_cfg1;
        break;
    case SE_GENI_RX_PACKING_CFG0:
        result = r->geni_rx_packing_cfg0;
        break;
    case SE_GENI_RX_PACKING_CFG1:
        result = r->geni_rx_packing_cfg1;
        break;
    case SE_GENI_DMA_MODE_EN:
        result = r->dma_mode_enabled;
        break;
    case SE_GENI_TX_FIFO_STATUS:
        result = qup_tx_pending_words(r);
        break;
    case SE_GENI_RX_FIFO_STATUS:
        result = r->rx_fifo_len & RX_FIFO_WC_MSK;
        /* Without RX_LAST, the guest treats a short word as four bytes */
        if (r->rx_fifo_len > 0 && r->rx_last_byte_cnt > 0) {
            r->rx_tail_closed = true;
            result |= RX_LAST |
                      ((r->rx_last_byte_cnt << RX_LAST_BYTE_VALID_SHFT) &
                       RX_LAST_BYTE_VALID_MSK);
        }
        break;
    case SE_GENI_TX_FIFO_N:
        qemu_log_mask(LOG_GUEST_ERROR,
                      "QUP GENI UART: TX FIFO read not supported\n");
        break;
    case SE_GENI_RX_FIFO_N:
        if (r->rx_fifo_len > 0) {
            result = r->rx_fifo[0];
            memmove(&r->rx_fifo[0], &r->rx_fifo[1],
                    (r->rx_fifo_len - 1) * sizeof(r->rx_fifo[0]));
            r->rx_fifo_len--;
            if (r->rx_fifo_len < r->geni_rx_watermark) {
                r->geni_s_irq_status &= ~S_RX_FIFO_WATERMARK;
            }
            if (r->rx_fifo_len == 0) {
                r->geni_s_irq_status &= ~S_RX_FIFO_LAST;
                r->rx_last_byte_cnt = 0;
                r->rx_tail_closed = false;
            }
            update_irq = true;
        }
        break;
    case SE_GENI_S_IRQ_STATUS:
        result = r->geni_s_irq_status;
        break;
    case SE_GENI_S_IRQ_EN:
        result = r->geni_s_irq_en;
        break;
    case GENI_SER_M_CLK_CFG:
    case GENI_SER_S_CLK_CFG:
    case SE_GENI_CLK_SEL:
    case GENI_OUTPUT_CTRL:
    case GENI_FORCE_DEFAULT:
    case GENI_IF_DISABLE_RO:
    case SE_GSI_EVENT_EN:
    case SE_IRQ_EN:
        break;
    case SE_GENI_IOS:
        result = 0x3; /* TX/RX lines idle high */
        break;
    case SE_GENI_M_GP_LENGTH:
        result = r->geni_m_gp_length;
        break;
    case SE_GENI_S_GP_LENGTH:
        result = r->geni_s_gp_length;
        break;
    case SE_UART_TX_TRANS_LEN:
        result = r->uart_tx_trans_len;
        break;
    case SE_UART_TX_PARITY_CFG:
        result = r->uart_tx_parity_cfg;
        break;
    case SE_UART_RX_PARITY_CFG:
        result = r->uart_rx_parity_cfg;
        break;
    case SE_HW_PARAM0:
        result = (UART_FIFO_WIDTH_BITS << TX_FIFO_WIDTH_SHFT) |
                 (UART_FIFO_DEPTH_WORDS << TX_FIFO_DEPTH_SHFT);
        break;
    case SE_HW_PARAM1:
        result = (UART_FIFO_WIDTH_BITS << RX_FIFO_WIDTH_SHFT) |
                 (UART_FIFO_DEPTH_WORDS << RX_FIFO_DEPTH_SHFT);
        break;
    case SE_DMA_TX_PTR_L:
        result = r->dma_tx_ptr_l;
        break;
    case SE_DMA_TX_PTR_H:
        result = r->dma_tx_ptr_h;
        break;
    case SE_DMA_TX_ATTR:
        result = r->dma_tx_attr;
        break;
    case SE_DMA_TX_LEN:
        result = r->dma_tx_len;
        break;
    case SE_DMA_TX_IRQ_EN:
        result = r->dma_tx_irq_en;
        break;
    case SE_DMA_TX_IRQ_STAT:
        result = r->dma_tx_irq_stat;
        break;
    case SE_DMA_RX_PTR_L:
        result = r->dma_rx_ptr_l;
        break;
    case SE_DMA_RX_PTR_H:
        result = r->dma_rx_ptr_h;
        break;
    case SE_DMA_RX_ATTR:
        result = r->dma_rx_attr;
        break;
    case SE_DMA_RX_LEN:
        result = r->dma_rx_len;
        break;
    case SE_DMA_RX_LEN_IN:
        result = r->dma_rx_len_in;
        break;
    case SE_DMA_RX_IRQ_EN:
        result = r->dma_rx_irq_en;
        break;
    case SE_DMA_RX_IRQ_STAT:
        result = r->dma_rx_irq_stat;
        break;
    default:
        qemu_log_mask(LOG_UNIMP,
                      "QUP GENI UART: Unimplemented read from offset 0x%"
                      HWADDR_PRIx "\n", offset);
        break;
    }

    if (update_irq) {
        qup_update_irq(s);
        qemu_chr_fe_accept_input(&s->chr);
    }
    return result;
}

/* Returns true if an interrupt line may have changed */
static bool qup_reg_write(QupGeniUartState *s, hwaddr offset, uint32_t value)
{
    QupGeniUartRegs *r = &s->regs;
    uint32_t opcode;

    switch (offset) {
    case SE_GENI_M_IRQ_CLEAR:
        r->geni_m_irq_status &= ~value;
        return true;
    case SE_GENI_M_IRQ_EN:
        r->geni_m_irq_en = value;
        return true;
    case SE_GENI_TX_WATERMARK_REG:
        r->geni_tx_watermark = value;
        qup_tx_watermark_latch(r);
        return true;
    case SE_GENI_RX_WATERMARK_REG:
        r->geni_rx_watermark = value;
        if (value > 0 && r->rx_fifo_len >= value) {
            r->geni_s_irq_status |= S_RX_FIFO_WATERMARK;
        } else {
            r->geni_s_irq_status &= ~S_RX_FIFO_WATERMARK;
        }
        return true;
    case SE_GENI_RX_RFR_WATERMARK_REG:
        r->geni_rx_rfr_watermark = value;
        break;
    case SE_UART_TX_WORD_LEN:
        r->uart_tx_word_len = value;
        break;
    case SE_UART_RX_WORD_LEN:
        r->uart_rx_word_len = value;
        break;
    case SE_UART_TX_STOP_BIT_LEN:
        r->uart_tx_stop_bit_len = value;
        break;
    case SE_UART_RX_STALE_CNT:
        r->uart_rx_stale_cnt = value;
        break;
    case SE_UART_TX_TRANS_CFG:
        r->uart_tx_trans_cfg = value;
        break;
    case SE_UART_RX_TRANS_CFG:
        r->uart_rx_trans_cfg = value;
        break;
    case SE_UART_LOOPBACK_CFG:
        r->uart_loopback_cfg = value;
        break;
    case SE_UART_IO_MACRO_CTRL:
        r->uart_io_macro_ctrl = value;
        break;
    case SE_UART_MANUAL_RFR:
        r->uart_manual_rfr = value;
        break;
    case SE_GENI_TX_PACKING_CFG0:
        r->geni_tx_packing_cfg0 = value;
        break;
    case SE_GENI_TX_PACKING_CFG1:
        r->geni_tx_packing_cfg1 = value;
        break;
    case SE_GENI_RX_PACKING_CFG0:
        r->geni_rx_packing_cfg0 = value;
        break;
    case SE_GENI_RX_PACKING_CFG1:
        r->geni_rx_packing_cfg1 = value;
        break;
    case SE_UART_TX_TRANS_LEN:
        r->uart_tx_trans_len = value;
        break;
    case GENI_SER_M_CLK_CFG:
    case GENI_SER_S_CLK_CFG:
    case SE_GENI_CLK_SEL:
    case GENI_OUTPUT_CTRL:
    case GENI_FORCE_DEFAULT:
    case SE_GSI_EVENT_EN:
    case SE_IRQ_EN:
    case SE_GENI_S_IRQ_STATUS:
        break;
    case SE_GENI_M_IRQ_EN_SET:
        r->geni_m_irq_en |= value;
        return true;
    case SE_GENI_M_IRQ_EN_CLEAR:
        r->geni_m_irq_en &= ~value;
        return true;
    case SE_GENI_S_IRQ_EN:
        r->geni_s_irq_en = value;
        return true;
    case SE_GENI_S_IRQ_CLEAR:
        r->geni_s_irq_status &= ~value;
        return true;
    case SE_GENI_S_IRQ_EN_SET:
        r->geni_s_irq_en |= value;
        return true;
    case SE_GENI_S_IRQ_EN_CLEAR:
        r->geni_s_irq_en &= ~value;
        return true;
    case SE_GENI_M_GP_LENGTH:
        r->geni_m_gp_length = value;
        break;
    case SE_GENI_S_GP_LENGTH:
        r->geni_s_gp_length = value;
        break;
    case SE_UART_TX_PARITY_CFG:
        r->uart_tx_parity_cfg = value;
        break;
    case SE_UART_RX_PARITY_CFG:
        r->uart_rx_parity_cfg = value;
        break;
    case SE_GENI_CFG_SEQ_START:
        if (value & 1) {
            qemu_log_mask(LOG_UNIMP,
                          "QUP GENI UART: Configuration sequence start "
                          "attempted - protocol switching not supported\n");
        }
        break;
    case SE_GENI_DMA_MODE_EN:
        r->dma_mode_enabled = value & 1;
        if (!r->dma_mode_enabled) {
            /* Leaving DMA mode drops any armed or running transfer */
            qup_dma_tx_stop(r);
            r->dma_rx_active = false;
        }
        break;
    case SE_GENI_M_CMD0:
        r->geni_m_cmd0 = value;
        opcode = (value & M_OPCODE_MSK) >> M_OPCODE_SHFT;
        switch (opcode) {
        case UART_START_TX:
            r->geni_status |= M_GENI_CMD_ACTIVE;
            r->tx_enabled = true;
            qup_tx_watermark_latch(r);
            r->tx_remaining = r->uart_tx_trans_len;
            if (r->tx_remaining == 0) {
                r->geni_status &= ~M_GENI_CMD_ACTIVE;
                r->tx_enabled = false;
                r->geni_m_irq_status |= M_CMD_DONE;
            } else if (r->dma_tx_armed) {
                r->dma_tx_active = true;
            }
            return true;
        case UART_ABORT:
            qup_m_cmd_stop(r, M_CMD_DONE);
            return true;
        default:
            qemu_log_mask(LOG_UNIMP,
                          "QUP GENI UART: Unsupported command opcode 0x%x - "
                          "device only supports UART mode\n", opcode);
            break;
        }
        break;
    case SE_GENI_M_CMD_CTRL_REG:
        if (value & GENI_CMD_ABORT) {
            qup_m_cmd_stop(r, M_CMD_ABORT);
            return true;
        }
        if (value & GENI_CMD_CANCEL) {
            qup_m_cmd_stop(r, M_CMD_CANCEL);
            return true;
        }
        break;
    case SE_GENI_S_CMD_CTRL_REG:
        if (value & GENI_CMD_ABORT) {
            qup_s_cmd_stop(r, S_CMD_ABORT);
            return true;
        }
        if (value & GENI_CMD_CANCEL) {
            qup_s_cmd_stop(r, S_CMD_CANCEL);
            if (r->dma_mode_enabled) {
                r->dma_rx_irq_stat |= DMA_EOT;
            }
            return true;
        }
        break;
    case SE_GENI_S_CMD0:
        r->geni_s_cmd0 = value;
        opcode = (value & M_OPCODE_MSK) >> M_OPCODE_SHFT;
        switch (opcode) {
        case UART_START_READ:
            r->geni_status |= S_GENI_CMD_ACTIVE;
            r->rx_enabled = true;
            break;
        case UART_ABORT_READ:
            qup_s_cmd_stop(r, S_CMD_DONE);
            return true;
        default:
            qemu_log_mask(LOG_UNIMP,
                          "QUP GENI UART: Unsupported secondary command "
                          "opcode 0x%x - device only supports UART mode\n",
                          opcode);
            break;
        }
        break;
    case SE_GENI_TX_FIFO_N:
        if (r->tx_enabled) {
            uint8_t tx_data[BYTES_PER_FIFO_WORD];
            uint32_t len = MIN(r->tx_remaining, BYTES_PER_FIFO_WORD);

            stl_le_p(tx_data, value);
            if (r->uart_loopback_cfg & 1) {
                bool pushed = false;

                for (uint32_t i = 0; i < len && r->rx_enabled; i++) {
                    if (!qup_rx_push_byte(r, tx_data[i])) {
                        r->geni_s_irq_status |= S_RX_FIFO_WR_ERR;
                        break;
                    }
                    pushed = true;
                }
                if (pushed) {
                    qup_rx_data_pushed(r);
                }
            } else {
                qup_tx_send(s, tx_data, len);
            }
            r->tx_remaining -= len;
            qup_tx_watermark_latch(r);
            if (r->tx_remaining == 0) {
                r->geni_status &= ~M_GENI_CMD_ACTIVE;
                r->tx_enabled = false;
                r->geni_m_irq_status |= M_CMD_DONE;
            }
            return true;
        }
        qemu_log_mask(LOG_GUEST_ERROR,
                      "QUP GENI UART: TX FIFO write with no TX command "
                      "active\n");
        break;
    case SE_DMA_TX_PTR_L:
        r->dma_tx_ptr_l = value;
        break;
    case SE_DMA_TX_PTR_H:
        r->dma_tx_ptr_h = value;
        break;
    case SE_DMA_TX_ATTR:
        r->dma_tx_attr = value;
        break;
    case SE_DMA_TX_LEN:
        r->dma_tx_len = value;
        r->dma_tx_sent = 0;
        r->dma_tx_armed = r->dma_mode_enabled && value > 0;
        r->dma_tx_active = r->dma_tx_armed && r->tx_enabled;
        break;
    case SE_DMA_TX_IRQ_EN:
        r->dma_tx_irq_en = value;
        return true;
    case SE_DMA_TX_IRQ_EN_SET:
        r->dma_tx_irq_en |= value;
        return true;
    case SE_DMA_TX_IRQ_EN_CLR:
        r->dma_tx_irq_en &= ~value;
        return true;
    case SE_DMA_TX_IRQ_CLR:
        r->dma_tx_irq_stat &= ~value;
        return true;
    case SE_DMA_TX_FSM_RST:
        if (value & 1) {
            qup_dma_tx_stop(r);
            r->dma_tx_irq_stat |= DMA_RESET_DONE;
            return true;
        }
        break;
    case SE_DMA_RX_PTR_L:
        r->dma_rx_ptr_l = value;
        break;
    case SE_DMA_RX_PTR_H:
        r->dma_rx_ptr_h = value;
        break;
    case SE_DMA_RX_ATTR:
        r->dma_rx_attr = value;
        break;
    case SE_DMA_RX_LEN:
        r->dma_rx_len = value;
        r->dma_rx_len_in = 0;
        if (r->dma_mode_enabled && value > 0) {
            r->dma_rx_active = true;
        }
        break;
    case SE_DMA_RX_FSM_RST:
        if (value & 1) {
            r->dma_rx_active = false;
            r->dma_rx_irq_stat |= DMA_RESET_DONE;
            return true;
        }
        break;
    case SE_DMA_RX_IRQ_EN:
        r->dma_rx_irq_en = value;
        return true;
    case SE_DMA_RX_IRQ_EN_SET:
        r->dma_rx_irq_en |= value;
        return true;
    case SE_DMA_RX_IRQ_EN_CLR:
        r->dma_rx_irq_en &= ~value;
        return true;
    case SE_DMA_RX_IRQ_CLR:
        r->dma_rx_irq_stat &= ~value;
        return true;
    default:
        qemu_log_mask(LOG_UNIMP,
                      "QUP GENI UART: Unimplemented write to offset 0x%"
                      HWADDR_PRIx " value 0x%x\n", offset, value);
        break;
    }
    return false;
}

static void qup_write(void *opaque, hwaddr offset, uint64_t value,
                      unsigned size)
{
    QupGeniUartState *s = QUP_GENI_UART(opaque);

    if (qup_reg_write(s, offset, value)) {
        qup_update_irq(s);
    }
    if (offset == SE_GENI_M_CMD0 || offset == SE_DMA_TX_LEN ||
        offset == SE_DMA_RX_LEN) {
        qup_run_dma_tx(s);
        qup_update_irq(s);
    }
    qup_update_tx_watch(s);
    if (offset == SE_GENI_S_CMD0 || offset == SE_GENI_S_CMD_CTRL_REG ||
        offset == SE_DMA_RX_LEN) {
        qemu_chr_fe_accept_input(&s->chr);
    }
}

static const MemoryRegionOps qup_ops = {
    .read = qup_read,
    .write = qup_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .impl = {
        .min_access_size = 4,
        .max_access_size = 4,
    },
};

static int qup_can_receive(void *opaque)
{
    QupGeniUartState *s = opaque;
    QupGeniUartRegs *r = &s->regs;

    if (r->uart_loopback_cfg & 1) {
        return 0;
    }
    if (!r->rx_enabled) {
        return 0;
    }
    if (r->dma_mode_enabled) {
        return r->dma_rx_active ? MIN(r->dma_rx_len, DMA_CHUNK_SIZE) : 0;
    }
    if (r->rx_tail_closed) {
        return 0;
    }
    return (QUP_FIFO_DEPTH - r->rx_fifo_len) * BYTES_PER_FIFO_WORD +
           (r->rx_last_byte_cnt > 0 ?
            BYTES_PER_FIFO_WORD - r->rx_last_byte_cnt : 0);
}

static void qup_receive(void *opaque, const uint8_t *buf, int size)
{
    QupGeniUartState *s = opaque;
    QupGeniUartRegs *r = &s->regs;
    bool pushed = false;
    bool overflow = false;

    if (!r->rx_enabled || (r->uart_loopback_cfg & 1)) {
        return;
    }

    if (r->dma_mode_enabled) {
        if (r->dma_rx_active) {
            qup_dma_rx_deliver(s, buf, size);
        }
        qup_update_irq(s);
        return;
    }

    for (int i = 0; i < size; i++) {
        if (!qup_rx_push_byte(r, buf[i])) {
            overflow = true;
            break;
        }
        pushed = true;
    }
    if (overflow) {
        r->geni_s_irq_status |= S_RX_FIFO_WR_ERR;
    }
    if (pushed) {
        qup_rx_data_pushed(r);
    }
    if (pushed || overflow) {
        qup_update_irq(s);
    }
}

static void qup_reset_regs(QupGeniUartRegs *r)
{
    memset(r, 0, sizeof(*r));
    r->geni_tx_watermark = DEF_TX_WM;
    r->geni_rx_watermark = UART_RX_WM;
    r->geni_rx_rfr_watermark = UART_RX_WM;
    /* Nothing is queued after a reset, so the latch sees an empty TX FIFO */
    qup_tx_watermark_latch(r);
    r->uart_rx_stale_cnt = STALE_TIMEOUT;
}

static void qup_reset_hold(Object *obj, ResetType type)
{
    QupGeniUartState *s = QUP_GENI_UART(obj);

    qup_clear_tx_watch(s);
    s->dma_tx_busy = false;
    qup_reset_regs(&s->regs);
    qup_update_irq(s);
    qemu_chr_fe_accept_input(&s->chr);
}

static void qup_realize(DeviceState *dev, Error **errp)
{
    QupGeniUartState *s = QUP_GENI_UART(dev);
    MemoryRegion *mr = s->dma_mr ? s->dma_mr : get_system_memory();

    /* address_space_init() holds its own reference on the region */
    address_space_init(&s->dma_as, mr, "qup-geni-uart-dma");
    s->dma_as_ready = true;

    qemu_chr_fe_set_handlers(&s->chr, qup_can_receive, qup_receive,
                             NULL, NULL, s, NULL, true);
}

static void qup_init(Object *obj)
{
    QupGeniUartState *s = QUP_GENI_UART(obj);
    SysBusDevice *sbd = SYS_BUS_DEVICE(obj);

    memory_region_init_io(&s->iomem, obj, &qup_ops, s, TYPE_QUP_GENI_UART,
                          QUP_GENI_UART_MMIO_SIZE);
    sysbus_init_mmio(sbd, &s->iomem);
    sysbus_init_irq(sbd, &s->irq);

    object_property_add_link(obj, "memory", TYPE_MEMORY_REGION,
                             (Object **)&s->dma_mr,
                             qdev_prop_allow_set_link_before_realize,
                             OBJ_PROP_LINK_STRONG);
}

static void qup_finalize(Object *obj)
{
    QupGeniUartState *s = QUP_GENI_UART(obj);

    qup_clear_tx_watch(s);
    if (s->dma_as_ready) {
        address_space_destroy(&s->dma_as);
    }
}

static int qup_post_load(void *opaque, int version_id)
{
    QupGeniUartState *s = opaque;
    QupGeniUartRegs *r = &s->regs;

    /* Reject invalid array indices and shift counts before use */
    if (r->rx_fifo_len > QUP_FIFO_DEPTH ||
        r->rx_last_byte_cnt >= BYTES_PER_FIFO_WORD ||
        (r->rx_last_byte_cnt > 0 && r->rx_fifo_len == 0) ||
        (r->rx_tail_closed && r->rx_last_byte_cnt == 0) ||
        r->tx_pending_len > TX_QUEUE_BYTES ||
        r->dma_tx_sent > r->dma_tx_len ||
        r->dma_rx_len_in > r->dma_rx_len) {
        return -EINVAL;
    }
    qup_update_irq(s);
    qup_update_tx_watch(s);
    return 0;
}

static const VMStateDescription vmstate_qup_geni_uart_regs = {
    .name = "qup_geni_uart/regs",
    .version_id = 1,
    .minimum_version_id = 1,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT32(geni_status, QupGeniUartRegs),
        VMSTATE_UINT32(geni_m_cmd0, QupGeniUartRegs),
        VMSTATE_UINT32(geni_m_irq_status, QupGeniUartRegs),
        VMSTATE_UINT32(geni_m_irq_en, QupGeniUartRegs),
        VMSTATE_UINT32(geni_s_cmd0, QupGeniUartRegs),
        VMSTATE_UINT32(geni_s_irq_status, QupGeniUartRegs),
        VMSTATE_UINT32(geni_s_irq_en, QupGeniUartRegs),
        VMSTATE_UINT32(geni_tx_watermark, QupGeniUartRegs),
        VMSTATE_UINT32(geni_rx_watermark, QupGeniUartRegs),
        VMSTATE_UINT32(geni_rx_rfr_watermark, QupGeniUartRegs),
        VMSTATE_UINT32(geni_m_gp_length, QupGeniUartRegs),
        VMSTATE_UINT32(geni_s_gp_length, QupGeniUartRegs),
        VMSTATE_UINT32(geni_tx_packing_cfg0, QupGeniUartRegs),
        VMSTATE_UINT32(geni_tx_packing_cfg1, QupGeniUartRegs),
        VMSTATE_UINT32(geni_rx_packing_cfg0, QupGeniUartRegs),
        VMSTATE_UINT32(geni_rx_packing_cfg1, QupGeniUartRegs),
        VMSTATE_UINT32(uart_tx_trans_cfg, QupGeniUartRegs),
        VMSTATE_UINT32(uart_rx_trans_cfg, QupGeniUartRegs),
        VMSTATE_UINT32(uart_tx_word_len, QupGeniUartRegs),
        VMSTATE_UINT32(uart_rx_word_len, QupGeniUartRegs),
        VMSTATE_UINT32(uart_tx_stop_bit_len, QupGeniUartRegs),
        VMSTATE_UINT32(uart_rx_stale_cnt, QupGeniUartRegs),
        VMSTATE_UINT32(uart_tx_parity_cfg, QupGeniUartRegs),
        VMSTATE_UINT32(uart_rx_parity_cfg, QupGeniUartRegs),
        VMSTATE_UINT32(uart_loopback_cfg, QupGeniUartRegs),
        VMSTATE_UINT32(uart_io_macro_ctrl, QupGeniUartRegs),
        VMSTATE_UINT32(uart_manual_rfr, QupGeniUartRegs),
        VMSTATE_UINT32(uart_tx_trans_len, QupGeniUartRegs),
        VMSTATE_UINT8_ARRAY(tx_pending, QupGeniUartRegs, TX_QUEUE_BYTES),
        VMSTATE_UINT32(tx_pending_len, QupGeniUartRegs),
        VMSTATE_UINT32_ARRAY(rx_fifo, QupGeniUartRegs, QUP_FIFO_DEPTH),
        VMSTATE_UINT32(rx_fifo_len, QupGeniUartRegs),
        VMSTATE_UINT32(rx_last_byte_cnt, QupGeniUartRegs),
        VMSTATE_BOOL(rx_tail_closed, QupGeniUartRegs),
        VMSTATE_UINT32(tx_remaining, QupGeniUartRegs),
        VMSTATE_BOOL(tx_enabled, QupGeniUartRegs),
        VMSTATE_BOOL(rx_enabled, QupGeniUartRegs),
        VMSTATE_BOOL(dma_mode_enabled, QupGeniUartRegs),
        VMSTATE_UINT32(dma_tx_ptr_l, QupGeniUartRegs),
        VMSTATE_UINT32(dma_tx_ptr_h, QupGeniUartRegs),
        VMSTATE_UINT32(dma_tx_attr, QupGeniUartRegs),
        VMSTATE_UINT32(dma_tx_len, QupGeniUartRegs),
        VMSTATE_UINT32(dma_tx_sent, QupGeniUartRegs),
        VMSTATE_UINT32(dma_tx_irq_en, QupGeniUartRegs),
        VMSTATE_UINT32(dma_tx_irq_stat, QupGeniUartRegs),
        VMSTATE_UINT32(dma_rx_ptr_l, QupGeniUartRegs),
        VMSTATE_UINT32(dma_rx_ptr_h, QupGeniUartRegs),
        VMSTATE_UINT32(dma_rx_attr, QupGeniUartRegs),
        VMSTATE_UINT32(dma_rx_len, QupGeniUartRegs),
        VMSTATE_UINT32(dma_rx_len_in, QupGeniUartRegs),
        VMSTATE_UINT32(dma_rx_irq_en, QupGeniUartRegs),
        VMSTATE_UINT32(dma_rx_irq_stat, QupGeniUartRegs),
        VMSTATE_BOOL(dma_tx_armed, QupGeniUartRegs),
        VMSTATE_BOOL(dma_tx_active, QupGeniUartRegs),
        VMSTATE_BOOL(dma_rx_active, QupGeniUartRegs),
        VMSTATE_END_OF_LIST()
    },
};

static const VMStateDescription vmstate_qup_geni_uart = {
    .name = "qup_geni_uart",
    .version_id = 1,
    .minimum_version_id = 1,
    .post_load = qup_post_load,
    .fields = (const VMStateField[]) {
        VMSTATE_STRUCT(regs, QupGeniUartState, 1,
                       vmstate_qup_geni_uart_regs, QupGeniUartRegs),
        VMSTATE_END_OF_LIST()
    },
};

static const Property qup_properties[] = {
    DEFINE_PROP_CHR("chardev", QupGeniUartState, chr),
};

static void qup_class_init(ObjectClass *klass, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);
    ResettableClass *rc = RESETTABLE_CLASS(klass);

    dc->realize = qup_realize;
    dc->vmsd = &vmstate_qup_geni_uart;
    dc->desc = "Qualcomm QUP GENI UART";
    device_class_set_props(dc, qup_properties);
    rc->phases.hold = qup_reset_hold;
}

static const TypeInfo qup_geni_uart_info = {
    .name = TYPE_QUP_GENI_UART,
    .parent = TYPE_SYS_BUS_DEVICE,
    .instance_size = sizeof(QupGeniUartState),
    .instance_init = qup_init,
    .instance_finalize = qup_finalize,
    .class_init = qup_class_init,
};

static void qup_register_types(void)
{
    type_register_static(&qup_geni_uart_info);
}

type_init(qup_register_types)
