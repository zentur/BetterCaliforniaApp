#include "wifi_mqtt.h"
#include "board_pins.h"
#include "sht4x.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "cJSON.h"
#include "esp_crt_bundle.h"
#include "esp_event.h"
#include "esp_log.h"
#include "esp_mac.h"
#include "esp_netif.h"
#include "esp_timer.h"
#include "esp_wifi.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "mqtt_client.h"

static const char *TAG = "wifi_mqtt";

typedef enum {
    TRANS_NONE = 0,
    TRANS_WIFI,
    TRANS_LTE,
} active_transport_t;

static esp_mqtt_client_handle_t s_wifi_mqtt = NULL;
static volatile bool s_wifi_mqtt_started = false;
static volatile bool s_wifi_ip_up = false;
static volatile bool s_wifi_mqtt_up = false;
static volatile bool s_wifi_running = false;
static volatile bool s_lte_mqtt_up = false;
static volatile active_transport_t s_active = TRANS_NONE;
static bool s_ha_discovery_sent = false;

static bca_cmd_cb_t s_cmd_cb = NULL;
static bca_conn_cb_t s_conn_cb = NULL;

static char s_broker_host[128] = "";
static int s_broker_port = 1883;
static bool s_broker_tls = false;
static char s_client_id[32] = "bca_t7";

static char s_topic_avail[96];
static char s_topic_status[96];
static char s_topic_cmd[96];
static char s_topic_result[96];

/* Home Assistant direct entity topics */
static char s_topic_ha_heater_power[96];
static char s_topic_ha_heater_level[96];
static char s_topic_ha_heater_runtime[96];
static char s_topic_ha_camping_master[96];
static char s_topic_ha_poll_min[96];
static char s_topic_ha_poll_press[96];

static bool parse_mqtt_uri(const char *uri, char *host_out, size_t host_cap, int *port_out, bool *tls_out) {
    if (!uri || !uri[0]) return false;
    const char *p = uri;
    if (strncmp(p, "mqtts://", 8) == 0) {
        *tls_out = true;
        *port_out = 8883;
        p += 8;
    } else if (strncmp(p, "mqtt://", 7) == 0) {
        *tls_out = false;
        *port_out = 1883;
        p += 7;
    } else {
        *tls_out = false;
        *port_out = 1883;
    }

    const char *colon = strchr(p, ':');
    const char *slash = strchr(p, '/');
    const char *host_end = colon ? colon : (slash ? slash : p + strlen(p));
    size_t hlen = (size_t)(host_end - p);
    if (hlen == 0 || hlen >= host_cap) return false;
    memcpy(host_out, p, hlen);
    host_out[hlen] = '\0';

    if (colon) {
        int port = atoi(colon + 1);
        if (port > 0 && port <= 65535) *port_out = port;
    }
    return true;
}

static esp_err_t raw_publish(const char *topic, const char *payload, int qos, bool retain) {
    if (s_active == TRANS_WIFI && s_wifi_mqtt && s_wifi_mqtt_up) {
        int id = esp_mqtt_client_publish(s_wifi_mqtt, topic, payload, 0, qos, retain ? 1 : 0);
        return id >= 0 ? ESP_OK : ESP_FAIL;
    }
    if (s_active == TRANS_LTE && s_lte_mqtt_up) {
        return sim7080g_mqtt_publish(topic, payload, qos, retain);
    }
    return ESP_ERR_INVALID_STATE;
}

static void pub_disc(const char *component, const char *obj, const char *payload) {
    char topic[128];
    snprintf(topic, sizeof(topic), "homeassistant/%s/bca_%s_%s/config",
             component, CONFIG_BCA_VAN_ID, obj);
    raw_publish(topic, payload, 1, true);
}

static int liion_mv_to_pct(int mv) {
    /* Piecewise-linear curve for 18650 Li-Ion (KeePower P1838C) */
    static const int pts[][2] = {
        {4180, 100}, {4100, 92}, {4000, 82}, {3900, 70},
        {3800, 55},  {3700, 38}, {3600, 20}, {3450, 8}, {3200, 0}
    };
    if (mv >= pts[0][0]) return 100;
    const int n = (int)(sizeof(pts) / sizeof(pts[0]));
    if (mv <= pts[n - 1][0]) return 0;
    for (int i = 0; i < n - 1; i++) {
        if (mv >= pts[i + 1][0]) {
            int num = (mv - pts[i + 1][0]) * (pts[i][1] - pts[i + 1][1]);
            int den = pts[i][0] - pts[i + 1][0];
            return pts[i + 1][1] + (num + den / 2) / den;
        }
    }
    return 0;
}

static void publish_ha_discovery_once(void) {
    if (s_ha_discovery_sent) return;

    const char *van = CONFIG_BCA_VAN_ID;
    static char dev_van[256];
    static char dev_van_short[96];
    static char dev_trk[256];
    static char dev_trk_short[96];
    static char avty_van[384];
    static char p[1152];

    /* Two separate HA devices so HomeKit automatically links the right battery % to each:
     * - VW California <van>         -> Zweitbatterie Stand (%) on Heater / Camping switches
     * - VW California <van> Tracker -> Tracker Batterie Stand (%) on Temp / Humidity sensors */
    snprintf(dev_van, sizeof(dev_van),
             "\"dev\":{\"ids\":[\"bca_%s\"],\"name\":\"VW California %s\",\"mf\":\"Volkswagen / OpenCalifornia\",\"mdl\":\"California T7\"}",
             van, van);
    snprintf(dev_van_short, sizeof(dev_van_short), "\"dev\":{\"ids\":[\"bca_%s\"]}", van);

    snprintf(dev_trk, sizeof(dev_trk),
             "\"dev\":{\"ids\":[\"bca_%s_tracker\"],\"name\":\"VW California %s Tracker\",\"mf\":\"LilyGO\",\"mdl\":\"%s\"}",
             van, van, BOARD_MODEL_NAME);
    snprintf(dev_trk_short, sizeof(dev_trk_short), "\"dev\":{\"ids\":[\"bca_%s_tracker\"]}", van);

    /* Combined availability for vehicle controls/sensors: requires BOTH board online AND van reachable via BLE */
    snprintf(avty_van, sizeof(avty_van),
             "\"avty\":[{\"t\":\"%s\"},{\"t\":\"%s\",\"val_tpl\":\"{{ 'offline' if value_json.ble.status in ['unit_unreachable','unpaired'] else 'online' }}\"}],\"avty_mode\":\"all\"",
             s_topic_avail, s_topic_status);

    /* 1. Air Heater Switch */
    snprintf(p, sizeof(p),
             "{\"name\":\"Luftstandheizung\",\"unique_id\":\"bca_%s_airheater\",%s,"
             "\"stat_t\":\"%s\",\"val_tpl\":\"{{ 'ON' if value_json.airheater.running else 'OFF' }}\","
             "\"cmd_t\":\"%s\",\"pl_on\":\"ON\",\"pl_off\":\"OFF\",\"ic\":\"mdi:radiator\",%s}",
             van, avty_van, s_topic_status, s_topic_ha_heater_power, dev_van);
    pub_disc("switch", "airheater", p);

    /* 2. Air Heater Level (1..10) */
    snprintf(p, sizeof(p),
             "{\"name\":\"Heizstufe\",\"unique_id\":\"bca_%s_heater_level\",%s,"
             "\"stat_t\":\"%s\",\"val_tpl\":\"{{ value_json.airheater.level }}\","
             "\"cmd_t\":\"%s\",\"min\":1,\"max\":10,\"step\":1,\"ic\":\"mdi:thermometer\",%s}",
             van, avty_van, s_topic_status, s_topic_ha_heater_level, dev_van_short);
    pub_disc("number", "heater_level", p);

    /* 3. Air Heater Runtime (10..120 min, step 10) */
    snprintf(p, sizeof(p),
             "{\"name\":\"Heizung Laufzeit\",\"unique_id\":\"bca_%s_heater_runtime\",%s,"
             "\"stat_t\":\"%s\",\"val_tpl\":\"{{ value_json.airheater.running_time_min }}\","
             "\"cmd_t\":\"%s\",\"min\":10,\"max\":120,\"step\":10,\"unit_of_meas\":\"min\",\"ic\":\"mdi:timer\",%s}",
             van, avty_van, s_topic_status, s_topic_ha_heater_runtime, dev_van_short);
    pub_disc("number", "heater_runtime", p);

    /* 4. BLE Keep-Alive Poll Interval (0..120 min) — tracker setting, stays online */
    snprintf(p, sizeof(p),
             "{\"name\":\"BLE Keep-Alive Intervall\",\"unique_id\":\"bca_%s_ble_poll\",\"avty_t\":\"%s\","
             "\"stat_t\":\"%s\",\"val_tpl\":\"{{ value_json.ble.poll_interval_min }}\","
             "\"cmd_t\":\"%s\",\"min\":0,\"max\":120,\"step\":5,\"unit_of_meas\":\"min\",\"ic\":\"mdi:bluetooth-connect\",%s}",
             van, s_topic_avail, s_topic_status, s_topic_ha_poll_min, dev_trk);
    pub_disc("number", "ble_poll", p);

    /* 5. Button: Poll T7 Now — tracker action, stays online */
    snprintf(p, sizeof(p),
             "{\"name\":\"Bus jetzt abfragen\",\"unique_id\":\"bca_%s_ble_poll_btn\",\"avty_t\":\"%s\","
             "\"cmd_t\":\"%s\",\"ic\":\"mdi:refresh\",%s}",
             van, s_topic_avail, s_topic_ha_poll_press, dev_trk_short);
    pub_disc("button", "ble_poll_btn", p);

    /* 6. Clear unfitted vehicle entities (WiFi only to save 1NCE packets) */
    if (s_active == TRANS_WIFI) {
        pub_disc("switch", "cooler", "");
        pub_disc("sensor", "water_fresh", "");
        pub_disc("sensor", "water_waste", "");
    }

    /* 7. Camping Mode Switch */
    snprintf(p, sizeof(p),
             "{\"name\":\"Campingmodus\",\"unique_id\":\"bca_%s_camping\",%s,"
             "\"stat_t\":\"%s\",\"val_tpl\":\"{{ 'ON' if value_json.camping.master_on else 'OFF' }}\","
             "\"cmd_t\":\"%s\",\"pl_on\":\"ON\",\"pl_off\":\"OFF\",\"ic\":\"mdi:tent\",%s}",
             van, avty_van, s_topic_status, s_topic_ha_camping_master, dev_van_short);
    pub_disc("switch", "camping", p);

    /* 8. Leisure Battery Voltage & SoC + Ignition (vehicle-dependent) */
    snprintf(p, sizeof(p),
             "{\"name\":\"Zweitbatterie Spannung\",\"unique_id\":\"bca_%s_batt2_v\",%s,"
             "\"stat_t\":\"%s\",\"val_tpl\":\"{{ value_json.energy.batt2_v }}\","
             "\"unit_of_meas\":\"V\",\"dev_cla\":\"voltage\",%s}",
             van, avty_van, s_topic_status, dev_van_short);
    pub_disc("sensor", "batt2_v", p);

    snprintf(p, sizeof(p),
             "{\"name\":\"Zweitbatterie Stand\",\"unique_id\":\"bca_%s_batt2_pct\",%s,"
             "\"stat_t\":\"%s\",\"val_tpl\":\"{{ value_json.energy.soc2_pct }}\","
             "\"unit_of_meas\":\"%%\",\"dev_cla\":\"battery\",%s}",
             van, avty_van, s_topic_status, dev_van_short);
    pub_disc("sensor", "batt2_pct", p);

    snprintf(p, sizeof(p),
             "{\"name\":\"Bus Zündung\",\"unique_id\":\"bca_%s_ignition\",%s,"
             "\"stat_t\":\"%s\",\"val_tpl\":\"{{ 'ON' if value_json.vehicle.ignition_on else 'OFF' }}\","
             "\"pl_on\":\"ON\",\"pl_off\":\"OFF\",\"dev_cla\":\"running\",\"ic\":\"mdi:key-variant\",%s}",
             van, avty_van, s_topic_status, dev_van_short);
    pub_disc("binary_sensor", "ignition", p);

    /* 9. Tracker Diagnostics (stay online whenever board is online, separate Tracker device) */
    snprintf(p, sizeof(p),
             "{\"name\":\"Bus BLE Verbunden\",\"unique_id\":\"bca_%s_ble_conn\",\"avty_t\":\"%s\","
             "\"stat_t\":\"%s\",\"val_tpl\":\"{{ 'OFF' if value_json.ble.status in ['unit_unreachable','unpaired'] else 'ON' }}\","
             "\"pl_on\":\"ON\",\"pl_off\":\"OFF\",\"dev_cla\":\"connectivity\",\"ic\":\"mdi:bluetooth-connect\",%s}",
             van, s_topic_avail, s_topic_status, dev_trk_short);
    pub_disc("binary_sensor", "ble_conn", p);

    snprintf(p, sizeof(p),
             "{\"name\":\"BLE Status\",\"unique_id\":\"bca_%s_ble_status\",\"avty_t\":\"%s\","
             "\"stat_t\":\"%s\",\"val_tpl\":\"{{ value_json.ble.status }}\","
             "\"ic\":\"mdi:bluetooth\",%s}",
             van, s_topic_avail, s_topic_status, dev_trk_short);
    pub_disc("sensor", "ble_status", p);

    snprintf(p, sizeof(p),
             "{\"name\":\"Funk-Transport\",\"unique_id\":\"bca_%s_transport\",\"avty_t\":\"%s\","
             "\"stat_t\":\"%s\",\"val_tpl\":\"{{ value_json.transport }}\","
             "\"ic\":\"mdi:antenna\",%s}",
             van, s_topic_avail, s_topic_status, dev_trk_short);
    pub_disc("sensor", "transport", p);

    snprintf(p, sizeof(p),
             "{\"name\":\"Tracker Batterie\",\"unique_id\":\"bca_%s_board_batt\",\"avty_t\":\"%s\","
             "\"stat_t\":\"%s\",\"val_tpl\":\"{{ value_json.board.batt_mv }}\","
             "\"unit_of_meas\":\"mV\",\"dev_cla\":\"voltage\",%s}",
             van, s_topic_avail, s_topic_status, dev_trk_short);
    pub_disc("sensor", "board_batt", p);

    snprintf(p, sizeof(p),
             "{\"name\":\"Tracker Batterie Stand\",\"unique_id\":\"bca_%s_board_batt_pct\",\"avty_t\":\"%s\","
             "\"stat_t\":\"%s\",\"val_tpl\":\"{{ value_json.board.batt_pct }}\","
             "\"unit_of_meas\":\"%%\",\"dev_cla\":\"battery\",%s}",
             van, s_topic_avail, s_topic_status, dev_trk_short);
    pub_disc("sensor", "board_batt_pct", p);

    snprintf(p, sizeof(p),
             "{\"name\":\"LTE-M Signal (CSQ)\",\"unique_id\":\"bca_%s_csq\",\"avty_t\":\"%s\","
             "\"stat_t\":\"%s\",\"val_tpl\":\"{{ value_json.board.rssi_csq }}\","
             "\"ic\":\"mdi:signal-cellular-3\",%s}",
             van, s_topic_avail, s_topic_status, dev_trk_short);
    pub_disc("sensor", "csq", p);

    snprintf(p, sizeof(p),
             "{\"name\":\"LTE-M Signal\",\"unique_id\":\"bca_%s_rssi_dbm\",\"avty_t\":\"%s\","
             "\"stat_t\":\"%s\",\"val_tpl\":\"{{ value_json.board.rssi_dbm }}\","
             "\"unit_of_meas\":\"dBm\",\"dev_cla\":\"signal_strength\",%s}",
             van, s_topic_avail, s_topic_status, dev_trk_short);
    pub_disc("sensor", "rssi_dbm", p);

    /* 10. SHT4x Interior Temperature & Humidity (Tracker device -> inherits Tracker Battery % in HomeKit) */
    if (sht4x_is_present()) {
        snprintf(p, sizeof(p),
                 "{\"name\":\"Innentemperatur\",\"unique_id\":\"bca_%s_env_temp\",\"avty_t\":\"%s\","
                 "\"stat_t\":\"%s\",\"val_tpl\":\"{{ value_json.env.temp_c }}\","
                 "\"unit_of_meas\":\"°C\",\"dev_cla\":\"temperature\",\"stat_cla\":\"measurement\",%s}",
                 van, s_topic_avail, s_topic_status, dev_trk_short);
        pub_disc("sensor", "env_temp", p);

        snprintf(p, sizeof(p),
                 "{\"name\":\"Innenluftfeuchte\",\"unique_id\":\"bca_%s_env_hum\",\"avty_t\":\"%s\","
                 "\"stat_t\":\"%s\",\"val_tpl\":\"{{ value_json.env.humidity_pct }}\","
                 "\"unit_of_meas\":\"%%\",\"dev_cla\":\"humidity\",\"stat_cla\":\"measurement\",%s}",
                 van, s_topic_avail, s_topic_status, dev_trk_short);
        pub_disc("sensor", "env_hum", p);
    }

    s_ha_discovery_sent = true;
    ESP_LOGI(TAG, "Published Home Assistant MQTT Discovery configs (once per boot)");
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
    if (topic_eq(topic, topic_len, s_topic_ha_camping_master)) {
        s_cmd_cb("campingmode", "master", strcasecmp(val, "ON") == 0 ? "on" : "off", 0, false, "ha");
        return;
    }
    if (topic_eq(topic, topic_len, s_topic_ha_poll_min)) {
        int n = atoi(val);
        s_cmd_cb("ble", "set_poll_min", val, n, true, "ha");
        return;
    }
    if (topic_eq(topic, topic_len, s_topic_ha_poll_press)) {
        s_cmd_cb("ble", "poll", "now", 0, false, "ha");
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

/* ---- WiFi MQTT path ------------------------------------------------------ */

static void wifi_mqtt_event_handler(void *arg, esp_event_base_t base, int32_t event_id, void *event_data) {
    (void)arg; (void)base;
    esp_mqtt_event_handle_t ev = (esp_mqtt_event_handle_t)event_data;

    switch ((esp_mqtt_event_id_t)event_id) {
        case MQTT_EVENT_CONNECTED:
            if (s_lte_mqtt_up) {
                sim7080g_mqtt_disconnect();
                s_lte_mqtt_up = false;
                vTaskDelay(pdMS_TO_TICKS(200));
            }
            s_wifi_mqtt_up = true;
            s_active = TRANS_WIFI;
            ESP_LOGI(TAG, "WiFi MQTT connected to %s", CONFIG_BCA_MQTT_URI);
            esp_mqtt_client_publish(s_wifi_mqtt, s_topic_avail, "online", 0, 1, 1);
            esp_mqtt_client_subscribe(s_wifi_mqtt, s_topic_cmd, 1);
            esp_mqtt_client_subscribe(s_wifi_mqtt, s_topic_ha_heater_power, 1);
            esp_mqtt_client_subscribe(s_wifi_mqtt, s_topic_ha_heater_level, 1);
            esp_mqtt_client_subscribe(s_wifi_mqtt, s_topic_ha_heater_runtime, 1);
            esp_mqtt_client_subscribe(s_wifi_mqtt, s_topic_ha_camping_master, 1);
            esp_mqtt_client_subscribe(s_wifi_mqtt, s_topic_ha_poll_min, 1);
            esp_mqtt_client_subscribe(s_wifi_mqtt, s_topic_ha_poll_press, 1);
            publish_ha_discovery_once();
            if (s_conn_cb) s_conn_cb();
            break;
        case MQTT_EVENT_DISCONNECTED:
            s_wifi_mqtt_up = false;
            if (s_active == TRANS_WIFI) s_active = TRANS_NONE;
            ESP_LOGW(TAG, "WiFi MQTT disconnected");
            break;
        case MQTT_EVENT_DATA:
            handle_mqtt_message(ev->topic, ev->topic_len, ev->data, ev->data_len);
            break;
        case MQTT_EVENT_ERROR:
            ESP_LOGE(TAG, "WiFi MQTT error (type=%d)", ev->error_handle ? ev->error_handle->error_type : -1);
            break;
        default:
            break;
    }
}

static void start_wifi_mqtt_client(void) {
    if (strlen(CONFIG_BCA_MQTT_URI) == 0) return;

    if (s_wifi_mqtt) {
        if (!s_wifi_mqtt_started) {
            if (esp_mqtt_client_start(s_wifi_mqtt) == ESP_OK) {
                s_wifi_mqtt_started = true;
            }
        } else if (!s_wifi_mqtt_up) {
            esp_mqtt_client_reconnect(s_wifi_mqtt);
        }
        return;
    }

    esp_mqtt_client_config_t cfg = {
        .broker.address.uri = CONFIG_BCA_MQTT_URI,
        .broker.verification.crt_bundle_attach = esp_crt_bundle_attach,
        .credentials.client_id = s_client_id,
        .credentials.username = strlen(CONFIG_BCA_MQTT_USERNAME) > 0 ? CONFIG_BCA_MQTT_USERNAME : NULL,
        .credentials.authentication.password = strlen(CONFIG_BCA_MQTT_PASSWORD) > 0 ? CONFIG_BCA_MQTT_PASSWORD : NULL,
        .session.keepalive = 90,
        .session.last_will = {
            .topic = s_topic_avail,
            .msg = "offline",
            .msg_len = 7,
            .qos = 1,
            .retain = 1,
        },
    };

    s_wifi_mqtt = esp_mqtt_client_init(&cfg);
    if (!s_wifi_mqtt) return;
    esp_mqtt_client_register_event(s_wifi_mqtt, ESP_EVENT_ANY_ID, wifi_mqtt_event_handler, NULL);
    if (esp_mqtt_client_start(s_wifi_mqtt) == ESP_OK) {
        s_wifi_mqtt_started = true;
    }
}

static void stop_wifi_quietly(void) {
    if (s_wifi_mqtt && s_wifi_mqtt_started) {
        esp_mqtt_client_stop(s_wifi_mqtt);
        s_wifi_mqtt_started = false;
        s_wifi_mqtt_up = false;
        if (s_active == TRANS_WIFI) s_active = TRANS_NONE;
    }
    if (s_wifi_running) {
        s_wifi_running = false;
        esp_wifi_stop();
    }
}

static bool try_wifi_probe(int max_wait_s) {
    if (strlen(CONFIG_BCA_WIFI_SSID) == 0) return false;
    ESP_LOGI(TAG, "Probing home WiFi '%s' for up to %d s...", CONFIG_BCA_WIFI_SSID, max_wait_s);
    if (!s_wifi_running) {
        if (esp_wifi_start() != ESP_OK) return false;
    }
    for (int i = 0; i < max_wait_s; i++) {
        if (s_wifi_mqtt_up) return true;
        vTaskDelay(pdMS_TO_TICKS(1000));
    }
    if (!s_wifi_mqtt_up) {
        stop_wifi_quietly();
        return false;
    }
    return true;
}

static void wifi_event_handler(void *arg, esp_event_base_t event_base, int32_t event_id, void *event_data) {
    (void)arg;
    if (event_base == WIFI_EVENT && event_id == WIFI_EVENT_STA_START) {
        s_wifi_running = true;
        esp_wifi_set_ps(WIFI_PS_MIN_MODEM); /* Required for clean 2.4 GHz WiFi+BLE coexistence & lower power */
        esp_wifi_connect();
    } else if (event_base == WIFI_EVENT && event_id == WIFI_EVENT_STA_STOP) {
        s_wifi_running = false;
        s_wifi_ip_up = false;
    } else if (event_base == WIFI_EVENT && event_id == WIFI_EVENT_STA_DISCONNECTED) {
        s_wifi_ip_up = false;
        if (s_wifi_running) {
            esp_wifi_connect();
        }
    } else if (event_base == IP_EVENT && event_id == IP_EVENT_STA_GOT_IP) {
        ip_event_got_ip_t *event = (ip_event_got_ip_t *)event_data;
        s_wifi_ip_up = true;
        ESP_LOGI(TAG, "WiFi IP: " IPSTR, IP2STR(&event->ip_info.ip));
        start_wifi_mqtt_client();
    }
}

/* ---- LTE-M Native SIM7080G MQTTS path ------------------------------------ */

static void on_lte_mqtt_msg(const char *topic, const char *payload) {
    handle_mqtt_message(topic, (int)strlen(topic), payload, (int)strlen(payload));
}

static void on_lte_mqtt_disc(void) {
    s_lte_mqtt_up = false;
    if (s_active == TRANS_LTE) s_active = TRANS_NONE;
}

static esp_err_t bring_up_lte_mqtt(void) {
    if (!s_broker_host[0]) return ESP_ERR_INVALID_STATE;

    if (sim7080g_lte_attach(CONFIG_BCA_LTE_APN, 45000) != ESP_OK) {
        return ESP_FAIL;
    }

    esp_err_t err = sim7080g_mqtt_connect(
        s_broker_host, s_broker_port, s_broker_tls,
        s_client_id, CONFIG_BCA_MQTT_USERNAME, CONFIG_BCA_MQTT_PASSWORD,
        CONFIG_BCA_LTE_KEEPALIVE_SEC, s_topic_avail, "offline",
        on_lte_mqtt_msg, on_lte_mqtt_disc);
    if (err != ESP_OK) return err;

    s_lte_mqtt_up = true;
    s_active = TRANS_LTE;

    sim7080g_mqtt_publish(s_topic_avail, "online", 1, true);
    sim7080g_mqtt_subscribe(s_topic_cmd, 1);
    sim7080g_mqtt_subscribe(s_topic_ha_heater_power, 1);
    sim7080g_mqtt_subscribe(s_topic_ha_heater_level, 1);
    sim7080g_mqtt_subscribe(s_topic_ha_heater_runtime, 1);
    sim7080g_mqtt_subscribe(s_topic_ha_camping_master, 1);
    sim7080g_mqtt_subscribe(s_topic_ha_poll_min, 1);
    sim7080g_mqtt_subscribe(s_topic_ha_poll_press, 1);

    publish_ha_discovery_once();
    if (s_conn_cb) s_conn_cb();
    return ESP_OK;
}

static void transport_supervisor_task(void *arg) {
    (void)arg;
    const bool has_wifi_cfg = strlen(CONFIG_BCA_WIFI_SSID) > 0;
    int lte_backoff_s = 30;
    int lte_fail_count = 0;
    int64_t last_lte_check_s = 0;
    int64_t last_wifi_probe_s = 0;

    if (has_wifi_cfg) {
        ESP_LOGI(TAG, "Waiting up to %d s for WiFi '%s' before LTE-M fallback...",
                 CONFIG_BCA_WIFI_FALLBACK_SEC, CONFIG_BCA_WIFI_SSID);
        for (int i = 0; i < CONFIG_BCA_WIFI_FALLBACK_SEC; i++) {
            if (s_wifi_mqtt_up) break;
            vTaskDelay(pdMS_TO_TICKS(1000));
        }
        last_wifi_probe_s = esp_timer_get_time() / 1000000LL;
    }

    while (1) {
        int64_t now_s = esp_timer_get_time() / 1000000LL;

        /* If WiFi is connected & MQTT is up, stay on WiFi (0 bytes 1NCE!) */
        if (s_wifi_mqtt_up) {
            lte_backoff_s = 30;
            lte_fail_count = 0;
            vTaskDelay(pdMS_TO_TICKS(5000));
            continue;
        }

        /* If WiFi was running but lost IP/MQTT, pause WiFi radio to save power & BLE coexistence */
        if (has_wifi_cfg && s_wifi_running && !s_wifi_ip_up) {
            ESP_LOGW(TAG, "WiFi unavailable — pausing WiFi STA and switching to 1NCE LTE-M");
            stop_wifi_quietly();
        }

#if CONFIG_BCA_LTE_ENABLE
        /* Local UART healthcheck every 60 s (0 cellular bytes) to catch silent NAT/tower drops */
        if (s_lte_mqtt_up && (now_s - last_lte_check_s) >= 60) {
            last_lte_check_s = now_s;
            if (!sim7080g_mqtt_verify_connected()) {
                s_lte_mqtt_up = false;
                if (s_active == TRANS_LTE) s_active = TRANS_NONE;
            }
        }

        /* Periodically check if we arrived back home in WiFi range (every 30 min) to save 1NCE */
        if (has_wifi_cfg && s_lte_mqtt_up && (now_s - last_wifi_probe_s) >= 1800) {
            last_wifi_probe_s = now_s;
            if (try_wifi_probe(12)) {
                ESP_LOGI(TAG, "Switched back to home WiFi — 1NCE LTE-M paused");
                continue;
            }
        }

        if (!s_lte_mqtt_up || !sim7080g_mqtt_is_connected()) {
            s_lte_mqtt_up = false;
            if (s_active == TRANS_LTE) s_active = TRANS_NONE;

            /* Before spending a fresh LTE-M TLS handshake, briefly check if home WiFi is available */
            if (has_wifi_cfg && (now_s - last_wifi_probe_s) >= 60) {
                last_wifi_probe_s = now_s;
                if (try_wifi_probe(15)) {
                    ESP_LOGI(TAG, "Recovered via home WiFi!");
                    lte_backoff_s = 30;
                    lte_fail_count = 0;
                    continue;
                }
            }

            if (bring_up_lte_mqtt() == ESP_OK) {
                lte_backoff_s = 30;
                lte_fail_count = 0;
                last_lte_check_s = esp_timer_get_time() / 1000000LL;
            } else {
                lte_fail_count++;
                if (lte_fail_count == 2) {
                    /* Clear potentially stale PDP/NAT context before next attempt */
                    sim7080g_lte_reset_pdp();
                } else if (lte_fail_count >= 3 && (lte_fail_count % 3) == 0) {
                    ESP_LOGW(TAG, "Multiple LTE-M reconnect failures (%d) — power-cycling SIM7080G...",
                             lte_fail_count);
                    sim7080g_power_off();
                    vTaskDelay(pdMS_TO_TICKS(2000));
                    sim7080g_power_on();
                }
                ESP_LOGW(TAG, "LTE-M MQTTS connect failed (#%d); retrying in %d s (1NCE data-safe backoff)",
                         lte_fail_count, lte_backoff_s);
                vTaskDelay(pdMS_TO_TICKS(lte_backoff_s * 1000));
                if (lte_backoff_s < 300) lte_backoff_s *= 2;
                continue;
            }
        }
#endif
        vTaskDelay(pdMS_TO_TICKS(5000));
    }
}

esp_err_t wifi_mqtt_start(bca_cmd_cb_t on_cmd, bca_conn_cb_t on_connected) {
    s_cmd_cb = on_cmd;
    s_conn_cb = on_connected;

    uint8_t mac[6] = {0};
    esp_read_mac(mac, ESP_MAC_WIFI_STA);
    snprintf(s_client_id, sizeof(s_client_id), "bca_%02X%02X%02X", mac[3], mac[4], mac[5]);

    const char *van = CONFIG_BCA_VAN_ID;
    snprintf(s_topic_avail, sizeof(s_topic_avail), "calicamper/%s/availability", van);
    snprintf(s_topic_status, sizeof(s_topic_status), "calicamper/%s/status", van);
    snprintf(s_topic_cmd, sizeof(s_topic_cmd), "calicamper/%s/cmd", van);
    snprintf(s_topic_result, sizeof(s_topic_result), "calicamper/%s/cmd_result", van);

    snprintf(s_topic_ha_heater_power, sizeof(s_topic_ha_heater_power), "calicamper/%s/ha/airheater/power/set", van);
    snprintf(s_topic_ha_heater_level, sizeof(s_topic_ha_heater_level), "calicamper/%s/ha/airheater/level/set", van);
    snprintf(s_topic_ha_heater_runtime, sizeof(s_topic_ha_heater_runtime), "calicamper/%s/ha/airheater/runtime/set", van);
    snprintf(s_topic_ha_camping_master, sizeof(s_topic_ha_camping_master), "calicamper/%s/ha/camping/master/set", van);
    snprintf(s_topic_ha_poll_min, sizeof(s_topic_ha_poll_min), "calicamper/%s/ha/ble/poll_min/set", van);
    snprintf(s_topic_ha_poll_press, sizeof(s_topic_ha_poll_press), "calicamper/%s/ha/ble/poll/press", van);

    parse_mqtt_uri(CONFIG_BCA_MQTT_URI, s_broker_host, sizeof(s_broker_host), &s_broker_port, &s_broker_tls);

    if (strlen(CONFIG_BCA_WIFI_SSID) > 0) {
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
    }

    xTaskCreate(transport_supervisor_task, "net_sup", 5120, NULL, 4, NULL);
    return ESP_OK;
}

bool wifi_mqtt_is_connected(void) {
    return (s_active == TRANS_WIFI && s_wifi_mqtt_up) ||
           (s_active == TRANS_LTE && s_lte_mqtt_up);
}

bool wifi_mqtt_is_lte(void) {
    return s_active == TRANS_LTE && s_lte_mqtt_up;
}

const char *wifi_mqtt_transport_name(void) {
    if (s_active == TRANS_WIFI && s_wifi_mqtt_up) return "wifi";
    if (s_active == TRANS_LTE && s_lte_mqtt_up) return "lte-m";
    return "offline";
}

esp_err_t wifi_mqtt_publish_status(const bca_board_extra_t *extra,
                                   const sim7080g_info_t *modem,
                                   const ble_camper_snapshot_t *ble) {
    if (!wifi_mqtt_is_connected() || !extra || !modem || !ble) {
        return ESP_ERR_INVALID_STATE;
    }

    cJSON *root = cJSON_CreateObject();
    cJSON_AddNumberToObject(root, "uptime_s", (double)(esp_timer_get_time() / 1000000LL));
    cJSON_AddStringToObject(root, "transport", wifi_mqtt_transport_name());

    cJSON *board = cJSON_AddObjectToObject(root, "board");
    int batt_mv = extra->adc_batt_mv > 0 ? extra->adc_batt_mv : modem->batt_mv;
    cJSON_AddNumberToObject(board, "batt_mv", batt_mv);
    if (extra->adc_batt_mv > 0) {
        cJSON_AddNumberToObject(board, "batt_pct", liion_mv_to_pct(extra->adc_batt_mv));
    } else if (modem->batt_pct >= 0) {
        cJSON_AddNumberToObject(board, "batt_pct", modem->batt_pct);
    } else {
        cJSON_AddNullToObject(board, "batt_pct");
    }
    cJSON_AddBoolToObject(board, "modem_ready", modem->responsive);
    cJSON_AddStringToObject(board, "modem_model", modem->model);
    cJSON_AddBoolToObject(board, "sim_ready", modem->sim_ready);
    cJSON_AddNumberToObject(board, "rssi_csq", modem->rssi_csq);
    if (modem->rssi_csq >= 0 && modem->rssi_csq <= 31) {
        cJSON_AddNumberToObject(board, "rssi_dbm", -113 + (modem->rssi_csq * 2));
    } else {
        cJSON_AddNullToObject(board, "rssi_dbm");
    }

    cJSON *j_ble = cJSON_AddObjectToObject(root, "ble");
    cJSON_AddBoolToObject(j_ble, "paired", ble->paired);
    cJSON_AddBoolToObject(j_ble, "connected", ble->connected);
    cJSON_AddBoolToObject(j_ble, "awaiting_passkey", ble->awaiting_passkey);
    cJSON_AddStringToObject(j_ble, "status", ble->ble_status);
    cJSON_AddNumberToObject(j_ble, "poll_interval_min", ble->poll_interval_min);
    if (ble->last_poll_age_s >= 0) cJSON_AddNumberToObject(j_ble, "last_poll_age_s", (double)ble->last_poll_age_s);
    else cJSON_AddNullToObject(j_ble, "last_poll_age_s");

    cJSON *heater = cJSON_AddObjectToObject(root, "airheater");
    cJSON_AddBoolToObject(heater, "running", ble->heater_running);
    cJSON_AddNumberToObject(heater, "level", ble->heater_level);
    cJSON_AddNumberToObject(heater, "running_time_min", ble->heater_runtime_min);
    cJSON_AddNumberToObject(heater, "remaining_min", ble->heater_remaining_min);
    cJSON_AddNumberToObject(heater, "error_code", ble->heater_error_code);

    cJSON *energy = cJSON_AddObjectToObject(root, "energy");
    if (ble->has_energy) {
        cJSON_AddNumberToObject(energy, "batt2_v", (double)((int)(ble->batt2_v * 10.0f + 0.5f)) / 10.0);
        if (ble->soc2_pct >= 0) cJSON_AddNumberToObject(energy, "soc2_pct", ble->soc2_pct);
        else cJSON_AddNullToObject(energy, "soc2_pct");
        cJSON_AddStringToObject(energy, "shore_state", ble->shore_state);
    } else {
        cJSON_AddNullToObject(energy, "batt2_v");
        cJSON_AddNullToObject(energy, "soc2_pct");
    }

    cJSON *camping = cJSON_AddObjectToObject(root, "camping");
    cJSON_AddBoolToObject(camping, "master_on", ble->camping_master_on);

    cJSON *vehicle = cJSON_AddObjectToObject(root, "vehicle");
    if (ble->has_vehicle) cJSON_AddBoolToObject(vehicle, "ignition_on", ble->ignition_on);
    else cJSON_AddNullToObject(vehicle, "ignition_on");

    cJSON *env = cJSON_AddObjectToObject(root, "env");
    if (extra->has_env) {
        cJSON_AddNumberToObject(env, "temp_c", (double)roundf(extra->temp_c * 10.0f) / 10.0);
        cJSON_AddNumberToObject(env, "humidity_pct", (double)roundf(extra->humidity_pct * 10.0f) / 10.0);
    } else {
        cJSON_AddNullToObject(env, "temp_c");
        cJSON_AddNullToObject(env, "humidity_pct");
    }

    char *json = cJSON_PrintUnformatted(root);
    cJSON_Delete(root);
    if (!json) return ESP_ERR_NO_MEM;

    esp_err_t err = raw_publish(s_topic_status, json, 1, true);
    free(json);
    return err;
}

esp_err_t wifi_mqtt_publish_cmd_result(const char *req_id, bool ok, bool applied, const char *reason) {
    if (!wifi_mqtt_is_connected()) return ESP_ERR_INVALID_STATE;

    cJSON *root = cJSON_CreateObject();
    cJSON_AddStringToObject(root, "id", req_id ? req_id : "");
    cJSON_AddBoolToObject(root, "ok", ok);
    cJSON_AddBoolToObject(root, "applied", applied);
    cJSON_AddStringToObject(root, "reason", reason ? reason : "");

    char *json = cJSON_PrintUnformatted(root);
    cJSON_Delete(root);
    if (!json) return ESP_ERR_NO_MEM;

    esp_err_t err = raw_publish(s_topic_result, json, 1, false);
    free(json);
    return err;
}
