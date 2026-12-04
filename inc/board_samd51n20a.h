#ifndef CHIPYOURLUCK_BOARD_SAMD51N20A_H
#define CHIPYOURLUCK_BOARD_SAMD51N20A_H

/* Planned production routing. Included only for the N20A mapping check or
 * future board support. These definitions do not configure any GPIOs.
 */
#include <xc.h>

#define MAIN_BOARD_SDHC_REGS           SDHC1_REGS
#define MAIN_BOARD_SDHC_BUS_WIDTH      4U
#define MAIN_BOARD_SD_CLK_PIN          PIN_PA21I_SDHC1_SDCK
#define MAIN_BOARD_SD_CLK_MUX          MUX_PA21I_SDHC1_SDCK
#define MAIN_BOARD_SD_CMD_PIN          PIN_PA20I_SDHC1_SDCMD
#define MAIN_BOARD_SD_CMD_MUX          MUX_PA20I_SDHC1_SDCMD
#define MAIN_BOARD_SD_DAT0_PIN         PIN_PB18I_SDHC1_SDDAT0
#define MAIN_BOARD_SD_DAT0_MUX         MUX_PB18I_SDHC1_SDDAT0
#define MAIN_BOARD_SD_DAT1_PIN         PIN_PB19I_SDHC1_SDDAT1
#define MAIN_BOARD_SD_DAT1_MUX         MUX_PB19I_SDHC1_SDDAT1
#define MAIN_BOARD_SD_DAT2_PIN         PIN_PB20I_SDHC1_SDDAT2
#define MAIN_BOARD_SD_DAT2_MUX         MUX_PB20I_SDHC1_SDDAT2
#define MAIN_BOARD_SD_DAT3_PIN         PIN_PB21I_SDHC1_SDDAT3
#define MAIN_BOARD_SD_DAT3_MUX         MUX_PB21I_SDHC1_SDDAT3
/* Card detection TBD. */

#define MAIN_BOARD_LCD_CS_PIN          PIN_PB11
/* Main LCD PB11 policy TBD (QSPI peripheral or GPIO).
 * Prize LCD CS uses the 595 chain. Confirm CS/RST bit mapping, polarities,
 * latch startup level, and OE / reset / initial output state on the PCB.
 * RNBD350 UART instance, pins and RTS/CTS are also board integration points.
 */

#endif
