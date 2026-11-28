#pragma once

/*
 * Official pinout for LilyGO T-SIM7080G-S3-Standard (H795)
 * Source: Xinyuan-LilyGO/LilyGo-Modem-Series (LILYGO_SIM7080G_S3_STAN)
 *
 * NOTE: Unlike the older H606 variant, the H795 Standard board has NO AXP2101 PMU.
 * Modem power is controlled via BOARD_PWRKEY_PIN (GPIO 46) and battery voltage is
 * available both via GPIO 8 (ADC1_CH7) and modem AT+CBC.
 */

#define BOARD_MODEL_NAME          "LilyGO T-SIM7080G-S3-Standard (H795)"

/* SIM7080G Modem UART & Control */
#define MODEM_UART_NUM            UART_NUM_1
#define MODEM_BAUDRATE            115200
#define MODEM_TX_PIN              4   /* ESP32-S3 TX -> SIM7080G RX */
#define MODEM_RX_PIN              5   /* ESP32-S3 RX <- SIM7080G TX */
#define MODEM_RING_PIN            6
#define MODEM_DTR_PIN             7
#define MODEM_PWRKEY_PIN          46

/* SIM7080G timing (ms) */
#define MODEM_POWERON_PULSE_MS    1000
#define MODEM_POWEROFF_PULSE_MS   1300
#define MODEM_START_WAIT_MS       3000

/* SIM7080G internal GPIO for active GPS antenna power (AT+SGPIO=0,5,1,1) */
#define MODEM_GPS_ENABLE_GPIO     5
#define MODEM_GPS_ENABLE_LEVEL    1

/* Analog inputs (voltage dividers on PCB) */
#define BOARD_BAT_ADC_PIN         8   /* ADC1_CHANNEL_7 */
#define BOARD_SOLAR_ADC_PIN       18  /* ADC2_CHANNEL_7 */

/* QWIIC I2C (fixed on PCB) */
#define BOARD_I2C_SDA_PIN         3
#define BOARD_I2C_SCL_PIN         2

/* SD Card SPI */
#define BOARD_SD_CS_PIN           10
#define BOARD_SD_MOSI_PIN         11
#define BOARD_SD_SCK_PIN          12
#define BOARD_SD_MISO_PIN         13
