#ifndef INC_BOARD
#define INC_BOARD

#include <stdbool.h>
#include <stdint.h>
#include <xc.h>

/* SAM E51 Curiosity Nano (ATSAME51J20A). GPIO indices are not package pins.
 * See board_samd51n20a.h for the planned production-board signals.
 */
#define BOARD_DFLL_HZ            48000000UL
#define BOARD_SERVICE_GCLK       1U
#define BOARD_SERVICE_GCLK_DIV   1U
#define BOARD_SERVICE_GCLK_HZ    (BOARD_DFLL_HZ / BOARD_SERVICE_GCLK_DIV)

#define BOARD_LED_PIN            PIN_PA14

#define BOARD_UART_REGS          (&SERCOM5_REGS->USART_INT)
#define BOARD_UART_APB_REG       (&MCLK_REGS->MCLK_APBDMASK)
#define BOARD_UART_APB_MASK      MCLK_APBDMASK_SERCOM5_Msk
#define BOARD_UART_GCLK_CHANNEL  SERCOM5_GCLK_ID_CORE
#define BOARD_UART_TX_PIN        PIN_PB16C_SERCOM5_PAD0
#define BOARD_UART_TX_MUX        MUX_PB16C_SERCOM5_PAD0
#define BOARD_UART_RX_PIN        PIN_PB17C_SERCOM5_PAD1
#define BOARD_UART_RX_MUX        MUX_PB17C_SERCOM5_PAD1
#define BOARD_UART_TXPO          0U
#define BOARD_UART_RXPO          1U
#define BOARD_UART_BAUD          115200UL

/* TC0 and TC1 share this GCLK channel. Reserve TC0 for application uptime. */
#define BOARD_MILLIS_TC          (&TC0_REGS->COUNT16)
#define BOARD_MILLIS_APB_REG     (&MCLK_REGS->MCLK_APBAMASK)
#define BOARD_MILLIS_APB_MASK    MCLK_APBAMASK_TC0_Msk
#define BOARD_MILLIS_CHANNEL     TC0_GCLK_ID
#define BOARD_MILLIS_IRQ         TC0_IRQn
#define BOARD_MILLIS_HANDLER     TC0_Handler

static inline void board_pin_mux(uint8_t pin, uint8_t function, bool input)
{
    port_group_registers_t *port = &PORT_REGS->GROUP[pin / 32U];
    uint8_t index = pin % 32U;
    uint8_t shift = (index & 1U) * 4U;
    uint8_t value = port->PORT_PMUX[index / 2U];
    port->PORT_PMUX[index / 2U] = (uint8_t)(
        (value & (uint8_t)~(0x0FU << shift)) | (function << shift));
    port->PORT_PINCFG[index] = (uint8_t)(PORT_PINCFG_PMUXEN_Msk |
                                       (input ? PORT_PINCFG_INEN_Msk : 0U));
}

#endif
