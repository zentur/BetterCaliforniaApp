#pragma once

#include <stdbool.h>
#include "ble_camper.h"
#include "esp_err.h"
#include "sim7080g.h"

typedef struct {
    int adc_batt_mv;
    bool has_env;
    float temp_c;
    float humidity_pct;
} bca_board_extra_t;

typedef void (*bca_cmd_cb_t)(const char *fn, const char *cmd, const char *val_str,
                             int val_int, bool has_int, const char *req_id);
typedef void (*bca_conn_cb_t)(void);

esp_err_t wifi_mqtt_start(bca_cmd_cb_t on_cmd, bca_conn_cb_t on_connected);
bool wifi_mqtt_is_connected(void);
bool wifi_mqtt_is_lte(void);
const char *wifi_mqtt_transport_name(void);

esp_err_t wifi_mqtt_publish_status(const bca_board_extra_t *extra,
                                   const sim7080g_info_t *modem,
                                   const ble_camper_snapshot_t *ble);
esp_err_t wifi_mqtt_publish_cmd_result(const char *req_id, bool ok, bool applied, const char *reason);
