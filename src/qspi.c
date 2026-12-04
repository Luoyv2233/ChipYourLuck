#include "qspi.h"
#include "board_spi.h"
#include "clock.h"
#include "systick.h"

#define QSPI_WAIT_US 10000U
#define QSPI_MAX_POLLS 100000U
#define QSPI_MAX_WRITE 64U

static uint32_t sck_hz;
static uint32_t last_flags;

static qspi_status_t wait_flags(uint32_t wanted_flags)
{
    struct SysTickTimer timer;
    sysTick_set_start_value(&timer);

    // Limit the number of polls in case SysTick stops counting.
    for (uint32_t attempts = 0U; attempts < QSPI_MAX_POLLS; attempts++) {
        last_flags = QSPI_REGS->QSPI_INTFLAG;

        if ((last_flags & QSPI_INTFLAG_ERROR_Msk) != 0U) {
            return QSPI_ERR_HARDWARE;
        }

        if ((PAC_REGS->PAC_INTFLAGC & PAC_INTFLAGC_QSPI_Msk) != 0U) {
            return QSPI_ERR_HARDWARE;
        }

        // Every requested flag must be set.
        if ((last_flags & wanted_flags) == wanted_flags) {
            return QSPI_OK;
        }

        if (sysTick_get_time_difference_us(&timer) >= QSPI_WAIT_US) {
            return QSPI_ERR_TIMEOUT;
        }
    }

    return QSPI_ERR_TIMEBASE;
}

qspi_status_t qspi_init(uint32_t max_sck_hz)
{
    // QSPI uses the CPU clock in SDR mode (DS60001507, section 37.5.3).
    uint32_t input_hz = SystemCoreClock;
    if (max_sck_hz == 0U || input_hz == 0U) {
        return QSPI_ERR_ARGUMENT;
    }

    // Round up the divisor so SCK stays at or below the requested speed.
    uint32_t divisor = input_hz / max_sck_hz;
    uint32_t remainder = input_hz % max_sck_hz;
    if (remainder != 0U) {
        divisor++;
    }

    if (divisor > 256U) {
        return QSPI_ERR_ARGUMENT;
    }

    uint32_t systick_mask = SysTick_CTRL_ENABLE_Msk | SysTick_CTRL_CLKSOURCE_Msk;
    if ((SysTick->CTRL & systick_mask) != systick_mask) {
        return QSPI_ERR_TIMEBASE;
    }

    if (SysTick->LOAD != 0xFFFFFFU) {
        return QSPI_ERR_TIMEBASE;
    }

    sck_hz = 0U;
    last_flags = 0U;
    MCLK_REGS->MCLK_APBBMASK |= MCLK_APBBMASK_PORT_Msk;
    MCLK_REGS->MCLK_AHBMASK |= MCLK_AHBMASK_QSPI_Msk;
    MCLK_REGS->MCLK_APBCMASK |= MCLK_APBCMASK_QSPI_Msk;
    PAC_REGS->PAC_INTFLAGC = PAC_INTFLAGC_QSPI_Msk;

    QSPI_REGS->QSPI_CTRLA = QSPI_CTRLA_SWRST_Msk;
    if (!clock_wait_register(&QSPI_REGS->QSPI_STATUS, QSPI_STATUS_ENABLE_Msk, 0U)) {
        return QSPI_ERR_TIMEOUT;
    }

    // BAUD stores the divider minus 1.
    QSPI_REGS->QSPI_BAUD = QSPI_BAUD_BAUD(divisor - 1U);

    // Use serial memory mode to send on four data lines through TXDATA.
    QSPI_REGS->QSPI_CTRLB = QSPI_CTRLB_MODE_MEMORY | QSPI_CTRLB_SMEMREG_Msk |
                          QSPI_CTRLB_CSMODE_LASTXFER;
    QSPI_REGS->QSPI_CTRLA = QSPI_CTRLA_ENABLE_Msk;
    if (!clock_wait_register(&QSPI_REGS->QSPI_STATUS, QSPI_STATUS_ENABLE_Msk,
                             QSPI_STATUS_ENABLE_Msk)) {
        return QSPI_ERR_TIMEOUT;
    }

    if ((PAC_REGS->PAC_INTFLAGC & PAC_INTFLAGC_QSPI_Msk) != 0U) {
        QSPI_REGS->QSPI_CTRLA = 0U;
        return QSPI_ERR_HARDWARE;
    }

    board_pin_mux(BOARD_QSPI_SCK_PIN, BOARD_QSPI_SCK_MUX, false);
    board_pin_mux(BOARD_QSPI_IO0_PIN, BOARD_QSPI_IO0_MUX, false);
    board_pin_mux(BOARD_QSPI_IO1_PIN, BOARD_QSPI_IO1_MUX, false);
    board_pin_mux(BOARD_QSPI_IO2_PIN, BOARD_QSPI_IO2_MUX, false);
    board_pin_mux(BOARD_QSPI_IO3_PIN, BOARD_QSPI_IO3_MUX, false);
#if BOARD_QSPI_CS_POLICY == BOARD_QSPI_CS_PERIPHERAL
    board_pin_mux(BOARD_QSPI_CS_PIN, BOARD_QSPI_CS_MUX, false);
#elif BOARD_QSPI_CS_POLICY != BOARD_QSPI_CS_EXTERNAL
#error "Select the board QSPI chip-select policy"
#endif

    sck_hz = input_hz / divisor;
    return QSPI_OK;
}

uint32_t qspi_get_actual_hz(void)
{
    return sck_hz;
}

uint32_t qspi_get_last_flags(void)
{
    return last_flags;
}

qspi_status_t qspi_write_quad(const uint8_t *data, size_t length)
{
    if (data == NULL || length == 0U || length > QSPI_MAX_WRITE) {
        return QSPI_ERR_ARGUMENT;
    }
    if (sck_hz == 0U) {
        return QSPI_ERR_NOT_READY;
    }

    // Writing a 1 clears each of these flags before the new frame.
    const uint32_t clear_flags = QSPI_INTFLAG_ERROR_Msk |
                                 QSPI_INTFLAG_CSRISE_Msk |
                                 QSPI_INTFLAG_INSTREND_Msk;
    QSPI_REGS->QSPI_INTFLAG = clear_flags;

    // Send only data, using all four data lines.
    uint32_t frame = QSPI_INSTRFRAME_WIDTH_QUAD_CMD;
    frame |= QSPI_INSTRFRAME_TFRTYPE_WRITE;
    frame |= QSPI_INSTRFRAME_DATAEN_Msk;
    QSPI_REGS->QSPI_INSTRFRAME = frame;

    // Read the frame settings back before writing TXDATA.
    (void)QSPI_REGS->QSPI_INSTRFRAME;

    qspi_status_t status = QSPI_OK;
    for (size_t i = 0U; i < length; i++) {
        status = wait_flags(QSPI_INTFLAG_DRE_Msk);
        if (status != QSPI_OK) {
            break;
        }
        QSPI_REGS->QSPI_TXDATA = data[i];
    }

    // Wait for the last bit before ending the frame.
    if (status == QSPI_OK) {
        status = wait_flags(QSPI_INTFLAG_TXC_Msk);
    }

    // LASTXFER ends the frame. Wait for both frame end and CS to rise.
    if (status == QSPI_OK) {
        QSPI_REGS->QSPI_CTRLA = QSPI_CTRLA_ENABLE_Msk | QSPI_CTRLA_LASTXFER_Msk;
        status = wait_flags(QSPI_INTFLAG_INSTREND_Msk | QSPI_INTFLAG_CSRISE_Msk);
    }

    // An error leaves QSPI disabled until the caller initializes it again.
    if (status != QSPI_OK) {
        QSPI_REGS->QSPI_CTRLA = 0U;
        sck_hz = 0U;
    }
    return status;
}
