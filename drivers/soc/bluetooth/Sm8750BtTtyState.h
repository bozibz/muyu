/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Portable readiness and blocking-wait decisions for /dev/cu.BLTH (QbtTty.c and host tests).
 * Stock bluetoothd bm3_uart.c treats EAGAIN on a blocking write and EIO on read as fatal errors. */
#ifndef SM8750_BT_TTY_STATE_H
#define SM8750_BT_TTY_STATE_H

#include <stdbool.h>
#include <stdint.h>
#ifdef KERNEL
#include <sys/errno.h>
#else
#include <errno.h>
#endif

#ifdef __cplusplus
extern "C" {
#endif

enum sm8750_bt_tty_io_action { SM8750_BT_TTY_READY, SM8750_BT_TTY_BLOCK, SM8750_BT_TTY_ERR };

/* Command completion holds must not stall an active call. Inspect only the
 * next H4 indicator and length, under the FIFO lock. No lookahead through
 * commands, ACL or ISO, and no partial removal of an SCO frame. */
static inline uint32_t sm8750_bt_tty_sco_bytes(const uint8_t *fifo, uint32_t cap,
                                             uint32_t head, uint32_t used, uint32_t budget,
                                             bool *prefix)
{
    *prefix = fifo && head < cap && used && used <= cap && fifo[head] == 3u;
    if (!*prefix || used < 4u) return 0;
    const uint32_t size = 4u + fifo[((uint64_t)head + 3u) % cap];
    return size <= used && size <= budget ? size : 0;
}

static inline int sm8750_bt_tty_io_status(bool open, bool closing, int boot)
{
    return (!open || closing) ? ENXIO : (boot < 0 ? EAGAIN : boot ? EIO : 0);
}

static inline enum sm8750_bt_tty_io_action sm8750_bt_tty_read_step(
    bool open, bool closing, int boot, bool nonblock, uint32_t rx_len, int *out_err)
{
    if (rx_len > 0) return (*out_err = 0), SM8750_BT_TTY_READY;
    const int st = sm8750_bt_tty_io_status(open, closing, boot);
    if (st && st != EAGAIN) return (*out_err = st), SM8750_BT_TTY_ERR;
    if (nonblock) return (*out_err = EAGAIN), SM8750_BT_TTY_ERR;
    return (*out_err = 0), SM8750_BT_TTY_BLOCK;
}

static inline enum sm8750_bt_tty_io_action sm8750_bt_tty_write_step(
    bool open, bool closing, int boot, bool nonblock,
    uint32_t need, uint32_t tx_len, uint32_t fifo_cap, int *out_err)
{
    const int st = sm8750_bt_tty_io_status(open, closing, boot);
    if (st && st != EAGAIN) return (*out_err = st), SM8750_BT_TTY_ERR;
    if (!st && tx_len <= fifo_cap && need <= fifo_cap - tx_len) return (*out_err = 0), SM8750_BT_TTY_READY;
    if (nonblock) return (*out_err = EAGAIN), SM8750_BT_TTY_ERR;
    return (*out_err = 0), SM8750_BT_TTY_BLOCK;
}

static inline bool sm8750_bt_tty_select_ready(
    bool open, bool closing, int boot, bool is_write, uint32_t rx_len, uint32_t tx_len, uint32_t fifo_cap)
{
    const int st = sm8750_bt_tty_io_status(open, closing, boot);
    if (st && st != EAGAIN) return true;
    return is_write ? (!st && tx_len < fifo_cap) : (rx_len > 0);
}

#ifdef __cplusplus
}
#endif
#endif
