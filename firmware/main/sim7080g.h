#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "esp_err.h"

typedef struct {
    bool responsive;
    char model[48];
    char imei[32];
    bool sim_ready;
    char sim_state[32];
    int rssi_csq;       /* 0..31, 99 = unknown */
    int batt_pct;       /* -1 if unknown */
    int batt_mv;        /* -1 if unknown */
    bool gnss_on;
} sim7080g_info_t;

esp_err_t sim7080g_init(void);
esp_err_t sim7080g_power_on(void);
esp_err_t sim7080g_power_off(void);
bool sim7080g_is_alive(void);

/**
 * Send an AT command (without trailing \r\n) and capture the response into resp_buf.
 * Returns ESP_OK if "OK" was observed before timeout_ms, ESP_FAIL on "ERROR",
 * or ESP_ERR_TIMEOUT if no terminal response arrived.
 */
esp_err_t sim7080g_send_at(const char *cmd, char *resp_buf, size_t resp_size, uint32_t timeout_ms);

/** Query ATI, CGSN, CPIN?, CSQ, CBC into info. */
esp_err_t sim7080g_query_info(sim7080g_info_t *info);

/** Enable or disable SIM7080G GNSS power + active antenna GPIO 5. */
esp_err_t sim7080g_set_gnss(bool enable);

/** Read raw +CGNSINF string into buf. */
esp_err_t sim7080g_read_gnss(char *buf, size_t buf_size);
