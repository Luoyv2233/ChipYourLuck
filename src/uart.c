#include "uart.h"
#include "board.h"
#include "clock.h"
#include <stddef.h>

#define UART_REGS BOARD_UART_REGS

static uint16_t uart_baud_value(uint32_t clock_hz, uint32_t baud)
{
    /* 16x oversampling, arithmetic mode. Round to the nearest setting. */
    uint64_t scaled = 65536ULL * 16U * baud + clock_hz / 2U;
    return (uint16_t)(65536U - scaled / clock_hz);
}

bool uart_init(void)
{
    mclk_enable_bus_clock(BOARD_UART_APB_REG, BOARD_UART_APB_MASK);
    if (!gclk_enable_peripheral_channel(BOARD_UART_GCLK_CHANNEL, BOARD_SERVICE_GCLK)) {
        return false;
    }
    UART_REGS->SERCOM_CTRLA = SERCOM_USART_INT_CTRLA_SWRST_Msk;
    if (!clock_wait_register(&UART_REGS->SERCOM_SYNCBUSY,
                             SERCOM_USART_INT_SYNCBUSY_SWRST_Msk, 0U)) {
        return false;
    }

    board_pin_mux(BOARD_UART_TX_PIN, BOARD_UART_TX_MUX, false);
    board_pin_mux(BOARD_UART_RX_PIN, BOARD_UART_RX_MUX, true);
    UART_REGS->SERCOM_CTRLA = SERCOM_USART_INT_CTRLA_MODE_USART_INT_CLK |
        SERCOM_USART_INT_CTRLA_TXPO(BOARD_UART_TXPO) |
        SERCOM_USART_INT_CTRLA_RXPO(BOARD_UART_RXPO) | SERCOM_USART_INT_CTRLA_DORD_Msk;
    UART_REGS->SERCOM_CTRLB = SERCOM_USART_INT_CTRLB_TXEN_Msk |
                              SERCOM_USART_INT_CTRLB_RXEN_Msk;
    if (!clock_wait_register(&UART_REGS->SERCOM_SYNCBUSY,
                             SERCOM_USART_INT_SYNCBUSY_CTRLB_Msk, 0U)) {
        return false;
    }
    UART_REGS->SERCOM_BAUD = uart_baud_value(BOARD_SERVICE_GCLK_HZ, BOARD_UART_BAUD);
    UART_REGS->SERCOM_CTRLA |= SERCOM_USART_INT_CTRLA_ENABLE_Msk;
    return clock_wait_register(&UART_REGS->SERCOM_SYNCBUSY,
                               SERCOM_USART_INT_SYNCBUSY_ENABLE_Msk, 0U);
}

void uart_putc(uint8_t byte)
{
    while ((UART_REGS->SERCOM_INTFLAG & SERCOM_USART_INT_INTFLAG_DRE_Msk) == 0U) {
    }
    UART_REGS->SERCOM_DATA = byte;
}

void uart_puts(const char *text)
{
    while (*text != '\0') {
        uart_putc((uint8_t)*text++);
    }
}

bool uart_rx_ready(void)
{
    return (UART_REGS->SERCOM_INTFLAG & SERCOM_USART_INT_INTFLAG_RXC_Msk) != 0U;
}

bool uart_getc(uint8_t *byte)
{
    if (byte == NULL || !uart_rx_ready()) {
        return false;
    }
    *byte = (uint8_t)UART_REGS->SERCOM_DATA;
    return true;
}
