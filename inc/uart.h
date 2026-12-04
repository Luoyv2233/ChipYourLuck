#ifndef INC_UART
#define INC_UART

#include <stdbool.h>
#include <stdint.h>

/* Call after clock_init(). */
bool uart_init(void);
void uart_putc(uint8_t byte);
void uart_puts(const char *text);

bool uart_rx_ready(void);
/* Returns true and stores a received byte (including 0x00).
 * When no byte is ready, returns false and leaves the output untouched.
 */
bool uart_getc(uint8_t *byte);

#endif
