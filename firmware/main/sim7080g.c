#include "sim7080g.h"
#include "board_pins.h"
#include "isrg_root_x1.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "driver/gpio.h"
#include "driver/uart.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/event_groups.h"
#include "freertos/queue.h"
#include "freertos/semphr.h"
#include "freertos/task.h"

static const char *TAG = "sim7080g";

#define EV_AT_OK        (1 << 0)
#define EV_AT_ERR       (1 << 1)
#define EV_PROMPT       (1 << 2)
#define EV_DOWNLOAD     (1 << 3)
#define EV_PDP_ACTIVE   (1 << 4)

typedef struct {
    char topic[128];
    char payload[512];
} urc_mqtt_msg_t;

static SemaphoreHandle_t s_at_lock = NULL;
static EventGroupHandle_t s_ev = NULL;
static QueueHandle_t s_mqtt_rx_q = NULL;

static bool s_initialized = false;
static bool s_gnss_on = false;
static volatile bool s_mqtt_connected = false;
static volatile bool s_pdp_active = false;
static char s_ip_addr[24] = "";

static sim7080g_mqtt_msg_cb_t s_mqtt_msg_cb = NULL;
static sim7080g_mqtt_disc_cb_t s_mqtt_disc_cb = NULL;

/* Active AT command capture buffer (protected by s_at_lock during command execution) */
static char *s_cap_buf = NULL;
static size_t s_cap_size = 0;
static size_t s_cap_pos = 0;
static volatile bool s_capturing = false;

static void trim_crlf(char *s) {
    size_t len = strlen(s);
    while (len > 0 && (s[len - 1] == '\r' || s[len - 1] == '\n' || s[len - 1] == ' ')) {
        s[--len] = '\0';
    }
}

static void extract_first_data_line(const char *resp, const char *echo_cmd, char *out, size_t out_size) {
    out[0] = '\0';
    if (!resp || out_size == 0) return;

    const char *p = resp;
    while (*p) {
        const char *eol = strpbrk(p, "\r\n");
        size_t len = eol ? (size_t)(eol - p) : strlen(p);
        if (len > 0) {
            char line[160];
            size_t copy = len < sizeof(line) - 1 ? len : sizeof(line) - 1;
            memcpy(line, p, copy);
            line[copy] = '\0';
            trim_crlf(line);
            if (line[0] != '\0' &&
                strcmp(line, "OK") != 0 &&
                strcmp(line, "ERROR") != 0 &&
                (!echo_cmd || strcmp(line, echo_cmd) != 0)) {
                snprintf(out, out_size, "%s", line);
                return;
            }
        }
        if (!eol) break;
        p = eol;
        while (*p == '\r' || *p == '\n') p++;
    }
}

static void handle_smsub_urc(const char *line) {
    /* Format: +SMSUB: "<topic>","<payload>" (payload may contain JSON quotes) */
    const char *q1 = strchr(line, '"');
    if (!q1) return;
    const char *sep = strstr(q1 + 1, "\",\"");
    if (!sep) return;
    const char *q_last = strrchr(sep + 3, '"');
    if (!q_last || q_last < sep + 3) return;

    urc_mqtt_msg_t msg = {0};
    size_t tlen = (size_t)(sep - (q1 + 1));
    if (tlen >= sizeof(msg.topic)) tlen = sizeof(msg.topic) - 1;
    memcpy(msg.topic, q1 + 1, tlen);
    msg.topic[tlen] = '\0';

    size_t plen = (size_t)(q_last - (sep + 3));
    if (plen >= sizeof(msg.payload)) plen = sizeof(msg.payload) - 1;
    memcpy(msg.payload, sep + 3, plen);
    msg.payload[plen] = '\0';

    if (s_mqtt_rx_q) {
        xQueueSend(s_mqtt_rx_q, &msg, 0);
    }
}

static void mqtt_dispatch_task(void *arg) {
    (void)arg;
    urc_mqtt_msg_t msg;
    while (1) {
        if (xQueueReceive(s_mqtt_rx_q, &msg, portMAX_DELAY) == pdTRUE) {
            if (s_mqtt_msg_cb) {
                s_mqtt_msg_cb(msg.topic, msg.payload);
            }
        }
    }
}

static void process_uart_line(char *line) {
    trim_crlf(line);
    if (line[0] == '\0') return;

    /* Handle asynchronous URCs first so they never get swallowed by AT commands */
    if (strncmp(line, "+SMSUB:", 7) == 0) {
        ESP_LOGI(TAG, "RX URC %s", line);
        handle_smsub_urc(line);
        return;
    }
    if (strncmp(line, "+SMSTATE: 0", 11) == 0) {
        ESP_LOGW(TAG, "Modem MQTT disconnected (+SMSTATE: 0)");
        bool was = s_mqtt_connected;
        s_mqtt_connected = false;
        if (was && s_mqtt_disc_cb) {
            s_mqtt_disc_cb();
        }
        return;
    }
    if (strstr(line, "+APP PDP: 0,ACTIVE") != NULL) {
        s_pdp_active = true;
        xEventGroupSetBits(s_ev, EV_PDP_ACTIVE);
        return;
    }
    if (strstr(line, "+APP PDP: 0,DEACTIVE") != NULL) {
        s_pdp_active = false;
        if (s_mqtt_connected) {
            s_mqtt_connected = false;
            if (s_mqtt_disc_cb) s_mqtt_disc_cb();
        }
        return;
    }

    if (s_capturing && s_cap_buf && s_cap_size > 1) {
        size_t l = strlen(line);
        if (s_cap_pos + l + 2 < s_cap_size) {
            memcpy(s_cap_buf + s_cap_pos, line, l);
            s_cap_pos += l;
            s_cap_buf[s_cap_pos++] = '\n';
            s_cap_buf[s_cap_pos] = '\0';
        }
    }

    if (strcmp(line, "OK") == 0) {
        xEventGroupSetBits(s_ev, EV_AT_OK);
    } else if (strcmp(line, "ERROR") == 0 ||
               strncmp(line, "+CME ERROR:", 11) == 0 ||
               strncmp(line, "+CMS ERROR:", 11) == 0) {
        xEventGroupSetBits(s_ev, EV_AT_ERR);
    } else if (strcmp(line, "DOWNLOAD") == 0) {
        xEventGroupSetBits(s_ev, EV_DOWNLOAD);
    }
}

static void uart_rx_task(void *arg) {
    (void)arg;
    char line[768];
    size_t pos = 0;
    uint8_t chunk[128];

    while (1) {
        int n = uart_read_bytes(MODEM_UART_NUM, chunk, sizeof(chunk), pdMS_TO_TICKS(50));
        for (int i = 0; i < n; i++) {
            char c = (char)chunk[i];
            if (c == '>' && pos == 0) {
                xEventGroupSetBits(s_ev, EV_PROMPT);
                continue;
            }
            if (c == '\n') {
                line[pos] = '\0';
                process_uart_line(line);
                pos = 0;
            } else if (c != '\r') {
                if (pos < sizeof(line) - 1) {
                    line[pos++] = c;
                }
            }
        }
    }
}

esp_err_t sim7080g_init(void) {
    if (s_initialized) return ESP_OK;

    s_at_lock = xSemaphoreCreateMutex();
    s_ev = xEventGroupCreate();
    s_mqtt_rx_q = xQueueCreate(6, sizeof(urc_mqtt_msg_t));
    if (!s_at_lock || !s_ev || !s_mqtt_rx_q) return ESP_ERR_NO_MEM;

    gpio_config_t out_cfg = {
        .pin_bit_mask = (1ULL << MODEM_PWRKEY_PIN) | (1ULL << MODEM_DTR_PIN),
        .mode = GPIO_MODE_OUTPUT,
        .pull_up_en = GPIO_PULLUP_DISABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type = GPIO_INTR_DISABLE,
    };
    ESP_ERROR_CHECK(gpio_config(&out_cfg));
    gpio_set_level(MODEM_PWRKEY_PIN, 0);
    gpio_set_level(MODEM_DTR_PIN, 0);

    gpio_config_t in_cfg = {
        .pin_bit_mask = (1ULL << MODEM_RING_PIN),
        .mode = GPIO_MODE_INPUT,
        .pull_up_en = GPIO_PULLUP_ENABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type = GPIO_INTR_DISABLE,
    };
    ESP_ERROR_CHECK(gpio_config(&in_cfg));

    uart_config_t uart_cfg = {
        .baud_rate = MODEM_BAUDRATE,
        .data_bits = UART_DATA_8_BITS,
        .parity = UART_PARITY_DISABLE,
        .stop_bits = UART_STOP_BITS_1,
        .flow_ctrl = UART_HW_FLOWCTRL_DISABLE,
        .source_clk = UART_SCLK_DEFAULT,
    };
    ESP_ERROR_CHECK(uart_driver_install(MODEM_UART_NUM, 4096, 2048, 0, NULL, 0));
    ESP_ERROR_CHECK(uart_param_config(MODEM_UART_NUM, &uart_cfg));
    ESP_ERROR_CHECK(uart_set_pin(MODEM_UART_NUM, MODEM_TX_PIN, MODEM_RX_PIN,
                                 UART_PIN_NO_CHANGE, UART_PIN_NO_CHANGE));

    xTaskCreate(uart_rx_task, "sim7080_rx", 4096, NULL, 6, NULL);
    xTaskCreate(mqtt_dispatch_task, "sim7080_mq", 4096, NULL, 4, NULL);

    s_initialized = true;
    ESP_LOGI(TAG, "UART1 ready with async URC reader (TX=%d, RX=%d, PWRKEY=%d)",
             MODEM_TX_PIN, MODEM_RX_PIN, MODEM_PWRKEY_PIN);
    return ESP_OK;
}

static esp_err_t send_at_locked(const char *cmd, char *resp_buf, size_t resp_size, uint32_t timeout_ms) {
    char local_buf[256];
    s_cap_buf = (resp_buf && resp_size > 0) ? resp_buf : local_buf;
    s_cap_size = (resp_buf && resp_size > 0) ? resp_size : sizeof(local_buf);
    s_cap_pos = 0;
    s_cap_buf[0] = '\0';

    xEventGroupClearBits(s_ev, EV_AT_OK | EV_AT_ERR | EV_PROMPT | EV_DOWNLOAD);
    s_capturing = true;

    uart_write_bytes(MODEM_UART_NUM, cmd, strlen(cmd));
    uart_write_bytes(MODEM_UART_NUM, "\r\n", 2);

    EventBits_t b = xEventGroupWaitBits(s_ev, EV_AT_OK | EV_AT_ERR,
                                        pdTRUE, pdFALSE, pdMS_TO_TICKS(timeout_ms));
    s_capturing = false;
    s_cap_buf = NULL;

    if (b & EV_AT_OK) return ESP_OK;
    if (b & EV_AT_ERR) return ESP_FAIL;
    return ESP_ERR_TIMEOUT;
}

esp_err_t sim7080g_send_at(const char *cmd, char *resp_buf, size_t resp_size, uint32_t timeout_ms) {
    if (!s_initialized || !cmd) return ESP_ERR_INVALID_STATE;
    if (xSemaphoreTake(s_at_lock, pdMS_TO_TICKS(timeout_ms + 2000)) != pdTRUE) {
        return ESP_ERR_TIMEOUT;
    }
    esp_err_t err = send_at_locked(cmd, resp_buf, resp_size, timeout_ms);
    xSemaphoreGive(s_at_lock);
    return err;
}

bool sim7080g_is_alive(void) {
    return sim7080g_send_at("AT", NULL, 0, 500) == ESP_OK;
}

esp_err_t sim7080g_power_on(void) {
    if (!s_initialized) ESP_ERROR_CHECK(sim7080g_init());

    if (sim7080g_is_alive()) {
        ESP_LOGI(TAG, "SIM7080G is already responsive");
        sim7080g_send_at("ATE0", NULL, 0, 500);
        return ESP_OK;
    }

    ESP_LOGI(TAG, "Pulsing PWRKEY (GPIO %d) for %d ms...", MODEM_PWRKEY_PIN, MODEM_POWERON_PULSE_MS);
    gpio_set_level(MODEM_PWRKEY_PIN, 0);
    vTaskDelay(pdMS_TO_TICKS(100));
    gpio_set_level(MODEM_PWRKEY_PIN, 1);
    vTaskDelay(pdMS_TO_TICKS(MODEM_POWERON_PULSE_MS));
    gpio_set_level(MODEM_PWRKEY_PIN, 0);

    vTaskDelay(pdMS_TO_TICKS(MODEM_START_WAIT_MS));

    for (int attempt = 1; attempt <= 10; attempt++) {
        if (sim7080g_is_alive()) {
            ESP_LOGI(TAG, "SIM7080G responded to AT (attempt %d)", attempt);
            sim7080g_send_at("ATE0", NULL, 0, 500);
            return ESP_OK;
        }
        vTaskDelay(pdMS_TO_TICKS(500));
    }

    ESP_LOGW(TAG, "SIM7080G did not respond after power-on pulse");
    return ESP_ERR_TIMEOUT;
}

esp_err_t sim7080g_power_off(void) {
    if (!s_initialized) return ESP_ERR_INVALID_STATE;
    s_mqtt_connected = false;
    s_pdp_active = false;
    s_gnss_on = false;
    if (sim7080g_send_at("AT+CPOWD=1", NULL, 0, 2000) == ESP_OK) return ESP_OK;
    gpio_set_level(MODEM_PWRKEY_PIN, 1);
    vTaskDelay(pdMS_TO_TICKS(MODEM_POWEROFF_PULSE_MS));
    gpio_set_level(MODEM_PWRKEY_PIN, 0);
    return ESP_OK;
}

esp_err_t sim7080g_query_info(sim7080g_info_t *info) {
    if (!info) return ESP_ERR_INVALID_ARG;
    memset(info, 0, sizeof(*info));
    info->rssi_csq = 99;
    info->batt_pct = -1;
    info->batt_mv = -1;
    info->gnss_on = s_gnss_on;
    info->lte_attached = s_pdp_active;
    snprintf(info->ip_addr, sizeof(info->ip_addr), "%s", s_ip_addr);

    if (!sim7080g_is_alive()) return ESP_ERR_TIMEOUT;
    info->responsive = true;

    char resp[256];
    if (sim7080g_send_at("AT+CGMM", resp, sizeof(resp), 1000) == ESP_OK) {
        extract_first_data_line(resp, "AT+CGMM", info->model, sizeof(info->model));
    }
    if (sim7080g_send_at("AT+CGSN", resp, sizeof(resp), 1000) == ESP_OK) {
        extract_first_data_line(resp, "AT+CGSN", info->imei, sizeof(info->imei));
    }
    if (sim7080g_send_at("AT+CPIN?", resp, sizeof(resp), 1000) == ESP_OK) {
        const char *p = strstr(resp, "+CPIN:");
        if (p) {
            p += 6;
            while (*p == ' ') p++;
            size_t i = 0;
            while (p[i] && p[i] != '\r' && p[i] != '\n' && i < sizeof(info->sim_state) - 1) {
                info->sim_state[i] = p[i];
                i++;
            }
            info->sim_state[i] = '\0';
            info->sim_ready = (strcmp(info->sim_state, "READY") == 0);
        }
    } else {
        snprintf(info->sim_state, sizeof(info->sim_state), "NO_SIM");
    }

    if (sim7080g_send_at("AT+CSQ", resp, sizeof(resp), 1000) == ESP_OK) {
        const char *p = strstr(resp, "+CSQ:");
        if (p) {
            int rssi = 99, ber = 99;
            if (sscanf(p + 5, " %d,%d", &rssi, &ber) >= 1) info->rssi_csq = rssi;
        }
    }

    if (sim7080g_send_at("AT+CBC", resp, sizeof(resp), 1000) == ESP_OK) {
        const char *p = strstr(resp, "+CBC:");
        if (p) {
            int bcs = 0, bcl = -1, mv = -1;
            if (sscanf(p + 5, " %d,%d,%d", &bcs, &bcl, &mv) == 3) {
                info->batt_pct = bcl;
                info->batt_mv = mv;
            }
        }
    }

    return ESP_OK;
}

esp_err_t sim7080g_set_gnss(bool enable) {
    char cmd[48];
    snprintf(cmd, sizeof(cmd), "AT+SGPIO=0,%d,1,%d",
             MODEM_GPS_ENABLE_GPIO, enable ? MODEM_GPS_ENABLE_LEVEL : 0);
    sim7080g_send_at(cmd, NULL, 0, 1000);
    snprintf(cmd, sizeof(cmd), "AT+CGNSPWR=%d", enable ? 1 : 0);
    esp_err_t err = sim7080g_send_at(cmd, NULL, 0, 2000);
    if (err == ESP_OK) s_gnss_on = enable;
    return err;
}

esp_err_t sim7080g_read_gnss(char *buf, size_t buf_size) {
    char resp[256];
    esp_err_t err = sim7080g_send_at("AT+CGNSINF", resp, sizeof(resp), 1500);
    if (err != ESP_OK) return err;
    extract_first_data_line(resp, "AT+CGNSINF", buf, buf_size);
    return ESP_OK;
}

/* ---- Phase 3: Native SIM7080G LTE Cat-M1 & MQTTS ------------------------- */

static bool parse_cnact_ip(const char *resp, char ip_out[24]) {
    /* Look for: +CNACT: 0,1,"10.x.x.x" */
    const char *p = strstr(resp, "+CNACT: 0,1,\"");
    if (!p) return false;
    p += 13;
    size_t i = 0;
    while (p[i] && p[i] != '"' && i < 23) {
        ip_out[i] = p[i];
        i++;
    }
    ip_out[i] = '\0';
    return i > 0 && strcmp(ip_out, "0.0.0.0") != 0;
}

esp_err_t sim7080g_lte_attach(const char *apn, uint32_t timeout_ms) {
    if (!s_initialized || !apn || apn[0] == '\0') return ESP_ERR_INVALID_ARG;

    char resp[256];
    /* Fast path: already active PDP 0 */
    if (sim7080g_send_at("AT+CNACT?", resp, sizeof(resp), 1500) == ESP_OK &&
        parse_cnact_ip(resp, s_ip_addr)) {
        s_pdp_active = true;
        ESP_LOGI(TAG, "LTE-M PDP already active: IP %s", s_ip_addr);
        return ESP_OK;
    }

    if (sim7080g_send_at("AT+CPIN?", resp, sizeof(resp), 1500) != ESP_OK ||
        strstr(resp, "READY") == NULL) {
        ESP_LOGW(TAG, "LTE-M attach aborted: SIM not ready");
        return ESP_ERR_INVALID_STATE;
    }

    ESP_LOGI(TAG, "Configuring SIM7080G for LTE Cat-M1 (APN='%s')...", apn);
    sim7080g_send_at("AT+CFUN=0", NULL, 0, 5000);
    sim7080g_send_at("AT+CNMP=38", NULL, 0, 2000); /* LTE only */
    sim7080g_send_at("AT+CMNB=1", NULL, 0, 2000);  /* Cat-M1 */

    char cmd[128];
    snprintf(cmd, sizeof(cmd), "AT+CGDCONT=1,\"IP\",\"%s\"", apn);
    sim7080g_send_at(cmd, NULL, 0, 2000);
    snprintf(cmd, sizeof(cmd), "AT+CNCFG=0,1,\"%s\"", apn);
    sim7080g_send_at(cmd, NULL, 0, 2000);
    sim7080g_send_at("AT+CFUN=1", NULL, 0, 5000);

    int64_t deadline = esp_timer_get_time() + ((int64_t)timeout_ms * 1000LL);
    bool registered = false;
    while (esp_timer_get_time() < deadline) {
        if (sim7080g_send_at("AT+CEREG?", resp, sizeof(resp), 1500) == ESP_OK) {
            if (strstr(resp, ",1") != NULL || strstr(resp, ",5") != NULL) {
                registered = true;
                break;
            }
        }
        vTaskDelay(pdMS_TO_TICKS(2000));
    }

    if (!registered) {
        ESP_LOGW(TAG, "LTE-M registration timed out");
        return ESP_ERR_TIMEOUT;
    }

    xEventGroupClearBits(s_ev, EV_PDP_ACTIVE);
    if (sim7080g_send_at("AT+CNACT=0,1", resp, sizeof(resp), 10000) != ESP_OK) {
        ESP_LOGW(TAG, "AT+CNACT=0,1 failed");
        return ESP_FAIL;
    }
    xEventGroupWaitBits(s_ev, EV_PDP_ACTIVE, pdTRUE, pdFALSE, pdMS_TO_TICKS(8000));

    if (sim7080g_send_at("AT+CNACT?", resp, sizeof(resp), 2000) == ESP_OK &&
        parse_cnact_ip(resp, s_ip_addr)) {
        s_pdp_active = true;
        ESP_LOGI(TAG, "LTE-M attached! IP=%s", s_ip_addr);
        return ESP_OK;
    }

    return ESP_FAIL;
}

esp_err_t sim7080g_lte_reset_pdp(void) {
    if (!s_initialized) return ESP_ERR_INVALID_STATE;
    ESP_LOGW(TAG, "Resetting SIM7080G MQTT & PDP context 0...");
    s_mqtt_connected = false;
    s_pdp_active = false;
    s_ip_addr[0] = '\0';
    sim7080g_send_at("AT+SMDISC", NULL, 0, 3000);
    sim7080g_send_at("AT+CNACT=0,0", NULL, 0, 5000);
    return ESP_OK;
}

static esp_err_t ensure_isrg_root_ca_installed(void) {
    const size_t pem_len = strlen(ISRG_ROOT_X1_PEM);
    char resp[128];

    /* Check if isrgx1.pem is already stored in modem flash with exact size */
    if (sim7080g_send_at("AT+CFSINIT", NULL, 0, 2000) != ESP_OK) {
        sim7080g_send_at("AT+CFSTERM", NULL, 0, 1000);
        if (sim7080g_send_at("AT+CFSINIT", NULL, 0, 2000) != ESP_OK) return ESP_FAIL;
    }

    bool need_write = true;
    if (sim7080g_send_at("AT+CFSGFIS=3,\"isrgx1.pem\"", resp, sizeof(resp), 2000) == ESP_OK) {
        int existing = 0;
        const char *p = strstr(resp, "+CFSGFIS:");
        if (p && sscanf(p + 9, " %d", &existing) == 1 && (size_t)existing == pem_len) {
            need_write = false;
            ESP_LOGI(TAG, "ISRG Root X1 CA already in modem flash (%d bytes)", existing);
        }
    }

    if (need_write) {
        ESP_LOGI(TAG, "Uploading ISRG Root X1 CA (%u bytes) to SIM7080G flash...", (unsigned)pem_len);
        if (xSemaphoreTake(s_at_lock, pdMS_TO_TICKS(10000)) != pdTRUE) {
            sim7080g_send_at("AT+CFSTERM", NULL, 0, 1000);
            return ESP_ERR_TIMEOUT;
        }
        char cmd[80];
        snprintf(cmd, sizeof(cmd), "AT+CFSWFILE=3,\"isrgx1.pem\",0,%u,5000", (unsigned)pem_len);
        xEventGroupClearBits(s_ev, EV_AT_OK | EV_AT_ERR | EV_DOWNLOAD);
        uart_write_bytes(MODEM_UART_NUM, cmd, strlen(cmd));
        uart_write_bytes(MODEM_UART_NUM, "\r\n", 2);

        EventBits_t b = xEventGroupWaitBits(s_ev, EV_DOWNLOAD | EV_AT_ERR,
                                            pdTRUE, pdFALSE, pdMS_TO_TICKS(4000));
        esp_err_t werr = ESP_FAIL;
        if (b & EV_DOWNLOAD) {
            uart_write_bytes(MODEM_UART_NUM, ISRG_ROOT_X1_PEM, pem_len);
            EventBits_t done = xEventGroupWaitBits(s_ev, EV_AT_OK | EV_AT_ERR,
                                                   pdTRUE, pdFALSE, pdMS_TO_TICKS(6000));
            werr = (done & EV_AT_OK) ? ESP_OK : ESP_FAIL;
        }
        xSemaphoreGive(s_at_lock);
        if (werr != ESP_OK) {
            ESP_LOGE(TAG, "Failed uploading ISRG Root X1 CA to modem");
            sim7080g_send_at("AT+CFSTERM", NULL, 0, 1000);
            return werr;
        }
    }

    sim7080g_send_at("AT+CFSTERM", NULL, 0, 2000);

    /* Convert CA into SSL storage */
    if (sim7080g_send_at("AT+CSSLCFG=\"CONVERT\",2,\"isrgx1.pem\"", resp, sizeof(resp), 5000) != ESP_OK) {
        ESP_LOGE(TAG, "AT+CSSLCFG CONVERT failed: %s", resp);
        return ESP_FAIL;
    }
    return ESP_OK;
}

esp_err_t sim7080g_mqtt_connect(const char *host, int port, bool use_tls,
                                const char *client_id, const char *username, const char *password,
                                int keepalive_sec, const char *lwt_topic, const char *lwt_msg,
                                sim7080g_mqtt_msg_cb_t on_msg, sim7080g_mqtt_disc_cb_t on_disc) {
    if (!s_initialized || !host || port <= 0) return ESP_ERR_INVALID_ARG;

    s_mqtt_msg_cb = on_msg;
    s_mqtt_disc_cb = on_disc;

    /* Clean any stale MQTT session first */
    sim7080g_send_at("AT+SMDISC", NULL, 0, 3000);
    s_mqtt_connected = false;

    char cmd[320];
    char resp[256];

    if (use_tls) {
        ESP_ERROR_CHECK_WITHOUT_ABORT(ensure_isrg_root_ca_installed());
        /* Note: SIM7080G AT+SMSSL=<index> maps 1..6 to CSSLCFG context (index - 1),
         * so AT+SMSSL=1 uses SSL context 0! */
        sim7080g_send_at("AT+CSSLCFG=\"SSLVERSION\",0,3", NULL, 0, 2000);     /* TLS 1.2 */
        sim7080g_send_at("AT+CSSLCFG=\"IGNORERTCTIME\",0,1", NULL, 0, 2000);  /* Safe before NITZ sync */
        snprintf(cmd, sizeof(cmd), "AT+CSSLCFG=\"SNI\",0,\"%s\"", host);
        sim7080g_send_at(cmd, NULL, 0, 2000);
        sim7080g_send_at("AT+CSSLCFG=\"CTXINDEX\",0", NULL, 0, 2000);
        if (sim7080g_send_at("AT+SMSSL=1,\"isrgx1.pem\",\"\"", resp, sizeof(resp), 3000) != ESP_OK) {
            ESP_LOGE(TAG, "AT+SMSSL failed: %s", resp);
            return ESP_FAIL;
        }
    } else {
        sim7080g_send_at("AT+SMSSL=0,\"\",\"\"", NULL, 0, 2000);
    }

    snprintf(cmd, sizeof(cmd), "AT+SMCONF=\"URL\",\"%s\",%d", host, port);
    if (sim7080g_send_at(cmd, resp, sizeof(resp), 2000) != ESP_OK) return ESP_FAIL;

    snprintf(cmd, sizeof(cmd), "AT+SMCONF=\"CLIENTID\",\"%s\"", client_id ? client_id : "bca_lte");
    sim7080g_send_at(cmd, NULL, 0, 2000);

    snprintf(cmd, sizeof(cmd), "AT+SMCONF=\"KEEPTIME\",%d", keepalive_sec > 0 ? keepalive_sec : 180);
    sim7080g_send_at(cmd, NULL, 0, 2000);

    sim7080g_send_at("AT+SMCONF=\"CLEANSS\",1", NULL, 0, 2000);
    sim7080g_send_at("AT+SMCONF=\"QOS\",1", NULL, 0, 2000);
    sim7080g_send_at("AT+SMCONF=\"RETAIN\",1", NULL, 0, 2000);

    if (lwt_topic && lwt_msg) {
        snprintf(cmd, sizeof(cmd), "AT+SMCONF=\"TOPIC\",\"%s\"", lwt_topic);
        sim7080g_send_at(cmd, NULL, 0, 2000);
        snprintf(cmd, sizeof(cmd), "AT+SMCONF=\"MESSAGE\",\"%s\"", lwt_msg);
        sim7080g_send_at(cmd, NULL, 0, 2000);
    }

    if (username && username[0]) {
        snprintf(cmd, sizeof(cmd), "AT+SMCONF=\"USERNAME\",\"%s\"", username);
        sim7080g_send_at(cmd, NULL, 0, 2000);
    }
    if (password && password[0]) {
        snprintf(cmd, sizeof(cmd), "AT+SMCONF=\"PASSWORD\",\"%s\"", password);
        sim7080g_send_at(cmd, NULL, 0, 2000);
    }

    ESP_LOGI(TAG, "Connecting native SIM7080G %s to %s:%d (keepalive=%ds)...",
             use_tls ? "MQTTS" : "MQTT", host, port, keepalive_sec);
    esp_err_t err = sim7080g_send_at("AT+SMCONN", resp, sizeof(resp), 45000);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "AT+SMCONN failed (%s): %s", esp_err_to_name(err), resp);
        if (err == ESP_ERR_TIMEOUT && !sim7080g_is_alive()) {
            ESP_LOGW(TAG, "Modem unresponsive after SMCONN timeout; power-cycling SIM7080G...");
            sim7080g_power_off();
            vTaskDelay(pdMS_TO_TICKS(2000));
            sim7080g_power_on();
        }
        return err;
    }

    s_mqtt_connected = true;
    ESP_LOGI(TAG, "=== SIM7080G LTE-M MQTTS CONNECTED! ===");
    return ESP_OK;
}

esp_err_t sim7080g_mqtt_subscribe(const char *topic, int qos) {
    if (!s_mqtt_connected || !topic) return ESP_ERR_INVALID_STATE;
    char cmd[192];
    snprintf(cmd, sizeof(cmd), "AT+SMSUB=\"%s\",%d", topic, qos);
    return sim7080g_send_at(cmd, NULL, 0, 5000);
}

esp_err_t sim7080g_mqtt_publish(const char *topic, const char *payload, int qos, bool retain) {
    if (!s_mqtt_connected || !topic || !payload) return ESP_ERR_INVALID_STATE;
    size_t plen = strlen(payload);

    if (xSemaphoreTake(s_at_lock, pdMS_TO_TICKS(10000)) != pdTRUE) {
        return ESP_ERR_TIMEOUT;
    }

    char cmd[192];
    snprintf(cmd, sizeof(cmd), "AT+SMPUB=\"%s\",%u,%d,%d",
             topic, (unsigned)plen, qos, retain ? 1 : 0);

    xEventGroupClearBits(s_ev, EV_AT_OK | EV_AT_ERR | EV_PROMPT);
    uart_write_bytes(MODEM_UART_NUM, cmd, strlen(cmd));
    uart_write_bytes(MODEM_UART_NUM, "\r\n", 2);

    EventBits_t b = xEventGroupWaitBits(s_ev, EV_PROMPT | EV_AT_OK | EV_AT_ERR,
                                        pdTRUE, pdFALSE, pdMS_TO_TICKS(4000));
    esp_err_t res = ESP_ERR_TIMEOUT;
    if ((b & EV_AT_OK) && plen == 0) {
        res = ESP_OK;
    } else if (b & EV_PROMPT) {
        if (plen > 0) {
            uart_write_bytes(MODEM_UART_NUM, payload, plen);
        }
        EventBits_t done = xEventGroupWaitBits(s_ev, EV_AT_OK | EV_AT_ERR,
                                               pdTRUE, pdFALSE, pdMS_TO_TICKS(10000));
        if (done & EV_AT_OK) res = ESP_OK;
        else if (done & EV_AT_ERR) res = ESP_FAIL;
    } else if (b & EV_AT_ERR) {
        res = ESP_FAIL;
    }

    xSemaphoreGive(s_at_lock);

    if (res != ESP_OK) {
        ESP_LOGW(TAG, "AT+SMPUB failed (%s) — verifying modem MQTT state...", esp_err_to_name(res));
        sim7080g_mqtt_verify_connected();
    }
    return res;
}

esp_err_t sim7080g_mqtt_disconnect(void) {
    s_mqtt_connected = false;
    return sim7080g_send_at("AT+SMDISC", NULL, 0, 3000);
}

bool sim7080g_mqtt_is_connected(void) {
    return s_mqtt_connected;
}

bool sim7080g_mqtt_verify_connected(void) {
    if (!s_initialized || !s_mqtt_connected) return false;

    /* Purely local UART query (0 cellular bytes) to catch silent TCP/NAT drops */
    char resp[128] = {0};
    esp_err_t err = sim7080g_send_at("AT+SMSTATE?", resp, sizeof(resp), 2000);
    bool alive = (err == ESP_OK &&
                  (strstr(resp, "+SMSTATE: 1") != NULL || strstr(resp, "+SMSTATE: 2") != NULL));
    if (!alive) {
        ESP_LOGW(TAG, "Modem MQTT healthcheck FAILED (err=%s, resp='%s') — marking disconnected",
                 esp_err_to_name(err), resp);
        bool was = s_mqtt_connected;
        s_mqtt_connected = false;
        if (was && s_mqtt_disc_cb) {
            s_mqtt_disc_cb();
        }
        return false;
    }
    return true;
}
