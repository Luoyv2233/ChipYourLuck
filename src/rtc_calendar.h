#ifndef CHIPYOURLUCK_RTC_CALENDAR_H
#define CHIPYOURLUCK_RTC_CALENDAR_H

#include <stdbool.h>
#include <stdint.h>

typedef struct {
    uint16_t year; //2000-2063
    uint8_t month;
    uint8_t day;
    uint8_t hour;
    uint8_t minute;
    uint8_t second;
} rtc_datetime_t;

// call once during startup, before set/get.
void rtc_calendar_init(void);

// return false if the supplied date/time is invalid.
bool rtc_calendar_set(const rtc_datetime_t *date_time);

// return false if the clock has not been set or has wrapped.
bool rtc_calendar_get(rtc_datetime_t *date_time);

#endif