#include "spi.h"
#include "board_spi.h"
#include "clock.h"

#define SPI_NO_PIN       0xFFU
#define SPI_SYSTICK_MASK 0x00FFFFFFU
#define SPI_STALL_LIMIT  100000U

typedef struct {
    sercom_spim_registers_t *regs;
    volatile uint32_t *apb_reg;
    uint32_t apb_mask;
    uint8_t channel;
    uint8_t mosi;
    uint8_t mosi_mux;
    uint8_t sck;
    uint8_t sck_mux;
    uint8_t miso;
    uint8_t miso_mux;
    uint8_t dopo;
    uint8_t dipo;
} spi_route_t;

// The 74HC595 chain only needs data out and a clock.
static const spi_route_t routes[SPI_BUS_COUNT] = {
    [SPI_BUS_595] = {
        .regs = BOARD_595_SPI_REGS,
        .apb_reg = BOARD_595_SPI_APB_REG,
        .apb_mask = BOARD_595_SPI_APB_MASK,
        .channel = BOARD_595_SPI_CHANNEL,
        .mosi = BOARD_595_DATA_PIN,
        .mosi_mux = BOARD_595_DATA_MUX,
        .sck = BOARD_595_CLOCK_PIN,
        .sck_mux = BOARD_595_CLOCK_MUX,
        .miso = SPI_NO_PIN,
        .miso_mux = 0U,
        .dopo = BOARD_595_SPI_DOPO,
        .dipo = 0U,
    }
};

typedef struct {
    bool ready;
    uint32_t baud_hz;
    uint32_t wait_ticks;
    spi_cs_callback_t cs;
    void *cs_context;
} spi_state_t;

static spi_state_t states[SPI_BUS_COUNT];

typedef struct {
    uint32_t previous;
    uint32_t elapsed;
    uint32_t stalled;
} spi_wait_t;

static bool bus_valid(spi_bus_t bus)
{
    return (unsigned)bus < SPI_BUS_COUNT;
}

static bool config_valid(const spi_config_t *config)
{
    if (config == NULL) {
        return false;
    }

    // The largest clock divider is 2 * 256. Round the minimum SCK up.
    uint32_t min_baud_hz = (BOARD_SPI_SOURCE_HZ + 511U) / 512U;
    if (config->baud_hz < min_baud_hz ||
        config->baud_hz > BOARD_SPI_MAX_BAUD_HZ) {
        return false;
    }

    if ((unsigned)config->mode > SPI_MODE_3 ||
        (unsigned)config->bit_order > SPI_LSB_FIRST) {
        return false;
    }

    return config->timeout_us >= 1000U && config->timeout_us <= 50000U;
}

static uint32_t baud_divisor(uint32_t hz)
{
    uint32_t denominator = 2U * hz;

    // Round up the divisor so SCK stays at or below the requested speed.
    return (BOARD_SPI_SOURCE_HZ + denominator - 1U) / denominator;
}

static bool timebase_valid(void)
{
    // SysTick must use the CPU clock and count down from its full 24-bit value.
    uint32_t mask = SysTick_CTRL_ENABLE_Msk | SysTick_CTRL_CLKSOURCE_Msk;
    if ((SysTick->CTRL & mask) != mask) {
        return false;
    }

    if (SysTick->LOAD != SPI_SYSTICK_MASK) {
        return false;
    }

    return SystemCoreClock >= 1000000U && SystemCoreClock <= 120000000U;
}

static void set_timeout(spi_state_t *state, uint32_t us)
{
    // Use 64 bits for the multiplication and round up to a whole tick.
    uint64_t clock_times_us = (uint64_t)SystemCoreClock * us;
    uint64_t ticks = (clock_times_us + 999999U) / 1000000U;
    state->wait_ticks = (uint32_t)ticks;
}

static spi_wait_t wait_begin(void)
{
    spi_wait_t timer;
    timer.previous = SysTick->VAL;
    timer.elapsed = 0U;
    timer.stalled = 0U;
    return timer;
}

static spi_status_t wait_step(const spi_state_t *state, spi_wait_t *timer)
{
    uint32_t now = SysTick->VAL;

    // Keep the low 24 bits so the difference works when SysTick wraps.
    uint32_t delta = (timer->previous - now) & SPI_SYSTICK_MASK;
    timer->previous = now;
    timer->elapsed += delta;

    // Give up if SysTick stops counting.
    if (delta == 0U) {
        timer->stalled++;
        if (timer->stalled >= SPI_STALL_LIMIT) {
            return SPI_ERR_TIMEBASE;
        }
    } else {
        timer->stalled = 0U;
    }

    if (timer->elapsed >= state->wait_ticks) {
        return SPI_ERR_TIMEOUT;
    }

    return SPI_OK;
}

static spi_status_t wait_register(const spi_state_t *state,
                                 volatile const uint32_t *reg,
                                 uint32_t mask, uint32_t expected)
{
    spi_wait_t timer = wait_begin();
    while ((*reg & mask) != expected) {
        spi_status_t result = wait_step(state, &timer);
        if (result != SPI_OK) {
            return result;
        }
    }
    return SPI_OK;
}

static spi_status_t wait_flag(const spi_route_t *route,
                             const spi_state_t *state, uint8_t flag)
{
    const sercom_spim_registers_t *regs = route->regs;
    spi_wait_t timer = wait_begin();
    while (true) {
        // Check for hardware errors before accepting the requested flag.
        if ((regs->SERCOM_STATUS & SERCOM_SPIM_STATUS_Msk) != 0U ||
            (regs->SERCOM_INTFLAG & SERCOM_SPIM_INTFLAG_ERROR_Msk) != 0U) {
            return SPI_ERR_HARDWARE;
        }

        if ((regs->SERCOM_INTFLAG & flag) != 0U) {
            return SPI_OK;
        }

        spi_status_t result = wait_step(state, &timer);
        if (result != SPI_OK) {
            return result;
        }
    }
}

static void release_cs(spi_state_t *state)
{
    if (state->cs != NULL) {
        state->cs(state->cs_context, false);
        state->cs = NULL;
        state->cs_context = NULL;
    }
}

static spi_status_t fail_bus(spi_bus_t bus, spi_status_t error)
{
    const spi_route_t *route = &routes[bus];
    spi_state_t *state = &states[bus];
    state->ready = false;
    state->baud_hz = 0U;
    route->regs->SERCOM_CTRLA &= ~SERCOM_SPIM_CTRLA_ENABLE_Msk;
    // Even if SysTick stopped, this wait can still end.
    (void)wait_register(state, &route->regs->SERCOM_SYNCBUSY,
                        SERCOM_SPIM_SYNCBUSY_ENABLE_Msk, 0U);
    release_cs(state);
    return error;
}

static spi_status_t enable_clock(const spi_route_t *route,
                                const spi_state_t *state)
{
    MCLK_REGS->MCLK_APBAMASK |= MCLK_APBAMASK_GCLK_Msk;
    MCLK_REGS->MCLK_APBBMASK |= MCLK_APBBMASK_PORT_Msk;
    *route->apb_reg |= route->apb_mask;

    spi_status_t result = wait_register(state, &OSCCTRL_REGS->OSCCTRL_STATUS,
                                        OSCCTRL_STATUS_DFLLRDY_Msk,
                                        OSCCTRL_STATUS_DFLLRDY_Msk);
    if (result != SPI_OK) {
        return result;
    }

    result = wait_register(state, &GCLK_REGS->GCLK_SYNCBUSY,
                           BOARD_SPI_GEN_SYNC, 0U);
    if (result != SPI_OK) {
        return result;
    }

    // Use the DFLL clock at full speed for SPI.
    const uint32_t generator_config = GCLK_GENCTRL_SRC(GCLK_GENCTRL_SRC_DFLL_Val) |
                                      GCLK_GENCTRL_DIV(1U) |
                                      GCLK_GENCTRL_GENEN_Msk;
    if (GCLK_REGS->GCLK_GENCTRL[BOARD_SPI_GENERATOR] != generator_config) {
        GCLK_REGS->GCLK_GENCTRL[BOARD_SPI_GENERATOR] = generator_config;
        result = wait_register(state, &GCLK_REGS->GCLK_SYNCBUSY,
                               BOARD_SPI_GEN_SYNC, 0U);
        if (result != SPI_OK) {
            return result;
        }
    }

    // Turn off the SERCOM clock channel before selecting its generator.
    GCLK_REGS->GCLK_PCHCTRL[route->channel] &= ~GCLK_PCHCTRL_CHEN_Msk;
    result = wait_register(state, &GCLK_REGS->GCLK_PCHCTRL[route->channel],
                           GCLK_PCHCTRL_CHEN_Msk, 0U);
    if (result != SPI_OK) {
        return result;
    }

    GCLK_REGS->GCLK_PCHCTRL[route->channel] =
        GCLK_PCHCTRL_GEN(BOARD_SPI_GENERATOR) | GCLK_PCHCTRL_CHEN_Msk;
    return wait_register(state, &GCLK_REGS->GCLK_PCHCTRL[route->channel],
                         GCLK_PCHCTRL_CHEN_Msk, GCLK_PCHCTRL_CHEN_Msk);
}

static spi_status_t apply_config(spi_bus_t bus, const spi_config_t *config)
{
    const spi_route_t *route = &routes[bus];
    spi_state_t *state = &states[bus];
    sercom_spim_registers_t *regs = route->regs;
    uint32_t divisor = baud_divisor(config->baud_hz);

    // Pick the SERCOM pads for data in and data out.
    uint32_t control_a = SERCOM_SPIM_CTRLA_MODE_SPI_MASTER;
    control_a |= SERCOM_SPIM_CTRLA_DOPO(route->dopo);
    control_a |= SERCOM_SPIM_CTRLA_DIPO(route->dipo);
    control_a |= SERCOM_SPIM_CTRLA_IBON_Msk;

    // Modes 1 and 3 sample on the second clock edge.
    if (config->mode == SPI_MODE_1 || config->mode == SPI_MODE_3) {
        control_a |= SERCOM_SPIM_CTRLA_CPHA_Msk;
    }

    // Modes 2 and 3 keep the clock high between transfers.
    if (config->mode == SPI_MODE_2 || config->mode == SPI_MODE_3) {
        control_a |= SERCOM_SPIM_CTRLA_CPOL_Msk;
    }

    if (config->bit_order == SPI_LSB_FIRST) {
        control_a |= SERCOM_SPIM_CTRLA_DORD_Msk;
    }

    // Disable SPI and wait before writing the new settings.
    regs->SERCOM_CTRLA &= ~SERCOM_SPIM_CTRLA_ENABLE_Msk;
    spi_status_t result = wait_register(state, &regs->SERCOM_SYNCBUSY,
                                        SERCOM_SPIM_SYNCBUSY_ENABLE_Msk, 0U);
    if (result != SPI_OK) {
        return fail_bus(bus, result);
    }

    regs->SERCOM_CTRLA = control_a;
    regs->SERCOM_CTRLB = SERCOM_SPIM_CTRLB_CHSIZE_8_BIT;
    result = wait_register(state, &regs->SERCOM_SYNCBUSY,
                           SERCOM_SPIM_SYNCBUSY_CTRLB_Msk, 0U);
    if (result != SPI_OK) {
        return fail_bus(bus, result);
    }

    // BAUD stores the divider minus 1.
    regs->SERCOM_BAUD = (uint8_t)(divisor - 1U);
    regs->SERCOM_CTRLA |= SERCOM_SPIM_CTRLA_ENABLE_Msk;
    result = wait_register(state, &regs->SERCOM_SYNCBUSY,
                           SERCOM_SPIM_SYNCBUSY_ENABLE_Msk, 0U);
    if (result != SPI_OK) {
        return fail_bus(bus, result);
    }

    // Only enable receive if the board has a MISO pin for this bus.
    if (route->miso != SPI_NO_PIN) {
        regs->SERCOM_CTRLB |= SERCOM_SPIM_CTRLB_RXEN_Msk;
        result = wait_register(state, &regs->SERCOM_SYNCBUSY,
                               SERCOM_SPIM_SYNCBUSY_CTRLB_Msk, 0U);
        if (result != SPI_OK) {
            return fail_bus(bus, result);
        }

        result = wait_register(state, &regs->SERCOM_CTRLB,
                               SERCOM_SPIM_CTRLB_RXEN_Msk, SERCOM_SPIM_CTRLB_RXEN_Msk);
        if (result != SPI_OK) {
            return fail_bus(bus, result);
        }
    }

    state->baud_hz = BOARD_SPI_SOURCE_HZ / (2U * divisor);
    state->ready = true;
    return SPI_OK;
}

spi_status_t spi_init(spi_bus_t bus, const spi_config_t *config)
{
    if (!bus_valid(bus) || !config_valid(config)) {
        return SPI_ERR_ARGUMENT;
    }

    spi_state_t *state = &states[bus];
    const spi_route_t *route = &routes[bus];
    if (state->cs != NULL) {
        return SPI_ERR_BUSY;
    }

    if (!timebase_valid()) {
        return SPI_ERR_TIMEBASE;
    }

    if ((OSCCTRL_REGS->OSCCTRL_DFLLCTRLA & OSCCTRL_DFLLCTRLA_ENABLE_Msk) == 0U) {
        return SPI_ERR_CLOCK;
    }

    state->ready = false;
    state->baud_hz = 0U;
    set_timeout(state, config->timeout_us);
    spi_status_t result = enable_clock(route, state);
    if (result != SPI_OK) {
        return result;
    }

    sercom_spim_registers_t *regs = route->regs;
    regs->SERCOM_CTRLA &= ~SERCOM_SPIM_CTRLA_ENABLE_Msk;
    result = wait_register(state, &regs->SERCOM_SYNCBUSY,
                           SERCOM_SPIM_SYNCBUSY_ENABLE_Msk, 0U);
    if (result != SPI_OK) {
        return fail_bus(bus, result);
    }

    // Wait for both reset bits to clear before using the SERCOM.
    regs->SERCOM_CTRLA = SERCOM_SPIM_CTRLA_SWRST_Msk;
    result = wait_register(state, &regs->SERCOM_SYNCBUSY,
                           SERCOM_SPIM_SYNCBUSY_SWRST_Msk, 0U);
    if (result != SPI_OK) {
        return fail_bus(bus, result);
    }

    result = wait_register(state, &regs->SERCOM_CTRLA,
                           SERCOM_SPIM_CTRLA_SWRST_Msk, 0U);
    if (result != SPI_OK) {
        return fail_bus(bus, result);
    }

    board_pin_mux(route->mosi, route->mosi_mux, false);
    board_pin_mux(route->sck, route->sck_mux, false);
    if (route->miso != SPI_NO_PIN) {
        board_pin_mux(route->miso, route->miso_mux, true);
    }

    return apply_config(bus, config);
}

spi_status_t spi_configure(spi_bus_t bus, const spi_config_t *config)
{
    if (!bus_valid(bus) || !config_valid(config)) {
        return SPI_ERR_ARGUMENT;
    }

    spi_state_t *state = &states[bus];
    if (state->cs != NULL) {
        return SPI_ERR_BUSY;
    }

    if (!state->ready) {
        return SPI_ERR_NOT_READY;
    }

    set_timeout(state, config->timeout_us);
    return apply_config(bus, config);
}

uint32_t spi_get_actual_baud_hz(spi_bus_t bus)
{
    if (!bus_valid(bus) || !states[bus].ready) {
        return 0U;
    }

    return states[bus].baud_hz;
}

spi_status_t spi_begin_transaction(spi_bus_t bus, spi_cs_callback_t cs, void *context)
{
    if (!bus_valid(bus) || cs == NULL) {
        return SPI_ERR_ARGUMENT;
    }

    spi_state_t *state = &states[bus];
    if (state->cs != NULL) {
        return SPI_ERR_BUSY;
    }

    if (!state->ready) {
        return SPI_ERR_NOT_READY;
    }

    // Save the chip-select callback so end and error handling can release it.
    state->cs = cs;
    state->cs_context = context;
    cs(context, true);
    return SPI_OK;
}

spi_status_t spi_end_transaction(spi_bus_t bus)
{
    if (!bus_valid(bus)) {
        return SPI_ERR_ARGUMENT;
    }

    if (states[bus].cs == NULL) {
        return SPI_ERR_STATE;
    }

    release_cs(&states[bus]);
    return SPI_OK;
}

spi_status_t spi_transfer(spi_bus_t bus, const uint8_t *tx, uint8_t *rx,
                         size_t length, uint8_t dummy_byte)
{
    if (!bus_valid(bus)) {
        return SPI_ERR_ARGUMENT;
    }

    if (length == 0U) {
        return SPI_OK;
    }

    const spi_route_t *route = &routes[bus];
    bool can_receive = route->miso != SPI_NO_PIN;
    if (!can_receive && rx != NULL) {
        return SPI_ERR_UNSUPPORTED;
    }

    spi_state_t *state = &states[bus];
    if (!state->ready) {
        return SPI_ERR_NOT_READY;
    }

    sercom_spim_registers_t *regs = route->regs;
    for (size_t i = 0U; i < length; i++) {
        // DRE means the data register can take the next byte.
        spi_status_t result = wait_flag(route, state, SERCOM_SPIM_INTFLAG_DRE_Msk);
        if (result != SPI_OK) {
            return fail_bus(bus, result);
        }

        uint8_t outgoing = dummy_byte;
        if (tx != NULL) {
            outgoing = tx[i];
        }
        regs->SERCOM_DATA = outgoing;

        if (can_receive) {
            result = wait_flag(route, state, SERCOM_SPIM_INTFLAG_RXC_Msk);
            if (result != SPI_OK) {
                return fail_bus(bus, result);
            }

            // Read the byte even if the caller discards it, so RX cannot overflow.
            uint8_t received = (uint8_t)regs->SERCOM_DATA;
            if (rx != NULL) {
                rx[i] = received;
            }
        }
    }

    // TXC means the last bit has gone out on the wire.
    spi_status_t result = wait_flag(route, state, SERCOM_SPIM_INTFLAG_TXC_Msk);
    if (result != SPI_OK) {
        return fail_bus(bus, result);
    }

    return SPI_OK;
}

spi_status_t spi_transfer_byte(spi_bus_t bus, uint8_t tx, uint8_t *rx)
{
    return spi_transfer(bus, &tx, rx, 1U, 0xFFU);
}

spi_status_t spi_write(spi_bus_t bus, const uint8_t *data, size_t length)
{
    if (length != 0U && data == NULL) {
        return SPI_ERR_ARGUMENT;
    }

    return spi_transfer(bus, data, NULL, length, 0xFFU);
}

spi_status_t spi_read(spi_bus_t bus, uint8_t *data, size_t length, uint8_t dummy_byte)
{
    if (length != 0U && data == NULL) {
        return SPI_ERR_ARGUMENT;
    }

    return spi_transfer(bus, NULL, data, length, dummy_byte);
}
