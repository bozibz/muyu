/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Origin: https://github.com/lenzhang/UniXNU-xiaomipad8pro commit 3365412ecd7bfe63fd7a7c83e309a25c8bec6119 */
#ifndef QBT_TRANSPORT_H
#define QBT_TRANSPORT_H
#include <stdbool.h>
#include <stdint.h>
#ifdef __cplusplus
extern "C" {
#endif
struct qbt_transport_ops {
    void *context;
    void (*wake)(void *);
    /* Queue power transition on the UART worker; never call back inline. */
    int (*power)(void *, bool);
};
#define QBT_TTY_FIFO_BYTES 32768u
extern volatile uint32_t qbt_transport_activity[4];
extern bool qbt_bt_trace_enabled;
extern bool qbt_bt_wait_baseline;
/* sm8750-bt-lemask: OR LE Data Length Change and LE PHY Update Complete into the host LE event mask; 0 off, 1 on.
 * The boot argument sets it; root may change it through machdep.sm8750_bt_lemask (next LE Set Event Mask). */
extern volatile uint32_t qbt_bt_lemask;
/* sm8750-bt-coex-clamp: clamp LE scan duty cycle via BtCoex.h (0x200b/0x2041); 0 off, 1 on.
 * The boot argument sets it; root may change it at run time through machdep.sm8750_bt_coex_clamp. */
extern volatile uint32_t qbt_bt_coex_clamp;
void qbt_bt_set_wifi_coex(uint32_t active);
/* sm8750-bt-le-dedup: force filter_duplicates=1 on LE scan enable (0x200c/0x2042); 0 off, 1 on.
 * The boot argument sets it; root may change it at run time through machdep.sm8750_bt_le_dedup. */
extern volatile uint32_t qbt_bt_le_dedup;
extern volatile uint32_t qbt_transport_drain_waiters;
uint64_t qbt_bt_uptime_ms(void);
void qbt_transport_wait_for_baseline(void);
void qbt_transport_cancel_baseline(void);
int qbt_transport_init(const struct qbt_transport_ops *);
void qbt_transport_unregister_sysctls(void);
void qbt_transport_boot_pending(void);
void qbt_transport_boot_result(int error, const char *firmware, uint32_t baud);
void qbt_transport_power_result(bool enabled, int error, const char *firmware, uint32_t baud);
void qbt_transport_finish_close(void);
bool qbt_transport_wire_idle(void);
uint32_t qbt_transport_receive(const uint8_t *, uint32_t);
uint32_t qbt_transport_tx_pending(void);
uint32_t qbt_transport_tx_take(uint8_t *, uint32_t);
/* A single complete head-of-FIFO SCO packet, or zero. prefix also reports a
 * pending partial/budget-limited SCO so the worker can retain its generation. */
uint32_t qbt_transport_tx_take_sco(uint8_t *, uint32_t, bool *prefix);
bool qbt_transport_active(void);
#ifdef __cplusplus
}
#endif
#endif
