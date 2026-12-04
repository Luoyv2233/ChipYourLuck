#ifndef CHIPYOURLUCK_MILLIS_H
#define CHIPYOURLUCK_MILLIS_H

#include <stdbool.h>
#include <stdint.h>

/* Call once at boot after clock_init(). Keep the TC0 interrupt serviced. */
bool millis_init(void);

/* Unsigned subtraction works across wrap for intervals below 2^32 ms. */
uint32_t millis(void);

#endif
