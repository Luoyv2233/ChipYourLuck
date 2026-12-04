#include "shift595.h"
#include "board_spi.h"

// Each port group has 32 pins. LATCH_INDEX is the pin within its group.
#define LATCH_GROUP (BOARD_595_LATCH_PIN / 32U)
#define LATCH_INDEX (BOARD_595_LATCH_PIN % 32U)
#define LATCH_BIT   (1UL << LATCH_INDEX)

static bool initialized;

spi_status_t shift595_init(uint32_t hz)
{
    spi_config_t config = SPI_CONFIG_DEFAULT;
    config.baud_hz = hz;
    initialized = false;

    spi_status_t status = spi_init(SPI_BUS_595, &config);
    if (status != SPI_OK) {
        return status;
    }

    // Set the output low before making the latch pin a GPIO output.
    port_group_registers_t *latch_port = &PORT_REGS->GROUP[LATCH_GROUP];
    latch_port->PORT_OUTCLR = LATCH_BIT;
    latch_port->PORT_PINCFG[LATCH_INDEX] = 0U;
    latch_port->PORT_DIRSET = LATCH_BIT;
    initialized = true;

    return SPI_OK;
}

spi_status_t shift595_write24(uint32_t outputs)
{
    if (outputs > 0xFFFFFFU) {
        return SPI_ERR_ARGUMENT;
    }
    if (!initialized) {
        return SPI_ERR_NOT_READY;
    }

    // Send the high byte first. The uint8_t casts keep only the low 8 bits.
    uint8_t bytes[3];
    bytes[0] = (uint8_t)(outputs >> 16U);
    bytes[1] = (uint8_t)(outputs >> 8U);
    bytes[2] = (uint8_t)outputs;

    spi_status_t status = spi_write(SPI_BUS_595, bytes, sizeof bytes);
    if (status != SPI_OK) {
        return status;
    }

    // Pulse the latch only after SPI has sent all 24 bits.
    port_group_registers_t *latch_port = &PORT_REGS->GROUP[LATCH_GROUP];
    latch_port->PORT_OUTSET = LATCH_BIT;
    __DSB();

    // Keep the latch high for a few CPU cycles.
    for (unsigned i = 0U; i < 16U; i++) {
        __NOP();
    }
    latch_port->PORT_OUTCLR = LATCH_BIT;
    return SPI_OK;
}
