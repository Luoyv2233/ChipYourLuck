#ifndef CHIPYOURLUCK_SPI_H
#define CHIPYOURLUCK_SPI_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Hardware routing for the 74HC595 chain lives in board_spi.h. */
typedef enum { SPI_BUS_595 = 0, SPI_BUS_COUNT } spi_bus_t;
typedef enum {
    SPI_OK = 0,
    SPI_ERR_ARGUMENT = -1,
    SPI_ERR_NOT_READY = -2,
    SPI_ERR_TIMEOUT = -3,
    SPI_ERR_HARDWARE = -4,
    SPI_ERR_TIMEBASE = -5,
    SPI_ERR_CLOCK = -6,
    SPI_ERR_UNSUPPORTED = -7,
    SPI_ERR_BUSY = -8,
    SPI_ERR_STATE = -9
} spi_status_t;
typedef enum {
    SPI_MODE_0 = 0, SPI_MODE_1, SPI_MODE_2, SPI_MODE_3
} spi_mode_t;
typedef enum { SPI_MSB_FIRST = 0, SPI_LSB_FIRST = 1 } spi_bit_order_t;
typedef struct {
    uint32_t baud_hz;     /* Requested maximum SCK, currently 93,750..12 MHz. */
    spi_mode_t mode;      /* Bit 1 = CPOL, bit 0 = CPHA. */
    spi_bit_order_t bit_order;
    uint32_t timeout_us;  /* 1,000..50,000 us PER hardware wait, not buffer. */
} spi_config_t;
#define SPI_CONFIG_DEFAULT {1000000U, SPI_MODE_0, SPI_MSB_FIRST, 10000U}

/* sysTick_init() must run first: CPU-clocked, free-running, LOAD=0xFFFFFF.
 * SystemCoreClock must match the CPU. DFLL48M must be enabled and accurate.
 * Simplified version: keep CPU clock, SystemCoreClock and SysTick FIXED
 * after the first spi_init(). GCLK3 is reserved for SPI at DFLL48M/1.
 * No per-transfer clock validation or automatic CPU-speed adaptation.
 * Finish CPU clock setup before init. If changing CPU speed later, end all
 * transactions first, update SystemCoreClock, then re-init the bus.
 * Other code must not reconfigure DFLL48M, GCLK3 or these SERCOM channels.
 * Blocking, single caller, 8-bit frames, no DMA/IRQs/sleep. Do not call in ISRs.
 * Keep every device CS inactive during init/configure. This is not an LCD,
 * SD-card, QSPI, LED or Bluetooth protocol driver.
 */
spi_status_t spi_init(spi_bus_t bus, const spi_config_t *config);
/* Reconfigure an initialized bus without resetting it or touching other buses.
 * Rejects an active transaction. Same limits as init. */
spi_status_t spi_configure(spi_bus_t bus, const spi_config_t *config);
uint32_t spi_get_actual_baud_hz(spi_bus_t bus);

/* Software CS: selected=true asserts the device's CS, false releases it.
 * Callback must be fast, must not fail, and must not call this driver.
 * The 595 storage clock uses shift595_write24(), outside this callback API.
 * Caller owns context for the entire transaction. Nested begin is rejected.
 * Each successful transfer waits for TXC; end releases CS. A detected hardware,
 * timeout or stopped-timer failure disables ONLY that bus and releases its CS.
 * External clock reconfiguration is not diagnosed by the transfer path.
 * Argument/unsupported errors do not release CS: caller must still call end.
 */
typedef void (*spi_cs_callback_t)(void *context, bool selected);
spi_status_t spi_begin_transaction(spi_bus_t bus, spi_cs_callback_t cs,
                                   void *context);
spi_status_t spi_end_transaction(spi_bus_t bus);

/* Raw transfers also work outside a transaction (e.g. a raw shift-register write).
 * tx==NULL sends dummy_byte; rx==NULL discards input; both NULL emits clocks.
 * The 595 has no receive path: rx must be NULL.
 * tx==rx supported; any other overlapping buffers are unsupported.
 * Valid bus + length==0 is a successful no-op, even before init.
 * SPI_OK guarantees last bit complete. A failure can follow a partial send;
 * inspect it, release any externally controlled CS, and re-init before retry.
 * Use short chunks to keep game inputs responsive. Long interrupt stalls
 * spanning a complete SysTick wrap can make timeout accounting inaccurate.
 */
spi_status_t spi_transfer(spi_bus_t bus, const uint8_t *tx, uint8_t *rx,
                          size_t length, uint8_t dummy_byte);
spi_status_t spi_transfer_byte(spi_bus_t bus, uint8_t tx, uint8_t *rx);
spi_status_t spi_write(spi_bus_t bus, const uint8_t *data, size_t length);
spi_status_t spi_read(spi_bus_t bus, uint8_t *data, size_t length,
                      uint8_t dummy_byte);

#ifdef __cplusplus
}
#endif
#endif
