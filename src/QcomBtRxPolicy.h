/*
 * QcomBtRxPolicy.h - Pure-C UART14 RX fallback timeout & IRQ acknowledgement policy for QcomBt7850.
 *
 * Host unit-testable (zero WDM dependencies).
 */
#ifndef QCOMBT_RX_POLICY_H
#define QCOMBT_RX_POLICY_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define QCOMBT_S_RX_FIFO_WATERMARK_BIT (1U << 26)
#define QCOMBT_S_RX_FIFO_LAST_BIT      (1U << 27)
#define QCOMBT_RX_FIFO_LAST_STATUS_BIT (1U << 31)
/* Bits 0..5 (CMD_DONE/OVERRUN/FAILURE/etc.), 24..25 (RX_FIFO_RD/WR_ERR), 26 (WATERMARK), 27 (LAST) */
#define QCOMBT_S_RX_IRQ_ENABLE_MASK    0x0F00003FU

#define QCOMBT_RECOVERY_WINDOW_100NS   640000ULL   /* 64 ms */
#define QCOMBT_ACTIVE_WINDOW_100NS     20000000ULL /* 2000 ms (keeps BLE HID mice responsive across brief pauses) */
#define QCOMBT_H4_RESYNC_IDLE_100NS    10000000ULL /* 1000 ms */

/* Time-limited RX watchdog policy (eliminates permanent sticky 100 ms degradation):
 * - Disconnected IRQ: 2 ms tight polling fallback.
 * - Missed-IRQ fast recovery window (64 ms after fallback caught unread FIFO bytes): 2 ms,
 *   automatically restoring normal IRQ-driven waits once the window expires.
 * - Active traffic window (64 ms after last received byte): 16 ms tight safety guard.
 * - Initial pre-first-IRQ window: 500 ms.
 * - Screen-off idle: 30000 ms (0.03 Hz).
 * - Screen-on idle: 1000 ms (strictly < Windows 2-4s HCI command timeout). */
static inline uint32_t qcombt_rx_wait_timeout_ms(
    int irq_connected,
    int seen_irq,
    int display_off,
    uint64_t now_100ns,
    uint64_t active_until_100ns,
    uint64_t fast_until_100ns)
{
    if (!irq_connected) {
        return 2U;
    }
    if (now_100ns < fast_until_100ns) {
        return 2U;
    }
    if (now_100ns < active_until_100ns) {
        return 16U;
    }
    if (!seen_irq) {
        return 500U;
    }
    if (display_off) {
        return 30000U;
    }
    return 1000U;
}

static inline int qcombt_should_resync_h4(
    int rx_in_frame,
    uint64_t now_100ns,
    uint64_t last_byte_100ns)
{
    if (!rx_in_frame || last_byte_100ns == 0ULL || now_100ns < last_byte_100ns) {
        return 0;
    }
    return (now_100ns - last_byte_100ns) >= QCOMBT_H4_RESYNC_IDLE_100NS ? 1 : 0;
}

static inline uint32_t qcombt_tx_watermark_words(uint32_t tx_depth)
{
    if (tx_depth >= 16U) {
        return tx_depth / 2U;
    }
    if (tx_depth > 4U) {
        return tx_depth - 4U;
    }
    return 2U;
}

static inline uint32_t qcombt_rx_rfr_watermark_words(uint32_t rx_depth)
{
    /* Deassert RTS/RFR at half FIFO depth (24/48 words = 96 B / 300 us @ 3.2 Mbps skid margin)
     * so concurrent A2DP + BLE HID + Wi-Fi DPC bursts never overrun the GENI RX FIFO. */
    if (rx_depth >= 16U) {
        return rx_depth / 2U;
    }
    if (rx_depth > 4U) {
        return rx_depth - 2U;
    }
    return 2U;
}

/* Acknowledge all captured, handled secondary RX IRQ sources independently of FIFO RX_LAST
 * metadata (matching Linux qcom_geni_serial.c so a latched S_RX_FIFO_LAST when RX_LAST=0
 * never stays pending and triggers an IRQ storm / empty wake loop). */
static inline uint32_t qcombt_rx_irq_clear_mask(uint32_t s_irq_status)
{
    return s_irq_status & QCOMBT_S_RX_IRQ_ENABLE_MASK;
}

#ifdef __cplusplus
}
#endif

#endif /* QCOMBT_RX_POLICY_H */
