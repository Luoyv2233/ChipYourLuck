#include "rtc_calendar.h"

#include <stddef.h>
#include <xc.h>

#define CALENDAR_RTC (RTC_REGS->MODE2)

#define RTC_BASE_YEAR 2000U
#define RTC_MAX_YEAR  2063U

// BKUP[0] = this value when time is set
#define RTC_VALID_MARKER UINT32_C(0x43594C52)

static void wait_rtc_sync(uint32_t mask)
{
    while ((CALENDAR_RTC.RTC_SYNCBUSY & mask) != 0U) {
        // just wait
    }
}

static bool valid_date_time(const rtc_datetime_t *date_time)
{
    static const uint8_t days_in_month[] = {
        31U, 28U, 31U, 30U, 31U, 30U,
        31U, 31U, 30U, 31U, 30U, 31U
    };

    if (date_time == NULL) {
        return false;
    }

    if (date_time->year < RTC_BASE_YEAR ||
        date_time->year > RTC_MAX_YEAR) {
        return false;
    }

    if (date_time->month < 1U || date_time->month > 12U) {
        return false;
    }

    if (date_time->hour > 23U ||
        date_time->minute > 59U ||
        date_time->second > 59U) {
        return false;
    }

    uint8_t month_index = date_time->month - 1U; // January is month 1, but it is at index 0.
    uint8_t max_day = days_in_month[month_index];

    // leap year
    if (date_time->month == 2U && date_time->year % 4U == 0U) {
        max_day++;
    }

    return date_time->day >= 1U && date_time->day <= max_day;
}

void rtc_calendar_init(void)
{
    MCLK_REGS->MCLK_APBAMASK |= MCLK_APBAMASK_OSC32KCTRL_Msk |
                                MCLK_APBAMASK_RTC_Msk;

    uint16_t crystal = OSC32KCTRL_REGS->OSC32KCTRL_XOSC32K;

    // Set the startup time only if the crystal is off.
    if ((crystal & OSC32KCTRL_XOSC32K_ENABLE_Msk) == 0U) {
        crystal &= (uint16_t)~OSC32KCTRL_XOSC32K_STARTUP_Msk;
        crystal |= OSC32KCTRL_XOSC32K_STARTUP(2U);
    }

    // 1.024 kHz output, stays on in standby
    crystal &= (uint16_t)~OSC32KCTRL_XOSC32K_ONDEMAND_Msk;
    crystal |= OSC32KCTRL_XOSC32K_XTALEN_Msk;
    crystal |= OSC32KCTRL_XOSC32K_EN1K_Msk;
    crystal |= OSC32KCTRL_XOSC32K_RUNSTDBY_Msk;
    crystal |= OSC32KCTRL_XOSC32K_ENABLE_Msk;

    OSC32KCTRL_REGS->OSC32KCTRL_XOSC32K = crystal;

    while ((OSC32KCTRL_REGS->OSC32KCTRL_STATUS &
            OSC32KCTRL_STATUS_XOSC32KRDY_Msk) == 0U) {
    }

    wait_rtc_sync(RTC_MODE2_SYNCBUSY_SWRST_Msk |
                  RTC_MODE2_SYNCBUSY_ENABLE_Msk |
                  RTC_MODE2_SYNCBUSY_CLOCKSYNC_Msk);

    // 1024 ticks = 1 second, CLKREP = 0 for 24h
    const uint16_t calendar_config = RTC_MODE2_CTRLA_MODE_CLOCK |
                                     RTC_MODE2_CTRLA_PRESCALER_DIV1024 |
                                     RTC_MODE2_CTRLA_CLOCKSYNC_Msk;

    const uint16_t enabled_config = calendar_config |
                                    RTC_MODE2_CTRLA_ENABLE_Msk;

    const uint16_t settings_mask = RTC_MODE2_CTRLA_MODE_Msk |
                                    RTC_MODE2_CTRLA_PRESCALER_Msk |
                                    RTC_MODE2_CTRLA_CLOCKSYNC_Msk |
                                    RTC_MODE2_CTRLA_CLKREP_Msk |
                                    RTC_MODE2_CTRLA_MATCHCLR_Msk |
                                    RTC_MODE2_CTRLA_ENABLE_Msk;

    uint16_t current_control = CALENDAR_RTC.RTC_CTRLA;
    uint8_t current_source = OSC32KCTRL_REGS->OSC32KCTRL_RTCCTRL &
                             OSC32KCTRL_RTCCTRL_RTCSEL_Msk;

    bool settings_match = (current_control & settings_mask) == enabled_config;
    bool source_matches = current_source == OSC32KCTRL_RTCCTRL_RTCSEL_XOSC1K;

    // if the RTC is already set up, leave the time alone.
    if (settings_match && source_matches) {
        return;
    }

    // Turn off the RTC before changing its settings.
    uint16_t disabled_control = current_control &
                                (uint16_t)~RTC_MODE2_CTRLA_ENABLE_Msk;

    CALENDAR_RTC.RTC_CTRLA = disabled_control;
    wait_rtc_sync(RTC_MODE2_SYNCBUSY_ENABLE_Msk);

    CALENDAR_RTC.RTC_BKUP[0] = 0U;

    OSC32KCTRL_REGS->OSC32KCTRL_RTCCTRL =
        OSC32KCTRL_RTCCTRL_RTCSEL_XOSC1K;

    CALENDAR_RTC.RTC_CTRLA = calendar_config;
    wait_rtc_sync(RTC_MODE2_SYNCBUSY_CLOCKSYNC_Msk);

    CALENDAR_RTC.RTC_CTRLA = enabled_config;
    wait_rtc_sync(RTC_MODE2_SYNCBUSY_ENABLE_Msk);
}

bool rtc_calendar_set(const rtc_datetime_t *date_time)
{
    if (!valid_date_time(date_time)) {
        return false;
    }

    wait_rtc_sync(RTC_MODE2_SYNCBUSY_CLOCK_Msk);

    // mark time as invalid until the new time is saved.
    CALENDAR_RTC.RTC_BKUP[0] = 0U;

    // 2000 = 0, 2001 = 1
    uint16_t year_offset = date_time->year - RTC_BASE_YEAR;

    uint32_t clock_value = RTC_MODE2_CLOCK_YEAR(year_offset);
    clock_value |= RTC_MODE2_CLOCK_MONTH(date_time->month);
    clock_value |= RTC_MODE2_CLOCK_DAY(date_time->day);
    clock_value |= RTC_MODE2_CLOCK_HOUR(date_time->hour);
    clock_value |= RTC_MODE2_CLOCK_MINUTE(date_time->minute);
    clock_value |= RTC_MODE2_CLOCK_SECOND(date_time->second);

    CALENDAR_RTC.RTC_CLOCK = clock_value;
    wait_rtc_sync(RTC_MODE2_SYNCBUSY_CLOCK_Msk);

    // Writing a 1 clears the overflow flag.
    CALENDAR_RTC.RTC_INTFLAG = RTC_MODE2_INTFLAG_OVF_Msk;
    CALENDAR_RTC.RTC_BKUP[0] = RTC_VALID_MARKER;

    return true;
}

bool rtc_calendar_get(rtc_datetime_t *date_time)
{
    if (date_time == NULL) {
        return false;
    }

    if (CALENDAR_RTC.RTC_BKUP[0] != RTC_VALID_MARKER) {
        return false;
    }

    wait_rtc_sync(RTC_MODE2_SYNCBUSY_CLOCK_Msk);

    // Read CLOCK once so all fields come from the same moment.
    uint32_t clock_value = CALENDAR_RTC.RTC_CLOCK;

    if ((CALENDAR_RTC.RTC_INTFLAG & RTC_MODE2_INTFLAG_OVF_Msk) != 0U) {
        return false;
    }

    rtc_datetime_t result;

    // keep the bits for each field, then shift them down.
    uint32_t field_bits = clock_value & RTC_MODE2_CLOCK_YEAR_Msk;
    uint32_t year_offset = field_bits >> RTC_MODE2_CLOCK_YEAR_Pos;
    result.year = (uint16_t)(RTC_BASE_YEAR + year_offset);

    field_bits = clock_value & RTC_MODE2_CLOCK_MONTH_Msk;
    result.month = (uint8_t)(field_bits >> RTC_MODE2_CLOCK_MONTH_Pos);

    field_bits = clock_value & RTC_MODE2_CLOCK_DAY_Msk;
    result.day = (uint8_t)(field_bits >> RTC_MODE2_CLOCK_DAY_Pos);

    field_bits = clock_value & RTC_MODE2_CLOCK_HOUR_Msk;
    result.hour = (uint8_t)(field_bits >> RTC_MODE2_CLOCK_HOUR_Pos);

    field_bits = clock_value & RTC_MODE2_CLOCK_MINUTE_Msk;
    result.minute = (uint8_t)(field_bits >> RTC_MODE2_CLOCK_MINUTE_Pos);

    field_bits = clock_value & RTC_MODE2_CLOCK_SECOND_Msk;
    result.second = (uint8_t)(field_bits >> RTC_MODE2_CLOCK_SECOND_Pos);

    if (!valid_date_time(&result)) {
        return false;
    }

    *date_time = result;
    return true;
}