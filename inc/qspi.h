#ifndef CHIPYOURLUCK_QSPI_H
#define CHIPYOURLUCK_QSPI_H

#include <stddef.h>
#include <stdint.h>

typedef enum {
    QSPI_OK = 0,
    QSPI_ERR_ARGUMENT = -1,
    QSPI_ERR_NOT_READY = -2,
    QSPI_ERR_TIMEOUT = -3,
    QSPI_ERR_HARDWARE = -4,
    QSPI_ERR_TIMEBASE = -5
} qspi_status_t;

/* After clock_init() and sysTick_init(). Request an upper limit for SCK. */
qspi_status_t qspi_init(uint32_t max_sck_hz);
uint32_t qspi_get_actual_hz(void);

/* Synchronous, single caller, mode 0 SDR quad data. One frame, 1..64 bytes.
 * An external CS (if selected in board_spi.h) is owned by the caller.
 * Reinitialize after a transfer error before retrying.
 */
qspi_status_t qspi_write_quad(const uint8_t *data, size_t length);
uint32_t qspi_get_last_flags(void);

#endif
