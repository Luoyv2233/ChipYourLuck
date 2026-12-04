#include "app_config.h"

#if APP_TEST_MODE != APP_TEST_LED
#include "test.h"
#include "led.h"
#include "qspi.h"
#include "shift595.h"
#include "uart.h"

volatile board_test_report_t g_test;

void board_test_start(void)
{
#if APP_TEST_MODE == APP_TEST_595
    g_test.status = shift595_init(400000U);
    g_test.actual_hz = spi_get_actual_baud_hz(SPI_BUS_595);
#elif APP_TEST_MODE == APP_TEST_QSPI
    g_test.status = qspi_init(4000000U);
    g_test.actual_hz = qspi_get_actual_hz();
#else
    g_test.status = uart_init() ? 0 : -1;
    if (g_test.status == 0) {
        uart_puts("Chip Your Luck Nano UART echo (115200 8N1)\r\n");
    }
#endif
}

void board_test_poll(uint32_t now)
{
    if (g_test.status != 0) {
        return;
    }

#if APP_TEST_MODE == APP_TEST_UART
    (void)now;
    uint8_t byte;
    if (uart_getc(&byte)) {
        uart_putc(byte);
        g_test.last_rx_byte = byte;
        ++g_test.completed;
        led_toggle();
    }
#else
    static uint32_t last_frame_ms;
    if ((uint32_t)(now - last_frame_ms) < 100U) {
        return;
    }
    last_frame_ms = now;
#if APP_TEST_MODE == APP_TEST_595
    g_test.status = shift595_write24(0xA5963CU);
#else
    const uint8_t pattern[] = {0x12U, 0x48U, 0xA5U, 0xF0U};
    g_test.status = qspi_write_quad(pattern, sizeof pattern);
    g_test.last_flags = qspi_get_last_flags();
#endif
    if (g_test.status == 0) {
        ++g_test.completed;
    }
#endif
}
#endif
