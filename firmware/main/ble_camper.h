#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "esp_err.h"

typedef struct {
    /* BLE link & bond status */
    bool paired;
    char peer_addr[18];
    bool connected;
    bool armed;
    bool pairing_active;
    bool awaiting_passkey;
    char ble_status[48];
    int rssi;
    int poll_interval_min;
    int64_t last_poll_uptime_s; /* -1 if never polled */
    int64_t last_poll_age_s;    /* -1 if never polled */

    /* Air heater (char 1702) */
    bool has_airheater;
    bool heater_installed;
    bool heater_running;
    bool heater_normal;
    bool heater_permanent;
    int heater_level;           /* 1..10 */
    int heater_runtime_min;     /* 10..120 */
    int heater_remaining_min;
    bool heater_timer_armed;
    int heater_error_code;
    char heater_error[32];

    /* Energy / 2nd battery (char 1602) */
    bool has_energy;
    float batt2_v;
    float batt2_current_a;
    int soc2_pct;               /* -1 if invalid */
    int soc2_level;
    int solar_power_w;
    int shore_power_w;
    char shore_state[16];

    /* Water (char 1302, with <=1L latch guard) */
    bool has_water;
    int fresh_pct;              /* -1 if unknown */
    int fresh_l;                /* -1 if unknown */
    int waste_pct;              /* -1 if unknown */
    bool fresh_latched;

    /* Cooler (char 1102) */
    bool has_cooler;
    bool cooler_installed;
    bool cooler_on;
    int cooler_level;

    /* Camping mode (char 1202) */
    bool has_camping;
    bool camping_master_on;
    bool camping_usb_powered;

    /* Vehicle (char 1004) */
    bool has_vehicle;
    bool ignition_on;
} ble_camper_snapshot_t;

typedef void (*ble_camper_update_cb_t)(void);

esp_err_t ble_camper_init(ble_camper_update_cb_t on_update);
void ble_camper_get_snapshot(ble_camper_snapshot_t *out);

/* Pairing & bond management */
esp_err_t ble_camper_start_pairing(void);
esp_err_t ble_camper_submit_passkey(uint32_t passkey);
esp_err_t ble_camper_forget_bond(void);

/* Polling & keep-alive */
esp_err_t ble_camper_request_poll(void);
esp_err_t ble_camper_set_poll_interval_min(int minutes);

/**
 * Queue/execute a VW California control command (airheater, cooler, campingmode, energy, lighting).
 * Uses open-california's cali_ctl_plan_ctx() and cali_ctl_write_ok() allow-list.
 * Returns ESP_OK if frames were written & ACKed on an armed link.
 */
esp_err_t ble_camper_send_command(const char *fn, const char *what, const char *value,
                                  bool *applied_out, char *reason_out, size_t reason_size);
