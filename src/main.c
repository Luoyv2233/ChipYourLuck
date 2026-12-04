#include "app_config.h"
#include "clock.h"
#include "led.h"
#include "millis.h"
#include "systick.h"
#include "test.h"

/* Debugger watch: 1 = booting, -1 = clock, -2 = TC0, 0 = ready. */
volatile int g_boot_status = 1;

int main(void)
{
    led_init();
    if (!clock_init()) {
        g_boot_status = -1;
        led_on();
        for (;;) {}
    }

    struct SysTickTimer short_timer;
    sysTick_init(&short_timer);
    if (!millis_init()) {
        g_boot_status = -2;
        led_on();
        for (;;) {}
    }
    g_boot_status = 0;

#if APP_TEST_MODE == APP_TEST_LED
    uint32_t last_toggle_ms = millis();
#else
    board_test_start();
#endif
    for (;;) {
        uint32_t now = millis();
#if APP_TEST_MODE == APP_TEST_LED
        if ((uint32_t)(now - last_toggle_ms) >= 2000U) {
            last_toggle_ms = now;
            led_toggle();
        }
#else
        board_test_poll(now);
        if (g_test.status != 0) {
            led_on();
        }
#endif
    }
}
