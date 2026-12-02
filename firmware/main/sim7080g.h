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
    bool lte_attached;
    char ip_addr[24];
} sim7080g_info_t;

typedef void (*sim7080g_mqtt_msg_cb_t)(const char *topic, const char *payload);
typedef void (*sim7080g_mqtt_disc_cb_t)(void);

esp_err_t sim7080g_init(void);
esp_err_t sim7080g_power_on(void);
esp_err_t sim7080g_power_off(void);
bool sim7080g_is_alive(void);

esp_err_t sim7080g_send_at(const char *cmd, char *resp_buf, size_t resp_size, uint32_t timeout_ms);
esp_err_t sim7080g_query_info(sim7080g_info_t *info);
esp_err_t sim7080g_set_gnss(bool enable);
esp_err_t sim7080g_read_gnss(char *buf, size_t buf_size);

/* Phase 3: Native SIM7080G LTE Cat-M1 & MQTTS (ultra-low data overhead for 1NCE) */
esp_err_t sim7080g_lte_attach(const char *apn, uint32_t timeout_ms);
esp_err_t sim7080g_lte_reset_pdp(void);
esp_err_t sim7080g_mqtt_connect(const char *host, int port, bool use_tls,
                                const char *client_id, const char *username, const char *password,
                                int keepalive_sec, const char *lwt_topic, const char *lwt_msg,
                                sim7080g_mqtt_msg_cb_t on_msg, sim7080g_mqtt_disc_cb_t on_disc);
esp_err_t sim7080g_mqtt_subscribe(const char *topic, int qos);
esp_err_t sim7080g_mqtt_publish(const char *topic, const char *payload, int qos, bool retain);
esp_err_t sim7080g_mqtt_disconnect(void);
bool sim7080g_mqtt_is_connected(void);
bool sim7080g_mqtt_verify_connected(void);
