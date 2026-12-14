/*
 * test_bt_rx_policy_host.c - Host ASan+UBSan unit test for QcomBt7850 RX watchdog & IRQ policy (v2.1.6.0).
 */
#include <assert.h>
#include <stdio.h>
#include "QcomBtRxPolicy.h"

int main(void) {
    const uint64_t t0 = 50000000ULL; /* 5.0 s */

    /* 1. No IRQ connected -> tight 2ms polling fallback regardless of display/windows */
    assert(qcombt_rx_wait_timeout_ms(0, 0, 0, t0, 0ULL, 0ULL) == 2U);
    assert(qcombt_rx_wait_timeout_ms(0, 1, 1, t0, 0ULL, 0ULL) == 2U);

    /* 2. IRQ connected, no IRQ observed yet, idle -> 500ms initial check */
    assert(qcombt_rx_wait_timeout_ms(1, 0, 0, t0, 0ULL, 0ULL) == 500U);
    assert(qcombt_rx_wait_timeout_ms(1, 0, 1, t0, 0ULL, 0ULL) == 500U);

    /* 3. Proven IRQ-driven RX, idle screen ON -> 1000ms */
    assert(qcombt_rx_wait_timeout_ms(1, 1, 0, t0, 0ULL, 0ULL) == 1000U);

    /* 4. Proven IRQ-driven RX, idle screen OFF -> 30000ms (0.03 Hz) */
    assert(qcombt_rx_wait_timeout_ms(1, 1, 1, t0, 0ULL, 0ULL) == 30000U);

    /* 5. Active traffic window (64ms after last received byte) -> 16ms tight guard */
    assert(qcombt_rx_wait_timeout_ms(1, 1, 0, t0, t0 + QCOMBT_ACTIVE_WINDOW_100NS, 0ULL) == 16U);
    /* Active window expires -> returns to normal 1000ms / 30000ms */
    assert(qcombt_rx_wait_timeout_ms(1, 1, 0, t0 + QCOMBT_ACTIVE_WINDOW_100NS, t0 + QCOMBT_ACTIVE_WINDOW_100NS, 0ULL) == 1000U);
    assert(qcombt_rx_wait_timeout_ms(1, 1, 1, t0 + QCOMBT_ACTIVE_WINDOW_100NS, t0 + QCOMBT_ACTIVE_WINDOW_100NS, 0ULL) == 30000U);

    /* 6. Missed-IRQ fast recovery (2ms for 64ms) - NEVER permanent sticky 100ms! */
    uint64_t fastUntil = t0 + QCOMBT_RECOVERY_WINDOW_100NS;
    assert(qcombt_rx_wait_timeout_ms(1, 1, 0, t0, t0 + QCOMBT_ACTIVE_WINDOW_100NS, fastUntil) == 2U);
    assert(qcombt_rx_wait_timeout_ms(1, 1, 1, t0, 0ULL, fastUntil) == 2U);
    /* Once recovery window expires, normal policy is automatically restored */
    assert(qcombt_rx_wait_timeout_ms(1, 1, 0, fastUntil, 0ULL, fastUntil) == 1000U);
    assert(qcombt_rx_wait_timeout_ms(1, 1, 1, fastUntil, 0ULL, fastUntil) == 30000U);

    /* 7. H4 resync decoupled from short watchdog waits */
    assert(qcombt_should_resync_h4(0, t0 + 20000000ULL, t0) == 0);
    assert(qcombt_should_resync_h4(1, t0 + 160000ULL, t0) == 0); /* 16 ms partial frame preserved */
    assert(qcombt_should_resync_h4(1, t0 + 9999999ULL, t0) == 0);
    assert(qcombt_should_resync_h4(1, t0 + QCOMBT_H4_RESYNC_IDLE_100NS, t0) == 1); /* >= 1s idle resyncs */

    /* 8. TX watermark & RX RFR watermark invariants */
    assert(qcombt_tx_watermark_words(48U) == 24U);
    assert(qcombt_tx_watermark_words(16U) == 8U);
    assert(qcombt_tx_watermark_words(8U) == 4U);
    assert(qcombt_tx_watermark_words(4U) == 2U);
    assert(qcombt_rx_rfr_watermark_words(48U) == 24U);
    assert(qcombt_rx_rfr_watermark_words(16U) == 8U);
    assert(qcombt_rx_rfr_watermark_words(8U) == 6U);
    assert(qcombt_rx_rfr_watermark_words(4U) == 2U);

    /* 9. GENI RX IRQ clear mask acknowledges LAST & FIFO error bits independently of RX_LAST metadata */
    assert(qcombt_rx_irq_clear_mask(QCOMBT_S_RX_FIFO_WATERMARK_BIT | QCOMBT_S_RX_FIFO_LAST_BIT)
           == (QCOMBT_S_RX_FIFO_WATERMARK_BIT | QCOMBT_S_RX_FIFO_LAST_BIT));
    assert(qcombt_rx_irq_clear_mask(QCOMBT_S_RX_FIFO_LAST_BIT) == QCOMBT_S_RX_FIFO_LAST_BIT);
    assert(qcombt_rx_irq_clear_mask(0x0F00003FU) == 0x0F00003FU);
    assert(qcombt_rx_irq_clear_mask(0xF0FFFFC0U) == 0U);
    assert(qcombt_rx_irq_clear_mask(0U) == 0U);

    printf("PASS: test_bt_rx_policy_host (all assertions passed)\n");
    return 0;
}
