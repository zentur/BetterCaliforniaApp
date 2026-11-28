#include "sim7080g.h"
#include "board_pins.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "driver/gpio.h"
#include "driver/uart.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"

static const char *TAG = "sim7080g";

static SemaphoreHandle_t s_uart_lock = NULL;
static bool s_initialized = false;
static bool s_gnss_on = false;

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
            char line[128];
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

esp_err_t sim7080g_init(void) {
    if (s_initialized) {
        return ESP_OK;
    }

    s_uart_lock = xSemaphoreCreateMutex();
    if (!s_uart_lock) {
        return ESP_ERR_NO_MEM;
    }

    /* Configure PWRKEY and DTR as outputs, RI as input */
    gpio_config_t out_cfg = {
        .pin_bit_mask = (1ULL << MODEM_PWRKEY_PIN) | (1ULL << MODEM_DTR_PIN),
        .mode = GPIO_MODE_OUTPUT,
        .pull_up_en = GPIO_PULLUP_DISABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type = GPIO_INTR_DISABLE,
    };
    ESP_ERROR_CHECK(gpio_config(&out_cfg));
    gpio_set_level(MODEM_PWRKEY_PIN, 0);
    gpio_set_level(MODEM_DTR_PIN, 0); /* Keep modem awake on UART */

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
    ESP_ERROR_CHECK(uart_driver_install(MODEM_UART_NUM, 2048, 1024, 0, NULL, 0));
    ESP_ERROR_CHECK(uart_param_config(MODEM_UART_NUM, &uart_cfg));
    ESP_ERROR_CHECK(uart_set_pin(MODEM_UART_NUM, MODEM_TX_PIN, MODEM_RX_PIN,
                                 UART_PIN_NO_CHANGE, UART_PIN_NO_CHANGE));

    s_initialized = true;
    ESP_LOGI(TAG, "UART1 ready (TX=%d, RX=%d, PWRKEY=%d, DTR=%d, RI=%d)",
             MODEM_TX_PIN, MODEM_RX_PIN, MODEM_PWRKEY_PIN, MODEM_DTR_PIN, MODEM_RING_PIN);
    return ESP_OK;
}

esp_err_t sim7080g_send_at(const char *cmd, char *resp_buf, size_t resp_size, uint32_t timeout_ms) {
    if (!s_initialized || !cmd) {
        return ESP_ERR_INVALID_STATE;
    }

    if (xSemaphoreTake(s_uart_lock, pdMS_TO_TICKS(timeout_ms + 500)) != pdTRUE) {
        return ESP_ERR_TIMEOUT;
    }

    uart_flush_input(MODEM_UART_NUM);

    uart_write_bytes(MODEM_UART_NUM, cmd, strlen(cmd));
    uart_write_bytes(MODEM_UART_NUM, "\r\n", 2);

    size_t pos = 0;
    if (resp_buf && resp_size > 0) {
        resp_buf[0] = '\0';
    }

    char local_buf[512];
    char *buf = (resp_buf && resp_size > 0) ? resp_buf : local_buf;
    size_t cap = (resp_buf && resp_size > 0) ? resp_size : sizeof(local_buf);
    buf[0] = '\0';

    int64_t deadline = esp_timer_get_time() + ((int64_t)timeout_ms * 1000LL);
    esp_err_t result = ESP_ERR_TIMEOUT;

    while (esp_timer_get_time() < deadline) {
        uint8_t chunk[64];
        int n = uart_read_bytes(MODEM_UART_NUM, chunk, sizeof(chunk) - 1, pdMS_TO_TICKS(50));
        if (n > 0) {
            size_t space = (pos < cap - 1) ? (cap - 1 - pos) : 0;
            size_t copy = ((size_t)n < space) ? (size_t)n : space;
            if (copy > 0) {
                memcpy(buf + pos, chunk, copy);
                pos += copy;
                buf[pos] = '\0';
            }
            if (strstr(buf, "\r\nOK\r\n") != NULL || strcmp(buf, "OK\r\n") == 0) {
                result = ESP_OK;
                break;
            }
            if (strstr(buf, "\r\nERROR\r\n") != NULL || strstr(buf, "+CME ERROR:") != NULL) {
                result = ESP_FAIL;
                break;
            }
        }
    }

    xSemaphoreGive(s_uart_lock);
    return result;
}

bool sim7080g_is_alive(void) {
    char resp[64];
    return sim7080g_send_at("AT", resp, sizeof(resp), 400) == ESP_OK;
}

esp_err_t sim7080g_power_on(void) {
    if (!s_initialized) {
        ESP_ERROR_CHECK(sim7080g_init());
    }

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
    if (!s_initialized) {
        return ESP_ERR_INVALID_STATE;
    }

    ESP_LOGI(TAG, "Powering off SIM7080G...");
    if (sim7080g_send_at("AT+CPOWD=1", NULL, 0, 2000) == ESP_OK) {
        s_gnss_on = false;
        return ESP_OK;
    }

    gpio_set_level(MODEM_PWRKEY_PIN, 1);
    vTaskDelay(pdMS_TO_TICKS(MODEM_POWEROFF_PULSE_MS));
    gpio_set_level(MODEM_PWRKEY_PIN, 0);
    s_gnss_on = false;
    return ESP_OK;
}

esp_err_t sim7080g_query_info(sim7080g_info_t *info) {
    if (!info) return ESP_ERR_INVALID_ARG;
    memset(info, 0, sizeof(*info));
    info->rssi_csq = 99;
    info->batt_pct = -1;
    info->batt_mv = -1;
    info->gnss_on = s_gnss_on;

    if (!sim7080g_is_alive()) {
        return ESP_ERR_TIMEOUT;
    }
    info->responsive = true;

    char resp[256];

    if (sim7080g_send_at("AT+CGMM", resp, sizeof(resp), 1000) == ESP_OK) {
        extract_first_data_line(resp, "AT+CGMM", info->model, sizeof(info->model));
    } else if (sim7080g_send_at("ATI", resp, sizeof(resp), 1000) == ESP_OK) {
        extract_first_data_line(resp, "ATI", info->model, sizeof(info->model));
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
            if (sscanf(p + 5, " %d,%d", &rssi, &ber) >= 1) {
                info->rssi_csq = rssi;
            }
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
    char resp[128];

    /* Enable/disable active GPS antenna power on SIM7080G GPIO 5 */
    snprintf(cmd, sizeof(cmd), "AT+SGPIO=0,%d,1,%d",
             MODEM_GPS_ENABLE_GPIO, enable ? MODEM_GPS_ENABLE_LEVEL : 0);
    sim7080g_send_at(cmd, resp, sizeof(resp), 1000);

    snprintf(cmd, sizeof(cmd), "AT+CGNSPWR=%d", enable ? 1 : 0);
    esp_err_t err = sim7080g_send_at(cmd, resp, sizeof(resp), 2000);
    if (err == ESP_OK) {
        s_gnss_on = enable;
    }
    return err;
}

esp_err_t sim7080g_read_gnss(char *buf, size_t buf_size) {
    char resp[256];
    esp_err_t err = sim7080g_send_at("AT+CGNSINF", resp, sizeof(resp), 1500);
    if (err != ESP_OK) return err;
    extract_first_data_line(resp, "AT+CGNSINF", buf, buf_size);
    return ESP_OK;
}
