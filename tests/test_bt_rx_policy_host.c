/*
 * test_bt_rx_policy_host.c - Host ASan+UBSan unit test for QcomBt7850 RX fallback timeout policy.
 */
#include <assert.h>
#include <stdio.h>
#include "QcomBtRxPolicy.h"

int main(void) {
    /* 1. No IRQ connected -> tight 2ms polling fallback */
    assert(qcombt_rx_fallback_timeout_ms(0, 0U, 0U, 0, 0) == 2U);
    assert(qcombt_rx_fallback_timeout_ms(0, 100U, 0U, 1, 1) == 2U);

    /* 2. IRQ connected but 0 IRQs observed yet -> 500ms initial check */
    assert(qcombt_rx_fallback_timeout_ms(1, 0U, 0U, 0, 0) == 500U);
    assert(qcombt_rx_fallback_timeout_ms(1, 0U, 0U, 1, 0) == 500U);

    /* 3. Proven IRQ-driven RX, screen ON -> 1000ms (strictly < Windows 2-4s HCI cmd timeout) */
    assert(qcombt_rx_fallback_timeout_ms(1, 1U, 0U, 0, 0) == 1000U);
    assert(qcombt_rx_fallback_timeout_ms(1, 9999U, 0U, 0, 0) == 1000U);

    /* 4. Proven IRQ-driven RX, screen OFF or Modern Standby -> 30000ms (0.03 Hz) */
    assert(qcombt_rx_fallback_timeout_ms(1, 10U, 0U, 1, 0) == 30000U);
    assert(qcombt_rx_fallback_timeout_ms(1, 10U, 0U, 0, 1) == 30000U);
    assert(qcombt_rx_fallback_timeout_ms(1, 10U, 0U, 1, 1) == 30000U);

    /* 5. Missed-IRQ self-heal: any fallback RX hit tightens back to 100ms */
    assert(qcombt_rx_fallback_timeout_ms(1, 10U, 1U, 0, 0) == 100U);
    assert(qcombt_rx_fallback_timeout_ms(1, 10U, 1U, 1, 1) == 100U);

    /* 6. TX watermark & RX RFR watermark invariants */
    assert(qcombt_tx_watermark_words(48U) == 24U);
    assert(qcombt_tx_watermark_words(16U) == 8U);
    assert(qcombt_tx_watermark_words(8U) == 4U);
    assert(qcombt_tx_watermark_words(4U) == 2U);
    assert(qcombt_rx_rfr_watermark_words(48U) == 24U);
    assert(qcombt_rx_rfr_watermark_words(16U) == 8U);
    assert(qcombt_rx_rfr_watermark_words(8U) == 6U);
    assert(qcombt_rx_rfr_watermark_words(4U) == 2U);

    /* 7. GENI RX IRQ clear mask never wipes S_RX_FIFO_LAST when RX_LAST status bit is clear */
    assert(qcombt_rx_irq_clear_mask(QCOMBT_S_RX_FIFO_WATERMARK_BIT | QCOMBT_S_RX_FIFO_LAST_BIT, 0x00000002U)
           == QCOMBT_S_RX_FIFO_WATERMARK_BIT);
    assert(qcombt_rx_irq_clear_mask(QCOMBT_S_RX_FIFO_WATERMARK_BIT | QCOMBT_S_RX_FIFO_LAST_BIT, QCOMBT_RX_FIFO_LAST_STATUS_BIT | 0x1U)
           == (QCOMBT_S_RX_FIFO_WATERMARK_BIT | QCOMBT_S_RX_FIFO_LAST_BIT));
    assert(qcombt_rx_irq_clear_mask(0U, QCOMBT_RX_FIFO_LAST_STATUS_BIT | 0x1U) == 0U);

    printf("PASS: test_bt_rx_policy_host (all 21 assertions passed)\n");
    return 0;
}
