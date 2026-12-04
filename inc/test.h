#ifndef INC_TEST
#define INC_TEST

#include <stdint.h>

typedef struct {
    int32_t status;
    uint32_t actual_hz;
    uint32_t completed;
    uint32_t last_flags;
    uint8_t last_rx_byte;
} board_test_report_t;

extern volatile board_test_report_t g_test;
void board_test_start(void);
void board_test_poll(uint32_t now);

#endif
