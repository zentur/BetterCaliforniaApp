#include "sht4x.h"
#include "board_pins.h"

#include <stdint.h>
#include "driver/i2c_master.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"

static const char *TAG = "sht4x";

#define SHT4X_CMD_MEASURE_HIGH_PREC 0xFD
#define SHT4X_CMD_SOFT_RESET        0x94

static i2c_master_bus_handle_t s_bus = NULL;
static i2c_master_dev_handle_t s_dev = NULL;
static SemaphoreHandle_t s_lock = NULL;
static bool s_present = false;
static uint8_t s_addr = 0;

static uint8_t sht4x_crc8(const uint8_t *data, size_t len) {
    uint8_t crc = 0xFF;
    for (size_t i = 0; i < len; i++) {
        crc ^= data[i];
        for (int b = 0; b < 8; b++) {
            crc = (crc & 0x80) ? (uint8_t)((crc << 1) ^ 0x31) : (uint8_t)(crc << 1);
        }
    }
    return crc;
}

esp_err_t sht4x_init(void) {
    if (s_bus) return s_present ? ESP_OK : ESP_ERR_NOT_FOUND;

    s_lock = xSemaphoreCreateMutex();
    if (!s_lock) return ESP_ERR_NO_MEM;

    i2c_master_bus_config_t bus_cfg = {
        .i2c_port = I2C_NUM_0,
        .sda_io_num = BOARD_I2C_SDA_PIN,
        .scl_io_num = BOARD_I2C_SCL_PIN,
        .clk_source = I2C_CLK_SRC_DEFAULT,
        .glitch_ignore_cnt = 7,
        .flags.enable_internal_pullup = true,
    };
    esp_err_t err = i2c_new_master_bus(&bus_cfg, &s_bus);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "I2C bus init failed on SDA=%d SCL=%d (%s)",
                 BOARD_I2C_SDA_PIN, BOARD_I2C_SCL_PIN, esp_err_to_name(err));
        return err;
    }

    ESP_LOGI(TAG, "Scanning QWIIC I2C bus (SDA=%d, SCL=%d)...", BOARD_I2C_SDA_PIN, BOARD_I2C_SCL_PIN);
    int found_any = 0;
    for (uint8_t a = 0x08; a <= 0x77; a++) {
        if (i2c_master_probe(s_bus, a, 30) == ESP_OK) {
            ESP_LOGI(TAG, "  I2C device detected at 0x%02X", a);
            found_any++;
            if ((a == 0x44 || a == 0x45) && s_addr == 0) {
                s_addr = a;
            }
        }
    }

    if (s_addr == 0) {
        ESP_LOGW(TAG, "No SHT4x sensor found at 0x44/0x45 (total I2C devices=%d)", found_any);
        return ESP_ERR_NOT_FOUND;
    }

    i2c_device_config_t dev_cfg = {
        .dev_addr_length = I2C_ADDR_BIT_LEN_7,
        .device_address = s_addr,
        .scl_speed_hz = 100000,
    };
    err = i2c_master_bus_add_device(s_bus, &dev_cfg, &s_dev);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Failed adding SHT4x device at 0x%02X (%s)", s_addr, esp_err_to_name(err));
        return err;
    }

    uint8_t rst = SHT4X_CMD_SOFT_RESET;
    i2c_master_transmit(s_dev, &rst, 1, 50);
    vTaskDelay(pdMS_TO_TICKS(5));

    s_present = true;
    float t = 0.0f, rh = 0.0f;
    if (sht4x_read(&t, &rh) == ESP_OK) {
        ESP_LOGI(TAG, "SHT4x ready at 0x%02X: %.1f C, %.1f %%RH", s_addr, t, rh);
    } else {
        ESP_LOGW(TAG, "SHT4x detected at 0x%02X, initial read failed", s_addr);
    }
    return ESP_OK;
}

bool sht4x_is_present(void) {
    return s_present;
}

esp_err_t sht4x_read(float *temp_c, float *humidity_pct) {
    if (!s_present || !s_dev || !s_lock) return ESP_ERR_INVALID_STATE;
    if (!temp_c || !humidity_pct) return ESP_ERR_INVALID_ARG;

    if (xSemaphoreTake(s_lock, pdMS_TO_TICKS(500)) != pdTRUE) {
        return ESP_ERR_TIMEOUT;
    }

    uint8_t cmd = SHT4X_CMD_MEASURE_HIGH_PREC;
    uint8_t raw[6] = {0};
    esp_err_t err = i2c_master_transmit(s_dev, &cmd, 1, 100);
    if (err == ESP_OK) {
        vTaskDelay(pdMS_TO_TICKS(15));
        err = i2c_master_receive(s_dev, raw, sizeof(raw), 100);
    }

    xSemaphoreGive(s_lock);
    if (err != ESP_OK) return err;

    if (sht4x_crc8(&raw[0], 2) != raw[2] || sht4x_crc8(&raw[3], 2) != raw[5]) {
        ESP_LOGW(TAG, "SHT4x CRC mismatch");
        return ESP_ERR_INVALID_CRC;
    }

    uint16_t t_ticks = (uint16_t)((raw[0] << 8) | raw[1]);
    uint16_t rh_ticks = (uint16_t)((raw[3] << 8) | raw[4]);

    float t = -45.0f + 175.0f * ((float)t_ticks / 65535.0f);
    float rh = -6.0f + 125.0f * ((float)rh_ticks / 65535.0f);
    if (rh < 0.0f) rh = 0.0f;
    if (rh > 100.0f) rh = 100.0f;

    *temp_c = t;
    *humidity_pct = rh;
    return ESP_OK;
}
