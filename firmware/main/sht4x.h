#pragma once

#include <stdbool.h>
#include "esp_err.h"

/* Sensirion SHT40 / SHT41 / SHT45 driver over QWIIC I2C (SDA=GPIO3, SCL=GPIO2) */
esp_err_t sht4x_init(void);
bool sht4x_is_present(void);
esp_err_t sht4x_read(float *temp_c, float *humidity_pct);
