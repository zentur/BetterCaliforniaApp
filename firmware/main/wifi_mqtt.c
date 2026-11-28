#include "wifi_mqtt.h"
#include "board_pins.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "cJSON.h"
#include "esp_crt_bundle.h"
#include "esp_event.h"
#include "esp_log.h"
#include "esp_netif.h"
#include "esp_timer.h"
#include "esp_wifi.h"
#include "mqtt_client.h"

static const char *TAG = "wifi_mqtt";

static esp_mqtt_client_handle_t s_mqtt = NULL;
static bool s_mqtt_connected = false;
static bca_cmd_cb_t s_cmd_cb = NULL;

static char s_topic_avail[96];
static char s_topic_status[96];
static char s_topic_cmd[96];
static char s_topic_result[96];

/* Home Assistant simple control topics */
static char s_topic_ha_heater_power[96];
static char s_topic_ha_heater_level[96];
static char s_topic_ha_heater_runtime[96];
static char s_topic_ha_cooler_power[96];
static char s_topic_ha_camping_master[96];
static char s_topic_ha_poll_min[96];

static void pub_disc(const char *component, const char *obj, const char *payload) {
    char topic[128];
    snprintf(topic, sizeof(topic), "homeassistant/%s/bca_%s_%s/config",
             component, CONFIG_BCA_VAN_ID, obj);
    esp_mqtt_client_publish(s_mqtt, topic, payload, 0, 1, 1);
}

static void publish_ha_discovery(void) {
    if (!s_mqtt || !s_mqtt_connected) return;

    const char *van = CONFIG_BCA_VAN_ID;
    char dev[256];
    char dev_short[96];
    char p[768];

    snprintf(dev, sizeof(dev),
             "\"dev\":{\"ids\":[\"bca_%s\"],\"name\":\"VW California %s\",\"mf\":\"LilyGO/OpenCalifornia\",\"mdl\":\"%s\"}",
             van, van, BOARD_MODEL_NAME);
    snprintf(dev_short, sizeof(dev_short), "\"dev\":{\"ids\":[\"bca_%s\"]}", van);

    /* 1. Air Heater Switch */
    snprintf(p, sizeof(p),
             "{\"name\":\"Luftstandheizung\",\"unique_id\":\"bca_%s_airheater\",\"avty_t\":\"%s\","
             "\"stat_t\":\"%s\",\"val_tpl\":\"{{ 'ON' if value_json.airheater.running else 'OFF' }}\","
             "\"cmd_t\":\"%s\",\"pl_on\":\"ON\",\"pl_off\":\"OFF\",\"ic\":\"mdi:radiator\",%s}",
             van, s_topic_avail, s_topic_status, s_topic_ha_heater_power, dev);
    pub_disc("switch", "airheater", p);

    /* 2. Air Heater Level (1..10) */
    snprintf(p, sizeof(p),
             "{\"name\":\"Heizstufe\",\"unique_id\":\"bca_%s_heater_level\",\"avty_t\":\"%s\","
             "\"stat_t\":\"%s\",\"val_tpl\":\"{{ value_json.airheater.level }}\","
             "\"cmd_t\":\"%s\",\"min\":1,\"max\":10,\"step\":1,\"ic\":\"mdi:thermometer\",%s}",
             van, s_topic_avail, s_topic_status, s_topic_ha_heater_level, dev_short);
    pub_disc("number", "heater_level", p);

    /* 3. Air Heater Runtime (10..120 min, step 10) */
    snprintf(p, sizeof(p),
             "{\"name\":\"Heizung Laufzeit\",\"unique_id\":\"bca_%s_heater_runtime\",\"avty_t\":\"%s\","
             "\"stat_t\":\"%s\",\"val_tpl\":\"{{ value_json.airheater.running_time_min }}\","
             "\"cmd_t\":\"%s\",\"min\":10,\"max\":120,\"step\":10,\"unit_of_meas\":\"min\",\"ic\":\"mdi:timer\",%s}",
             van, s_topic_avail, s_topic_status, s_topic_ha_heater_runtime, dev_short);
    pub_disc("number", "heater_runtime", p);

    /* 4. BLE Keep-Alive Poll Interval (0..120 min) */
    snprintf(p, sizeof(p),
             "{\"name\":\"BLE Keep-Alive Intervall\",\"unique_id\":\"bca_%s_ble_poll\",\"avty_t\":\"%s\","
             "\"stat_t\":\"%s\",\"val_tpl\":\"{{ value_json.ble.poll_interval_min }}\","
             "\"cmd_t\":\"%s\",\"min\":0,\"max\":120,\"step\":5,\"unit_of_meas\":\"min\",\"ic\":\"mdi:bluetooth-connect\",%s}",
             van, s_topic_avail, s_topic_status, s_topic_ha_poll_min, dev_short);
    pub_disc("number", "ble_poll", p);

    /* 5. Clear cooler switch (not fitted on this vehicle) */
    pub_disc("switch", "cooler", "");

    /* 6. Camping Mode Switch */
    snprintf(p, sizeof(p),
             "{\"name\":\"Campingmodus\",\"unique_id\":\"bca_%s_camping\",\"avty_t\":\"%s\","
             "\"stat_t\":\"%s\",\"val_tpl\":\"{{ 'ON' if value_json.camping.master_on else 'OFF' }}\","
             "\"cmd_t\":\"%s\",\"pl_on\":\"ON\",\"pl_off\":\"OFF\",\"ic\":\"mdi:tent\",%s}",
             van, s_topic_avail, s_topic_status, s_topic_ha_camping_master, dev_short);
    pub_disc("switch", "camping", p);

    /* 7. Leisure Battery Voltage & SoC */
    snprintf(p, sizeof(p),
             "{\"name\":\"Zweitbatterie Spannung\",\"unique_id\":\"bca_%s_batt2_v\",\"avty_t\":\"%s\","
             "\"stat_t\":\"%s\",\"val_tpl\":\"{{ value_json.energy.batt2_v }}\","
             "\"unit_of_meas\":\"V\",\"dev_cla\":\"voltage\",%s}",
             van, s_topic_avail, s_topic_status, dev_short);
    pub_disc("sensor", "batt2_v", p);

    snprintf(p, sizeof(p),
             "{\"name\":\"Zweitbatterie Stand\",\"unique_id\":\"bca_%s_batt2_pct\",\"avty_t\":\"%s\","
             "\"stat_t\":\"%s\",\"val_tpl\":\"{{ value_json.energy.soc2_pct }}\","
             "\"unit_of_meas\":\"%%\",\"dev_cla\":\"battery\",%s}",
             van, s_topic_avail, s_topic_status, dev_short);
    pub_disc("sensor", "batt2_pct", p);

    /* 8. Clear previously published water sensors (vehicle has no water tanks) */
    pub_disc("sensor", "water_fresh", "");
    pub_disc("sensor", "water_waste", "");

    /* 9. BLE Status & Board Diagnostics */
    snprintf(p, sizeof(p),
             "{\"name\":\"BLE Status\",\"unique_id\":\"bca_%s_ble_status\",\"avty_t\":\"%s\","
             "\"stat_t\":\"%s\",\"val_tpl\":\"{{ value_json.ble.status }}\","
             "\"ic\":\"mdi:bluetooth\",%s}",
             van, s_topic_avail, s_topic_status, dev_short);
    pub_disc("sensor", "ble_status", p);

    snprintf(p, sizeof(p),
             "{\"name\":\"Tracker Batterie\",\"unique_id\":\"bca_%s_board_batt\",\"avty_t\":\"%s\","
             "\"stat_t\":\"%s\",\"val_tpl\":\"{{ value_json.board.batt_mv }}\","
             "\"unit_of_meas\":\"mV\",\"dev_cla\":\"voltage\",%s}",
             van, s_topic_avail, s_topic_status, dev_short);
    pub_disc("sensor", "board_batt", p);

    snprintf(p, sizeof(p),
             "{\"name\":\"LTE-M Signal (CSQ)\",\"unique_id\":\"bca_%s_csq\",\"avty_t\":\"%s\","
             "\"stat_t\":\"%s\",\"val_tpl\":\"{{ value_json.board.rssi_csq }}\","
             "\"ic\":\"mdi:signal-cellular-3\",%s}",
             van, s_topic_avail, s_topic_status, dev_short);
    pub_disc("sensor", "csq", p);

    ESP_LOGI(TAG, "Published Home Assistant MQTT Discovery configs");
}

static bool topic_eq(const char *t, int tlen, const char *expected) {
    return (int)strlen(expected) == tlen && strncmp(t, expected, (size_t)tlen) == 0;
}

static void handle_mqtt_message(const char *topic, int topic_len, const char *data, int data_len) {
    if (!s_cmd_cb || !topic || !data || data_len <= 0) return;

    char val[64];
    size_t copy = (size_t)data_len < sizeof(val) - 1 ? (size_t)data_len : sizeof(val) - 1;
    memcpy(val, data, copy);
    val[copy] = '\0';

    /* Home Assistant direct entity topics */
    if (topic_eq(topic, topic_len, s_topic_ha_heater_power)) {
        s_cmd_cb("airheater", "power", strcasecmp(val, "ON") == 0 ? "on" : "off", 0, false, "ha");
        return;
    }
    if (topic_eq(topic, topic_len, s_topic_ha_heater_level)) {
        int n = atoi(val);
        s_cmd_cb("airheater", "level", val, n, true, "ha");
        return;
    }
    if (topic_eq(topic, topic_len, s_topic_ha_heater_runtime)) {
        int n = atoi(val);
        s_cmd_cb("airheater", "runtime", val, n, true, "ha");
        return;
    }
    if (topic_eq(topic, topic_len, s_topic_ha_cooler_power)) {
        s_cmd_cb("cooler", "power", strcasecmp(val, "ON") == 0 ? "on" : "off", 0, false, "ha");
        return;
    }
    if (topic_eq(topic, topic_len, s_topic_ha_camping_master)) {
        s_cmd_cb("campingmode", "master", strcasecmp(val, "ON") == 0 ? "on" : "off", 0, false, "ha");
        return;
    }
    if (topic_eq(topic, topic_len, s_topic_ha_poll_min)) {
        int n = atoi(val);
        s_cmd_cb("ble", "set_poll_min", val, n, true, "ha");
        return;
    }

    if (!topic_eq(topic, topic_len, s_topic_cmd)) return;

    char *json_copy = calloc(1, (size_t)data_len + 1);
    if (!json_copy) return;
    memcpy(json_copy, data, (size_t)data_len);

    cJSON *root = cJSON_Parse(json_copy);
    free(json_copy);
    if (!root) {
        wifi_mqtt_publish_cmd_result("", false, false, "invalid_json");
        return;
    }

    const cJSON *j_fn = cJSON_GetObjectItemCaseSensitive(root, "fn");
    const cJSON *j_cmd = cJSON_GetObjectItemCaseSensitive(root, "cmd");
    const cJSON *j_val = cJSON_GetObjectItemCaseSensitive(root, "value");
    const cJSON *j_id = cJSON_GetObjectItemCaseSensitive(root, "id");

    const char *fn = cJSON_IsString(j_fn) ? j_fn->valuestring : "";
    const char *cmd = cJSON_IsString(j_cmd) ? j_cmd->valuestring : "";
    const char *req_id = cJSON_IsString(j_id) ? j_id->valuestring : "";

    char num_str[32] = "";
    const char *val_str = "";
    bool has_int = false;
    int val_int = 0;

    if (cJSON_IsString(j_val)) {
        val_str = j_val->valuestring;
    } else if (cJSON_IsNumber(j_val)) {
        has_int = true;
        val_int = j_val->valueint;
        snprintf(num_str, sizeof(num_str), "%d", val_int);
        val_str = num_str;
    } else if (cJSON_IsBool(j_val)) {
        val_str = cJSON_IsTrue(j_val) ? "on" : "off";
    }

    s_cmd_cb(fn, cmd, val_str, val_int, has_int, req_id);
    cJSON_Delete(root);
}

static void mqtt_event_handler(void *arg, esp_event_base_t base, int32_t event_id, void *event_data) {
    (void)arg;
    (void)base;
    esp_mqtt_event_handle_t ev = (esp_mqtt_event_handle_t)event_data;

    switch ((esp_mqtt_event_id_t)event_id) {
        case MQTT_EVENT_CONNECTED:
            s_mqtt_connected = true;
            ESP_LOGI(TAG, "MQTT connected to %s", CONFIG_BCA_MQTT_URI);
            esp_mqtt_client_publish(s_mqtt, s_topic_avail, "online", 0, 1, 1);
            esp_mqtt_client_subscribe(s_mqtt, s_topic_cmd, 1);
            esp_mqtt_client_subscribe(s_mqtt, s_topic_ha_heater_power, 1);
            esp_mqtt_client_subscribe(s_mqtt, s_topic_ha_heater_level, 1);
            esp_mqtt_client_subscribe(s_mqtt, s_topic_ha_heater_runtime, 1);
            esp_mqtt_client_subscribe(s_mqtt, s_topic_ha_cooler_power, 1);
            esp_mqtt_client_subscribe(s_mqtt, s_topic_ha_camping_master, 1);
            esp_mqtt_client_subscribe(s_mqtt, s_topic_ha_poll_min, 1);
            publish_ha_discovery();
            break;
        case MQTT_EVENT_DISCONNECTED:
            s_mqtt_connected = false;
            ESP_LOGW(TAG, "MQTT disconnected");
            break;
        case MQTT_EVENT_DATA:
            handle_mqtt_message(ev->topic, ev->topic_len, ev->data, ev->data_len);
            break;
        case MQTT_EVENT_ERROR:
            ESP_LOGE(TAG, "MQTT error (type=%d)", ev->error_handle ? ev->error_handle->error_type : -1);
            break;
        default:
            break;
    }
}

static void start_mqtt_client(void) {
    if (s_mqtt || strlen(CONFIG_BCA_MQTT_URI) == 0) return;

    esp_mqtt_client_config_t cfg = {
        .broker.address.uri = CONFIG_BCA_MQTT_URI,
        .broker.verification.crt_bundle_attach = esp_crt_bundle_attach,
        .credentials.username = strlen(CONFIG_BCA_MQTT_USERNAME) > 0 ? CONFIG_BCA_MQTT_USERNAME : NULL,
        .credentials.authentication.password = strlen(CONFIG_BCA_MQTT_PASSWORD) > 0 ? CONFIG_BCA_MQTT_PASSWORD : NULL,
        .session.last_will = {
            .topic = s_topic_avail,
            .msg = "offline",
            .msg_len = 7,
            .qos = 1,
            .retain = 1,
        },
    };

    s_mqtt = esp_mqtt_client_init(&cfg);
    if (!s_mqtt) {
        ESP_LOGE(TAG, "Failed to init MQTT client");
        return;
    }
    esp_mqtt_client_register_event(s_mqtt, ESP_EVENT_ANY_ID, mqtt_event_handler, NULL);
    esp_mqtt_client_start(s_mqtt);
}

static void wifi_event_handler(void *arg, esp_event_base_t event_base, int32_t event_id, void *event_data) {
    (void)arg;
    if (event_base == WIFI_EVENT && event_id == WIFI_EVENT_STA_START) {
        esp_wifi_connect();
    } else if (event_base == WIFI_EVENT && event_id == WIFI_EVENT_STA_DISCONNECTED) {
        ESP_LOGW(TAG, "WiFi disconnected, retrying...");
        esp_wifi_connect();
    } else if (event_base == IP_EVENT && event_id == IP_EVENT_STA_GOT_IP) {
        ip_event_got_ip_t *event = (ip_event_got_ip_t *)event_data;
        ESP_LOGI(TAG, "WiFi IP: " IPSTR, IP2STR(&event->ip_info.ip));
        start_mqtt_client();
    }
}

esp_err_t wifi_mqtt_start(bca_cmd_cb_t on_cmd) {
    s_cmd_cb = on_cmd;

    const char *van = CONFIG_BCA_VAN_ID;
    snprintf(s_topic_avail, sizeof(s_topic_avail), "calicamper/%s/availability", van);
    snprintf(s_topic_status, sizeof(s_topic_status), "calicamper/%s/status", van);
    snprintf(s_topic_cmd, sizeof(s_topic_cmd), "calicamper/%s/cmd", van);
    snprintf(s_topic_result, sizeof(s_topic_result), "calicamper/%s/cmd_result", van);

    snprintf(s_topic_ha_heater_power, sizeof(s_topic_ha_heater_power), "calicamper/%s/ha/airheater/power/set", van);
    snprintf(s_topic_ha_heater_level, sizeof(s_topic_ha_heater_level), "calicamper/%s/ha/airheater/level/set", van);
    snprintf(s_topic_ha_heater_runtime, sizeof(s_topic_ha_heater_runtime), "calicamper/%s/ha/airheater/runtime/set", van);
    snprintf(s_topic_ha_cooler_power, sizeof(s_topic_ha_cooler_power), "calicamper/%s/ha/cooler/power/set", van);
    snprintf(s_topic_ha_camping_master, sizeof(s_topic_ha_camping_master), "calicamper/%s/ha/camping/master/set", van);
    snprintf(s_topic_ha_poll_min, sizeof(s_topic_ha_poll_min), "calicamper/%s/ha/ble/poll_min/set", van);

    if (strlen(CONFIG_BCA_WIFI_SSID) == 0) {
        ESP_LOGI(TAG, "CONFIG_BCA_WIFI_SSID empty — running in offline USB diagnostics mode");
        return ESP_OK;
    }

    ESP_ERROR_CHECK(esp_netif_init());
    ESP_ERROR_CHECK(esp_event_loop_create_default());
    esp_netif_create_default_wifi_sta();

    wifi_init_config_t cfg = WIFI_INIT_CONFIG_DEFAULT();
    ESP_ERROR_CHECK(esp_wifi_init(&cfg));

    ESP_ERROR_CHECK(esp_event_handler_instance_register(WIFI_EVENT, ESP_EVENT_ANY_ID, &wifi_event_handler, NULL, NULL));
    ESP_ERROR_CHECK(esp_event_handler_instance_register(IP_EVENT, IP_EVENT_STA_GOT_IP, &wifi_event_handler, NULL, NULL));

    wifi_config_t wifi_cfg = {0};
    snprintf((char *)wifi_cfg.sta.ssid, sizeof(wifi_cfg.sta.ssid), "%s", CONFIG_BCA_WIFI_SSID);
    snprintf((char *)wifi_cfg.sta.password, sizeof(wifi_cfg.sta.password), "%s", CONFIG_BCA_WIFI_PASSWORD);
    wifi_cfg.sta.threshold.authmode = WIFI_AUTH_WPA2_PSK;

    ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_STA));
    ESP_ERROR_CHECK(esp_wifi_set_config(WIFI_IF_STA, &wifi_cfg));
    ESP_ERROR_CHECK(esp_wifi_start());

    ESP_LOGI(TAG, "Connecting to WiFi SSID '%s'...", CONFIG_BCA_WIFI_SSID);
    return ESP_OK;
}

bool wifi_mqtt_is_connected(void) {
    return s_mqtt_connected;
}

esp_err_t wifi_mqtt_publish_status(const bca_board_extra_t *extra,
                                   const sim7080g_info_t *modem,
                                   const ble_camper_snapshot_t *ble) {
    if (!s_mqtt || !s_mqtt_connected || !extra || !modem || !ble) {
        return ESP_ERR_INVALID_STATE;
    }

    cJSON *root = cJSON_CreateObject();
    cJSON_AddNumberToObject(root, "uptime_s", (double)(esp_timer_get_time() / 1000000LL));
    cJSON_AddStringToObject(root, "transport", "wifi");

    cJSON *board = cJSON_AddObjectToObject(root, "board");
    cJSON_AddStringToObject(board, "model", BOARD_MODEL_NAME);
    cJSON_AddNumberToObject(board, "batt_mv", extra->adc_batt_mv > 0 ? extra->adc_batt_mv : modem->batt_mv);
    if (modem->batt_pct >= 0) cJSON_AddNumberToObject(board, "batt_pct", modem->batt_pct);
    else cJSON_AddNullToObject(board, "batt_pct");
    cJSON_AddBoolToObject(board, "modem_ready", modem->responsive);
    cJSON_AddStringToObject(board, "modem_model", modem->model);
    cJSON_AddBoolToObject(board, "sim_ready", modem->sim_ready);
    cJSON_AddStringToObject(board, "sim_state", modem->sim_state);
    cJSON_AddNumberToObject(board, "rssi_csq", modem->rssi_csq);
    cJSON_AddBoolToObject(board, "gnss_on", modem->gnss_on);

    cJSON *j_ble = cJSON_AddObjectToObject(root, "ble");
    cJSON_AddBoolToObject(j_ble, "paired", ble->paired);
    cJSON_AddStringToObject(j_ble, "peer_addr", ble->peer_addr);
    cJSON_AddBoolToObject(j_ble, "connected", ble->connected);
    cJSON_AddBoolToObject(j_ble, "pairing_active", ble->pairing_active);
    cJSON_AddBoolToObject(j_ble, "awaiting_passkey", ble->awaiting_passkey);
    cJSON_AddStringToObject(j_ble, "status", ble->ble_status);
    cJSON_AddNumberToObject(j_ble, "rssi", ble->rssi);
    cJSON_AddNumberToObject(j_ble, "poll_interval_min", ble->poll_interval_min);
    if (ble->last_poll_age_s >= 0) cJSON_AddNumberToObject(j_ble, "last_poll_age_s", (double)ble->last_poll_age_s);
    else cJSON_AddNullToObject(j_ble, "last_poll_age_s");

    cJSON *heater = cJSON_AddObjectToObject(root, "airheater");
    cJSON_AddBoolToObject(heater, "installed", ble->heater_installed);
    cJSON_AddBoolToObject(heater, "running", ble->heater_running);
    cJSON_AddBoolToObject(heater, "normal", ble->heater_normal);
    cJSON_AddBoolToObject(heater, "permanent", ble->heater_permanent);
    cJSON_AddNumberToObject(heater, "level", ble->heater_level);
    cJSON_AddNumberToObject(heater, "running_time_min", ble->heater_runtime_min);
    cJSON_AddNumberToObject(heater, "remaining_min", ble->heater_remaining_min);
    cJSON_AddBoolToObject(heater, "timer_armed", ble->heater_timer_armed);
    cJSON_AddNumberToObject(heater, "error_code", ble->heater_error_code);
    cJSON_AddStringToObject(heater, "error", ble->heater_error);

    cJSON *energy = cJSON_AddObjectToObject(root, "energy");
    if (ble->has_energy) {
        cJSON_AddNumberToObject(energy, "batt2_v", (double)((int)(ble->batt2_v * 10.0f + 0.5f)) / 10.0);
        cJSON_AddNumberToObject(energy, "batt2_current_a", (double)((int)(ble->batt2_current_a * 10.0f)) / 10.0);
        if (ble->soc2_pct >= 0) cJSON_AddNumberToObject(energy, "soc2_pct", ble->soc2_pct);
        else cJSON_AddNullToObject(energy, "soc2_pct");
        cJSON_AddNumberToObject(energy, "solar_power_w", ble->solar_power_w);
        cJSON_AddNumberToObject(energy, "shore_power_w", ble->shore_power_w);
        cJSON_AddStringToObject(energy, "shore_state", ble->shore_state);
    } else {
        cJSON_AddNullToObject(energy, "batt2_v");
        cJSON_AddNullToObject(energy, "soc2_pct");
    }

    cJSON *water = cJSON_AddObjectToObject(root, "water");
    if (ble->has_water && ble->fresh_pct >= 0) {
        cJSON_AddNumberToObject(water, "fresh_pct", ble->fresh_pct);
        cJSON_AddNumberToObject(water, "fresh_l", ble->fresh_l);
        cJSON_AddBoolToObject(water, "fresh_latched", ble->fresh_latched);
    } else {
        cJSON_AddNullToObject(water, "fresh_pct");
        cJSON_AddNullToObject(water, "fresh_l");
    }
    if (ble->has_water && ble->waste_pct >= 0) cJSON_AddNumberToObject(water, "waste_pct", ble->waste_pct);
    else cJSON_AddNullToObject(water, "waste_pct");

    cJSON *cooler = cJSON_AddObjectToObject(root, "cooler");
    cJSON_AddBoolToObject(cooler, "installed", ble->cooler_installed);
    cJSON_AddBoolToObject(cooler, "on", ble->cooler_on);
    cJSON_AddNumberToObject(cooler, "level", ble->cooler_level);

    cJSON *camping = cJSON_AddObjectToObject(root, "camping");
    cJSON_AddBoolToObject(camping, "master_on", ble->camping_master_on);
    cJSON_AddBoolToObject(camping, "usb_powered", ble->camping_usb_powered);

    cJSON *vehicle = cJSON_AddObjectToObject(root, "vehicle");
    if (ble->has_vehicle) cJSON_AddBoolToObject(vehicle, "ignition_on", ble->ignition_on);
    else cJSON_AddNullToObject(vehicle, "ignition_on");

    char *json = cJSON_PrintUnformatted(root);
    cJSON_Delete(root);
    if (!json) return ESP_ERR_NO_MEM;

    int msg_id = esp_mqtt_client_publish(s_mqtt, s_topic_status, json, 0, 1, 1);
    free(json);
    return msg_id >= 0 ? ESP_OK : ESP_FAIL;
}

esp_err_t wifi_mqtt_publish_cmd_result(const char *req_id, bool ok, bool applied, const char *reason) {
    if (!s_mqtt || !s_mqtt_connected) return ESP_ERR_INVALID_STATE;

    cJSON *root = cJSON_CreateObject();
    cJSON_AddStringToObject(root, "id", req_id ? req_id : "");
    cJSON_AddBoolToObject(root, "ok", ok);
    cJSON_AddBoolToObject(root, "applied", applied);
    cJSON_AddStringToObject(root, "reason", reason ? reason : "");
    cJSON_AddNumberToObject(root, "uptime_s", (double)(esp_timer_get_time() / 1000000LL));

    char *json = cJSON_PrintUnformatted(root);
    cJSON_Delete(root);
    if (!json) return ESP_ERR_NO_MEM;

    int msg_id = esp_mqtt_client_publish(s_mqtt, s_topic_result, json, 0, 1, 0);
    free(json);
    return msg_id >= 0 ? ESP_OK : ESP_FAIL;
}
