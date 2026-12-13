/*
 * QcomBtRxPolicy.h - Pure-C UART14 RX fallback timeout policy for QcomBt7850.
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

static inline uint32_t qcombt_rx_fallback_timeout_ms(
    int irq_connected,
    uint32_t irq_count,
    uint32_t fallback_rx_count,
    int display_off,
    int low_power_epoch)
{
    if (!irq_connected) {
        return 2U;
    }
    /* Self-heal: if a fallback timeout ever caught unread FIFO bytes, stay tight at 100 ms */
    if (fallback_rx_count > 0U) {
        return 100U;
    }
    /* Initial verification window until the first hardware UART14 IRQ has fired */
    if (irq_count == 0U) {
        return 500U;
    }
    /* Proven IRQ-driven RX (GENI UART14 GIC_SPI 461):
     *  - Screen-off / Modern Standby: 30s safety watchdog (0.03 Hz)
     *  - Screen-on active:            1s safety watchdog (strictly < Windows 2-4s HCI cmd timeout) */
    if (display_off || low_power_epoch) {
        return 30000U;
    }
    return 1000U;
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

/* Compute exact SE_GENI_S_IRQ_CLEAR mask from pre-drain snapshots so newly arriving
 * S_RX_FIFO_LAST / S_RX_FIFO_WATERMARK interrupts are never blindly wiped. */
static inline uint32_t qcombt_rx_irq_clear_mask(uint32_t s_irq_status, uint32_t rx_fifo_status)
{
    uint32_t clr = s_irq_status;
    if ((rx_fifo_status & QCOMBT_RX_FIFO_LAST_STATUS_BIT) == 0U) {
        clr &= ~QCOMBT_S_RX_FIFO_LAST_BIT;
    }
    return clr;
}

#ifdef __cplusplus
}
#endif

#endif /* QCOMBT_RX_POLICY_H */
