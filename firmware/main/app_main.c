#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "ble_camper.h"
#include "board_pins.h"
#include "sht4x.h"
#include "sim7080g.h"
#include "wifi_mqtt.h"

#include "esp_adc/adc_cali.h"
#include "esp_adc/adc_cali_scheme.h"
#include "esp_adc/adc_oneshot.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/task.h"
#include "nvs_flash.h"

static const char *TAG = "bca_main";

typedef struct {
    char fn[24];
    char cmd[24];
    char val_str[64];
    int val_int;
    bool has_int;
    char req_id[32];
} queued_cmd_t;

static adc_oneshot_unit_handle_t s_adc1 = NULL;
static adc_cali_handle_t s_adc1_cali = NULL;
static QueueHandle_t s_cmd_q = NULL;

static bca_board_extra_t s_extra = { .adc_batt_mv = -1 };
static sim7080g_info_t s_modem_info = {0};
static int64_t s_last_pub_s = -9999;

/* Rate-limit status publishes on LTE-M to protect 1NCE 500 MB data budget */
#define LTE_MIN_PUBLISH_GAP_S    5
#define LTE_HEARTBEAT_INTERVAL_S 1800  /* 30 min max heartbeat if no BLE change */

static void init_battery_adc(void) {
    adc_oneshot_unit_init_cfg_t unit_cfg = { .unit_id = ADC_UNIT_1 };
    if (adc_oneshot_new_unit(&unit_cfg, &s_adc1) != ESP_OK) return;

    adc_oneshot_chan_cfg_t chan_cfg = {
        .bitwidth = ADC_BITWIDTH_DEFAULT,
        .atten = ADC_ATTEN_DB_12,
    };
    if (adc_oneshot_config_channel(s_adc1, ADC_CHANNEL_7, &chan_cfg) != ESP_OK) return;

#if ADC_CALI_SCHEME_CURVE_FITTING_SUPPORTED
    adc_cali_curve_fitting_config_t cali_cfg = {
        .unit_id = ADC_UNIT_1,
        .chan = ADC_CHANNEL_7,
        .atten = ADC_ATTEN_DB_12,
        .bitwidth = ADC_BITWIDTH_DEFAULT,
    };
    if (adc_cali_create_scheme_curve_fitting(&cali_cfg, &s_adc1_cali) != ESP_OK) {
        s_adc1_cali = NULL;
    }
#endif
}

static int read_battery_adc_mv(void) {
    if (!s_adc1) return -1;
    int raw = 0;
    if (adc_oneshot_read(s_adc1, ADC_CHANNEL_7, &raw) != ESP_OK) return -1;
    int mv = raw;
    if (s_adc1_cali) adc_cali_raw_to_voltage(s_adc1_cali, raw, &mv);
    return mv * 2;
}

static void refresh_board_sensors(void) {
    s_extra.adc_batt_mv = read_battery_adc_mv();
    float t = 0.0f, rh = 0.0f;
    if (sht4x_is_present() && sht4x_read(&t, &rh) == ESP_OK) {
        s_extra.has_env = true;
        s_extra.temp_c = t;
        s_extra.humidity_pct = rh;
    }
}

static void publish_now(bool force) {
    if (!wifi_mqtt_is_connected()) return;
    int64_t now_s = esp_timer_get_time() / 1000000LL;
    if (!force && wifi_mqtt_is_lte() && (now_s - s_last_pub_s) < LTE_MIN_PUBLISH_GAP_S) {
        return;
    }

    ble_camper_snapshot_t ble;
    ble_camper_get_snapshot(&ble);
    refresh_board_sensors();
    if (wifi_mqtt_publish_status(&s_extra, &s_modem_info, &ble) == ESP_OK) {
        s_last_pub_s = now_s;
    }
}

static void on_ble_state_update(void) {
    /* On LTE-M, skip transient "connecting" noise to save 1NCE bytes; publish real results */
    ble_camper_snapshot_t ble;
    ble_camper_get_snapshot(&ble);
    if (wifi_mqtt_is_lte() && strcmp(ble.ble_status, "connecting") == 0) {
        return;
    }
    publish_now(false);
}

static void on_mqtt_connected(void) {
    refresh_board_sensors();
    sim7080g_query_info(&s_modem_info);
    publish_now(true);
}

static void print_diagnostics(void) {
    refresh_board_sensors();
    sim7080g_query_info(&s_modem_info);
    ble_camper_snapshot_t ble;
    ble_camper_get_snapshot(&ble);

    ESP_LOGI(TAG, "=== %s Diagnostics ===", BOARD_MODEL_NAME);
    ESP_LOGI(TAG, "  Uptime      : %lld s", esp_timer_get_time() / 1000000LL);
    ESP_LOGI(TAG, "  ADC Battery : %d mV (GPIO %d)", s_extra.adc_batt_mv, BOARD_BAT_ADC_PIN);
    if (s_extra.has_env) {
        ESP_LOGI(TAG, "  SHT4x Env   : %.1f C / %.1f %%RH (QWIIC SDA=%d SCL=%d)",
                 s_extra.temp_c, s_extra.humidity_pct, BOARD_I2C_SDA_PIN, BOARD_I2C_SCL_PIN);
    } else {
        ESP_LOGI(TAG, "  SHT4x Env   : not detected (QWIIC SDA=%d SCL=%d)",
                 BOARD_I2C_SDA_PIN, BOARD_I2C_SCL_PIN);
    }
    ESP_LOGI(TAG, "  SIM7080G    : %s (model='%s', imei='%s')",
             s_modem_info.responsive ? "ONLINE" : "OFFLINE",
             s_modem_info.model, s_modem_info.imei);
    ESP_LOGI(TAG, "  SIM / CSQ   : %s (ready=%d) / csq=%d / ip=%s",
             s_modem_info.sim_state, s_modem_info.sim_ready, s_modem_info.rssi_csq,
             s_modem_info.ip_addr[0] ? s_modem_info.ip_addr : "none");
    ESP_LOGI(TAG, "  MQTT        : %s (transport=%s)",
             wifi_mqtt_is_connected() ? "connected" : "disconnected",
             wifi_mqtt_transport_name());
    ESP_LOGI(TAG, "  BLE T7      : status=%s paired=%d (%s) conn=%d poll=%d min age=%lld s",
             ble.ble_status, ble.paired, ble.peer_addr, ble.connected,
             ble.poll_interval_min, ble.last_poll_age_s);
    if (ble.has_airheater) {
        ESP_LOGI(TAG, "  AirHeater   : running=%d lvl=%d runtime=%d min rem=%d min err=%d (%s)",
                 ble.heater_running, ble.heater_level, ble.heater_runtime_min,
                 ble.heater_remaining_min, ble.heater_error_code, ble.heater_error);
    }
    if (ble.has_energy) {
        ESP_LOGI(TAG, "  Energy      : batt2=%.1fV (%.1fA) soc2=%d%% shore=%s",
                 ble.batt2_v, ble.batt2_current_a, ble.soc2_pct, ble.shore_state);
    }
}

static void on_mqtt_command(const char *fn, const char *cmd, const char *val_str,
                            int val_int, bool has_int, const char *req_id) {
    if (strcmp(fn, "ble") == 0 && strcmp(cmd, "passkey") == 0) {
        uint32_t pk = has_int ? (uint32_t)val_int : (uint32_t)strtoul(val_str, NULL, 10);
        esp_err_t err = ble_camper_submit_passkey(pk);
        wifi_mqtt_publish_cmd_result(req_id, err == ESP_OK, err == ESP_OK,
                                     err == ESP_OK ? "passkey_sent" : "not_awaiting_passkey");
        return;
    }

    queued_cmd_t item = {0};
    snprintf(item.fn, sizeof(item.fn), "%s", fn ? fn : "");
    snprintf(item.cmd, sizeof(item.cmd), "%s", cmd ? cmd : "");
    snprintf(item.val_str, sizeof(item.val_str), "%s", val_str ? val_str : "");
    item.val_int = val_int;
    item.has_int = has_int;
    snprintf(item.req_id, sizeof(item.req_id), "%s", req_id ? req_id : "");

    if (xQueueSend(s_cmd_q, &item, 0) != pdTRUE) {
        wifi_mqtt_publish_cmd_result(req_id, false, false, "queue_full");
    }
}

static void cmd_exec_task(void *arg) {
    (void)arg;
    queued_cmd_t c;
    while (1) {
        if (xQueueReceive(s_cmd_q, &c, portMAX_DELAY) != pdTRUE) continue;

        ESP_LOGI(TAG, "Exec CMD fn='%s' cmd='%s' val='%s' id='%s'", c.fn, c.cmd, c.val_str, c.req_id);

        if (strcmp(c.fn, "board") == 0 && strcmp(c.cmd, "ping") == 0) {
            print_diagnostics();
            publish_now(true);
            wifi_mqtt_publish_cmd_result(c.req_id, true, true, "ok");
        } else if (strcmp(c.fn, "ble") == 0) {
            if (strcmp(c.cmd, "pair") == 0) {
                ble_camper_start_pairing();
                wifi_mqtt_publish_cmd_result(c.req_id, true, true, "pairing_started");
            } else if (strcmp(c.cmd, "forget") == 0) {
                ble_camper_forget_bond();
                wifi_mqtt_publish_cmd_result(c.req_id, true, true, "bond_cleared");
            } else if (strcmp(c.cmd, "poll") == 0) {
                ble_camper_request_poll();
                wifi_mqtt_publish_cmd_result(c.req_id, true, true, "poll_started");
            } else if (strcmp(c.cmd, "set_poll_min") == 0 && c.has_int) {
                esp_err_t err = ble_camper_set_poll_interval_min(c.val_int);
                wifi_mqtt_publish_cmd_result(c.req_id, err == ESP_OK, err == ESP_OK,
                                             err == ESP_OK ? "ok" : "range_0_120");
            } else {
                wifi_mqtt_publish_cmd_result(c.req_id, false, false, "unknown_ble_cmd");
            }
        } else if (strcmp(c.fn, "airheater") == 0 ||
                   strcmp(c.fn, "cooler") == 0 ||
                   strcmp(c.fn, "campingmode") == 0 ||
                   strcmp(c.fn, "energy") == 0 ||
                   strcmp(c.fn, "lighting") == 0) {
            bool applied = false;
            char reason[128] = "";
            esp_err_t err = ble_camper_send_command(c.fn, c.cmd, c.val_str,
                                                    &applied, reason, sizeof(reason));
            publish_now(true);
            wifi_mqtt_publish_cmd_result(c.req_id, err == ESP_OK, applied, reason);
        } else {
            wifi_mqtt_publish_cmd_result(c.req_id, false, false, "unknown_command");
        }
    }
}

static void cli_task(void *arg) {
    (void)arg;
    char line[128];
    size_t pos = 0;

    printf("\nBetterCalifornia Phase 3 CLI (Hybrid WiFi + 1NCE LTE-M) ready. Type 'help'.\n> ");
    fflush(stdout);

    while (1) {
        int ch = fgetc(stdin);
        if (ch == EOF) {
            vTaskDelay(pdMS_TO_TICKS(50));
            continue;
        }
        if (ch == '\r' || ch == '\n') {
            line[pos] = '\0';
            pos = 0;
            if (line[0] != '\0') {
                if (strcmp(line, "help") == 0) {
                    printf("Commands:\n"
                           "  status                     - Full Board + LTE-M + T7 BLE diagnostics\n"
                           "  ble pair                   - Scan for VWCAMPER & start passkey pairing\n"
                           "  ble passkey <6-digits>     - Enter passkey shown on T7 camper display\n"
                           "  ble poll                   - Connect & read fresh T7 telemetry now\n"
                           "  ble forget                 - Delete stored BLE bond\n"
                           "  set <fn> <what> <val>      - Control T7 (e.g. 'set airheater power on')\n"
                           "  modem on|off               - Power on/off SIM7080G\n"
                           "  gps on|off|read            - Control SIM7080G GNSS\n"
                           "  at <CMD>                   - Raw SIM7080G AT command\n");
                } else if (strcmp(line, "status") == 0) {
                    print_diagnostics();
                } else if (strcmp(line, "ble pair") == 0) {
                    printf("Starting VWCAMPER scan & pairing...\n");
                    ble_camper_start_pairing();
                } else if (strncmp(line, "ble passkey ", 12) == 0) {
                    uint32_t pk = (uint32_t)strtoul(line + 12, NULL, 10);
                    printf("Submitting passkey %06lu: %s\n", (unsigned long)pk,
                           esp_err_to_name(ble_camper_submit_passkey(pk)));
                } else if (strcmp(line, "ble poll") == 0) {
                    printf("Triggering immediate BLE poll...\n");
                    ble_camper_request_poll();
                } else if (strcmp(line, "ble forget") == 0) {
                    printf("Clearing stored BLE bond...\n");
                    ble_camper_forget_bond();
                } else if (strncmp(line, "set ", 4) == 0) {
                    char fn[24] = "", what[24] = "", val[64] = "";
                    int n = sscanf(line + 4, "%23s %23s %63[^\n]", fn, what, val);
                    if (n >= 2) {
                        bool applied = false;
                        char reason[128] = "";
                        esp_err_t err = ble_camper_send_command(fn, what, val, &applied, reason, sizeof(reason));
                        printf("Result: %s (applied=%d, reason=%s)\n", esp_err_to_name(err), applied, reason);
                    } else {
                        printf("Usage: set <fn> <what> <val>\n");
                    }
                } else if (strcmp(line, "modem on") == 0) {
                    sim7080g_power_on();
                } else if (strcmp(line, "modem off") == 0) {
                    sim7080g_power_off();
                } else if (strcmp(line, "gps on") == 0) {
                    printf("GNSS on: %s\n", esp_err_to_name(sim7080g_set_gnss(true)));
                } else if (strcmp(line, "gps off") == 0) {
                    printf("GNSS off: %s\n", esp_err_to_name(sim7080g_set_gnss(false)));
                } else if (strcmp(line, "gps read") == 0) {
                    char gbuf[192];
                    if (sim7080g_read_gnss(gbuf, sizeof(gbuf)) == ESP_OK) printf("GNSS: %s\n", gbuf);
                    else printf("GNSS read failed\n");
                } else if (strncmp(line, "at ", 3) == 0) {
                    char resp[384];
                    esp_err_t err = sim7080g_send_at(line + 3, resp, sizeof(resp), 2000);
                    printf("[%s]\n%s\n", esp_err_to_name(err), resp);
                } else {
                    printf("Unknown command '%s'. Type 'help'.\n", line);
                }
            }
            printf("> ");
            fflush(stdout);
        } else if (pos < sizeof(line) - 1) {
            line[pos++] = (char)ch;
        }
    }
}

void app_main(void) {
    esp_err_t ret = nvs_flash_init();
    if (ret == ESP_ERR_NVS_NO_FREE_PAGES || ret == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        ESP_ERROR_CHECK(nvs_flash_erase());
        ret = nvs_flash_init();
    }
    ESP_ERROR_CHECK(ret);

    ESP_LOGI(TAG, "Starting BetterCalifornia Firmware (Phase 3 — Hybrid WiFi + 1NCE LTE-M) on %s",
             BOARD_MODEL_NAME);

    s_cmd_q = xQueueCreate(6, sizeof(queued_cmd_t));
    init_battery_adc();
    sht4x_init();
    ESP_ERROR_CHECK(sim7080g_init());
    sim7080g_power_on();
    sim7080g_query_info(&s_modem_info);

    ESP_ERROR_CHECK(ble_camper_init(on_ble_state_update));
    ESP_ERROR_CHECK(wifi_mqtt_start(on_mqtt_command, on_mqtt_connected));

    xTaskCreate(cmd_exec_task, "cmd_exec", 6144, NULL, 4, NULL);
    xTaskCreate(cli_task, "cli_task", 4096, NULL, 3, NULL);

    while (1) {
        vTaskDelay(pdMS_TO_TICKS(CONFIG_BCA_STATUS_INTERVAL_SEC * 1000));
        s_extra.adc_batt_mv = read_battery_adc_mv();

        if (!wifi_mqtt_is_connected()) continue;

        if (wifi_mqtt_is_lte()) {
            /* 1NCE data-saving mode: only send a board heartbeat every 30 min if idle */
            int64_t now_s = esp_timer_get_time() / 1000000LL;
            if ((now_s - s_last_pub_s) >= LTE_HEARTBEAT_INTERVAL_S) {
                sim7080g_query_info(&s_modem_info);
                publish_now(true);
            }
        } else {
            /* WiFi is free: refresh modem telemetry & publish every 60 s */
            sim7080g_query_info(&s_modem_info);
            publish_now(true);
        }
    }
}
