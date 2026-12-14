/*
 * ble_camper.c — NimBLE client for VW California T7 ("VWCAMPER")
 *
 * Uses the MIT-licensed C99 protocol codec & control planner from ckeller42/open-california
 * (firmware/components/cali_protocol/). Key hardware invariants preserved:
 *  - Minimal GATT server enabled (ble_svc_gap_init + ble_svc_gatt_init) so NimBLE answers
 *    the unit's ATT Exchange MTU Request (otherwise the unit drops links after 30 s).
 *  - SMP IO capabilities set BEFORE host sync: KEYBOARD_ONLY + MITM + SC + Bonding.
 *  - Reconnect cooldown >= 7 s after any disconnect (unit cuts connects < 6 s after hang-up).
 *  - 1003 liveness heartbeat (+1 4-byte BE counter every 600 ms, 3 s arm delay before writes).
 *  - All control writes go through cali_ctl_plan_ctx() + cali_ctl_write_ok() allow-list
 *    (roof 1401 is never writable).
 *  - Water-latch guard holds last good fresh-water reading when unit reports <= 1 L.
 */

#include "ble_camper.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "cali_control.h"
#include "codec.h"
#include "codec_chars.h"
#include "control_consts.h"

#include "esp_coexist.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/event_groups.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "nvs.h"

#include "host/ble_hs.h"
#include "host/ble_store.h"
#include "host/ble_uuid.h"
#include "nimble/nimble_port.h"
#include "nimble/nimble_port_freertos.h"
#include "services/gap/ble_svc_gap.h"
#include "services/gatt/ble_svc_gatt.h"

extern void ble_store_config_init(void);

static const char *TAG = "ble_camper";

#define MAX_CHRS               36
#define RECONNECT_COOLDOWN_MS  7000
#define SESSION_IDLE_MS        20000
#define WATER_LATCH_MAX_L      1

/* Event bits for worker synchronization */
#define EV_SYNCED              (1 << 0)
#define EV_SCAN_DONE           (1 << 1)
#define EV_CONNECTED           (1 << 2)
#define EV_CONNECT_FAIL        (1 << 3)
#define EV_ENC_DONE            (1 << 4)
#define EV_OP_DONE             (1 << 5)
#define EV_DISCONNECTED        (1 << 6)
#define EV_WORK_WAKE           (1 << 7)

typedef struct {
    uint16_t short_id;
    uint16_t def_handle;
    uint16_t val_handle;
    uint16_t end_handle;
    uint16_t cccd_handle;
    uint8_t props;
} gatt_chr_t;

typedef struct {
    bool valid;
    uint8_t len;
    uint8_t data[CODEC_FRAME_MAX];
} raw_frame_t;

/* Pending command submitted by MQTT / CLI */
typedef struct {
    bool pending;
    char fn[24];
    char what[24];
    char value[CALI_CTL_VALUE_MAX];
    bool ok;
    bool applied;
    char reason[128];
    SemaphoreHandle_t done_sem;
} pending_cmd_t;

static SemaphoreHandle_t s_lock = NULL;
static EventGroupHandle_t s_ev = NULL;
static ble_camper_update_cb_t s_update_cb = NULL;

static uint8_t s_own_addr_type = BLE_OWN_ADDR_PUBLIC;
static uint8_t s_uuid_base[16];

static uint16_t s_conn_handle = BLE_HS_CONN_HANDLE_NONE;
static int64_t s_last_disconnect_ms = -RECONNECT_COOLDOWN_MS;
static int64_t s_armed_since_ms = 0;
static int64_t s_last_activity_ms = 0;
static int64_t s_next_hb_ms = 0;
static uint32_t s_hb_counter = CODEC_HEARTBEAT_START;
static bool s_hb_active = false;

/* Discovery & operation scratch */
static gatt_chr_t s_chrs[MAX_CHRS];
static int s_nchrs = 0;
static bool s_cache_valid = false;
static ble_addr_t s_cache_peer;
static gatt_chr_t s_cache[MAX_CHRS];
static int s_ncache = 0;

static volatile int s_op_status = 0;
static volatile int s_enc_status = 0;
static uint8_t s_read_buf[64];
static volatile size_t s_read_len = 0;
static volatile uint16_t s_found_cccd = 0;

/* Scan state */
static bool s_scan_found = false;
static ble_addr_t s_scan_addr;

/* Worker requests */
static volatile bool s_req_pair = false;
static volatile bool s_req_poll = false;
static volatile bool s_req_forget = false;
static pending_cmd_t s_cmd = {0};

/* Decoded raw frames indexed by CODEC_CHARS order */
static raw_frame_t s_raw[CODEC_NCHARS];
static ble_camper_snapshot_t s_snap;

static int64_t now_ms(void) {
    return esp_timer_get_time() / 1000LL;
}

static void notify_update(void) {
    if (s_update_cb) {
        s_update_cb();
    }
}

static void format_addr(const ble_addr_t *a, char out[18]) {
    snprintf(out, 18, "%02X:%02X:%02X:%02X:%02X:%02X",
             a->val[5], a->val[4], a->val[3], a->val[2], a->val[1], a->val[0]);
}

static int uuid_le_from_str(const char *s, uint8_t le[16]) {
    uint8_t be[16] = {0};
    int n = 0;
    for (const char *p = s; *p && n < 32; p++) {
        int v;
        if (*p == '-') continue;
        if (*p >= '0' && *p <= '9') v = *p - '0';
        else if (*p >= 'a' && *p <= 'f') v = *p - 'a' + 10;
        else if (*p >= 'A' && *p <= 'F') v = *p - 'A' + 10;
        else return -1;
        if (n % 2 == 0) be[n / 2] = (uint8_t)(v << 4);
        else be[n / 2] |= (uint8_t)v;
        n++;
    }
    if (n != 32) return -1;
    for (int i = 0; i < 16; i++) le[i] = be[15 - i];
    return 0;
}

static int short_of_uuid(const ble_uuid_any_t *u) {
    if (u->u.type != BLE_UUID_TYPE_128) return -1;
    for (int i = 0; i < 16; i++) {
        if (i != 12 && i != 13 && u->u128.value[i] != s_uuid_base[i]) return -1;
    }
    return (u->u128.value[13] << 8) | u->u128.value[12];
}

static gatt_chr_t *find_chr_short(uint16_t short_id) {
    for (int i = 0; i < s_nchrs; i++) {
        if (s_chrs[i].short_id == short_id) return &s_chrs[i];
    }
    return NULL;
}

static gatt_chr_t *find_chr_val(uint16_t val_handle) {
    for (int i = 0; i < s_nchrs; i++) {
        if (s_chrs[i].val_handle == val_handle) return &s_chrs[i];
    }
    return NULL;
}

static int func_index_for_char(uint16_t state_short) {
    for (int i = 0; i < CODEC_NCHARS; i++) {
        if (CODEC_CHARS[i].state_short == state_short) return i;
    }
    return -1;
}

static int func_index_for_name(const char *fn) {
    for (int i = 0; i < CODEC_NCHARS; i++) {
        if (strcmp(CODEC_CHARS[i].function, fn) == 0) return i;
    }
    return -1;
}

static int32_t to_signed(uint32_t v, int width) {
    uint32_t sign = 1u << (width - 1);
    return (v >= sign) ? (int32_t)(v - (1u << width)) : (int32_t)v;
}

/* Reader callback passed into open-california's cali_ctl_plan_ctx() */
static int state_field_get(void *ctx, const char *fn, const char *field, uint32_t *out) {
    (void)ctx;
    int idx = func_index_for_name(fn);
    if (idx < 0 || !s_raw[idx].valid) return 0;
    const codec_func_t *f = codec_func_by_name(fn);
    if (!f) return 0;

    codec_kv_t kvs[CODEC_KV_MAX];
    int n = codec_decode(f, s_raw[idx].data, s_raw[idx].len, kvs);
    for (int i = 0; i < n; i++) {
        if (strcmp(kvs[i].name, field) == 0) {
            *out = kvs[i].value;
            return 1;
        }
    }
    return 0;
}

static bool kv_get(const codec_kv_t *kvs, int n, const char *name, uint32_t *out) {
    for (int i = 0; i < n; i++) {
        if (strcmp(kvs[i].name, name) == 0) {
            *out = kvs[i].value;
            return true;
        }
    }
    return false;
}

static const char *airheater_error_name(uint32_t code) {
    switch (code) {
        case 0: return "";
        case 1: return "low_battery";
        case 2: return "low_fuel";
        case 3: return "system_error";
        case 4: return "heating_time_exceeded";
        case 5: return "not_possible";
        case 6: return "engine_running";
        case 7: return "aux_heater_active";
        default: return "unknown";
    }
}

static const char *src_state_name(uint32_t v) {
    switch (v) {
        case 0: return "inactive";
        case 1: return "active";
        case 2: return "standby";
        case 6: return "init";
        default: return "error";
    }
}

/* Decode raw frame for state_short and update snapshot (must hold s_lock) */
static void ingest_frame_locked(uint16_t state_short, const uint8_t *data, size_t len) {
    int idx = func_index_for_char(state_short);
    if (idx < 0 || !data || len == 0 || len > CODEC_FRAME_MAX) return;

    s_raw[idx].valid = true;
    s_raw[idx].len = (uint8_t)len;
    memcpy(s_raw[idx].data, data, len);

    const char *fn = CODEC_CHARS[idx].function;
    const codec_func_t *f = codec_func_by_name(fn);
    if (!f) return;

    codec_kv_t kvs[CODEC_KV_MAX];
    int n = codec_decode(f, data, len, kvs);
    uint32_t v = 0;

    if (state_short == 0x1702) {
        /* Air heater */
        s_snap.has_airheater = true;
        s_snap.heater_installed = kv_get(kvs, n, "Installed", &v) && v != 0;
        bool normal = kv_get(kvs, n, "NormalOperation", &v) && v != 0;
        bool perm = kv_get(kvs, n, "PermanentOperation", &v) && v != 0;
        s_snap.heater_normal = normal;
        s_snap.heater_permanent = perm;
        s_snap.heater_running = normal || perm;
        if (kv_get(kvs, n, "HeatingLevel", &v)) s_snap.heater_level = (int)v;
        if (kv_get(kvs, n, "RunningTime", &v)) s_snap.heater_runtime_min = (int)v;
        if (kv_get(kvs, n, "RunningTimeinAction", &v)) s_snap.heater_remaining_min = (int)v;
        if (kv_get(kvs, n, "OperationModeAirHeater", &v)) s_snap.heater_timer_armed = (v == 3);
        if (kv_get(kvs, n, "ErrorCode", &v)) {
            s_snap.heater_error_code = (int)v;
            snprintf(s_snap.heater_error, sizeof(s_snap.heater_error), "%s", airheater_error_name(v));
        }
    } else if (state_short == 0x1602) {
        /* Energy */
        s_snap.has_energy = true;
        if (kv_get(kvs, n, "UTwoBattBemAfs", &v)) s_snap.batt2_v = (float)v * 0.1f;
        if (kv_get(kvs, n, "ITwoBattBemAfs", &v)) s_snap.batt2_current_a = (float)to_signed(v, 16) * 0.1f;
        if (kv_get(kvs, n, "SocTwoBattAfs", &v)) {
            s_snap.soc2_level = (int)v;
            s_snap.soc2_pct = (v <= 10) ? (int)(v * 10) : -1;
        }
        bool pv_inst = kv_get(kvs, n, "PvInstalled", &v) && v != 0;
        bool shore_inst = kv_get(kvs, n, "LadInstalled", &v) && v != 0;
        s_snap.solar_power_w = (pv_inst && kv_get(kvs, n, "PPvAfs", &v)) ? (int)(v * 10) : 0;
        s_snap.shore_power_w = (shore_inst && kv_get(kvs, n, "PLandAfs", &v)) ? (int)(v * 10) : 0;
        if (kv_get(kvs, n, "StateLandAfs", &v)) {
            snprintf(s_snap.shore_state, sizeof(s_snap.shore_state), "%s", src_state_name(v));
        }
    } else if (state_short == 0x1302) {
        /* Water with <= 1 L latch guard */
        uint32_t f_unit = 1, f_lvl = 0, f_vol = 0;
        uint32_t w_unit = 1, w_lvl = 0, w_vol = 0;
        s_snap.has_water = true;
        if (kv_get(kvs, n, "FreshWaterLevel", &f_lvl) && kv_get(kvs, n, "FreshWaterVolume", &f_vol)) {
            kv_get(kvs, n, "FreshWaterUnit", &f_unit);
            int liters = f_unit ? (int)f_lvl : (int)((f_vol * f_lvl) / 100u);
            int pct = f_unit ? (f_vol ? (int)((f_lvl * 100u) / f_vol) : -1) : (int)f_lvl;
            if (liters <= WATER_LATCH_MAX_L && s_snap.fresh_l > WATER_LATCH_MAX_L) {
                s_snap.fresh_latched = true; /* Hold last plausible reading */
            } else {
                s_snap.fresh_l = liters;
                s_snap.fresh_pct = pct;
                s_snap.fresh_latched = false;
            }
        }
        if (kv_get(kvs, n, "WasteWaterLevel", &w_lvl) && kv_get(kvs, n, "WasteWaterVolume", &w_vol)) {
            kv_get(kvs, n, "WasteWaterUnit", &w_unit);
            s_snap.waste_pct = w_unit ? (w_vol ? (int)((w_lvl * 100u) / w_vol) : -1) : (int)w_lvl;
        }
    } else if (state_short == 0x1102) {
        /* Cooler */
        s_snap.has_cooler = true;
        s_snap.cooler_installed = kv_get(kvs, n, "Installed", &v) && v != 0;
        s_snap.cooler_on = kv_get(kvs, n, "State", &v) && v == 1;
        if (kv_get(kvs, n, "Level", &v)) s_snap.cooler_level = (int)v;
    } else if (state_short == 0x1202) {
        /* Camping mode */
        s_snap.has_camping = true;
        bool master = kv_get(kvs, n, "State", &v) && v != 0;
        s_snap.camping_master_on = master;
        s_snap.camping_usb_powered = master && kv_get(kvs, n, "UsbCharger", &v) && v != 0;
    } else if (state_short == 0x1004) {
        /* Vehicle */
        s_snap.has_vehicle = true;
        if (kv_get(kvs, n, "Ignition", &v)) s_snap.ignition_on = (v != 0);
    }
}

static void refresh_bond_state_locked(void) {
    ble_addr_t peers[4];
    int count = 0;
    if (ble_store_util_bonded_peers(peers, &count, 4) == 0 && count > 0) {
        s_snap.paired = true;
        format_addr(&peers[0], s_snap.peer_addr);
    } else {
        s_snap.paired = false;
        s_snap.peer_addr[0] = '\0';
    }
}

static bool get_first_bond(ble_addr_t *out) {
    ble_addr_t peers[4];
    int count = 0;
    if (ble_store_util_bonded_peers(peers, &count, 4) == 0 && count > 0) {
        *out = peers[0];
        return true;
    }
    return false;
}

/* ---- NimBLE Callbacks ---------------------------------------------------- */

static int on_mtu_cb(uint16_t conn, const struct ble_gatt_error *err, uint16_t mtu, void *arg) {
    (void)conn; (void)arg;
    ESP_LOGI(TAG, "MTU exchange status=%d mtu=%u", err->status, mtu);
    s_op_status = err->status;
    xEventGroupSetBits(s_ev, EV_OP_DONE);
    return 0;
}

static int on_disc_chr_cb(uint16_t conn, const struct ble_gatt_error *err,
                          const struct ble_gatt_chr *chr, void *arg) {
    (void)conn; (void)arg;
    if (err->status == 0 && chr) {
        int sid = short_of_uuid(&chr->uuid);
        if (sid >= 0 && s_nchrs < MAX_CHRS) {
            gatt_chr_t *c = &s_chrs[s_nchrs++];
            c->short_id = (uint16_t)sid;
            c->def_handle = chr->def_handle;
            c->val_handle = chr->val_handle;
            c->end_handle = 0;
            c->cccd_handle = 0;
            c->props = chr->properties;
        }
        return 0;
    }
    s_op_status = (err->status == BLE_HS_EDONE) ? 0 : err->status;
    xEventGroupSetBits(s_ev, EV_OP_DONE);
    return 0;
}

static int on_disc_dsc_cb(uint16_t conn, const struct ble_gatt_error *err,
                          uint16_t chr_val_handle, const struct ble_gatt_dsc *dsc, void *arg) {
    (void)conn; (void)chr_val_handle; (void)arg;
    if (err->status == 0 && dsc) {
        if (dsc->uuid.u.type == BLE_UUID_TYPE_16 && dsc->uuid.u16.value == 0x2902) {
            s_found_cccd = dsc->handle;
        }
        return 0;
    }
    s_op_status = (err->status == BLE_HS_EDONE) ? 0 : err->status;
    xEventGroupSetBits(s_ev, EV_OP_DONE);
    return 0;
}

static int on_read_cb(uint16_t conn, const struct ble_gatt_error *err,
                      struct ble_gatt_attr *attr, void *arg) {
    (void)conn; (void)arg;
    s_op_status = err->status;
    s_read_len = 0;
    if (err->status == 0 && attr && attr->om) {
        uint16_t len = OS_MBUF_PKTLEN(attr->om);
        if (len > sizeof(s_read_buf)) len = sizeof(s_read_buf);
        os_mbuf_copydata(attr->om, 0, len, s_read_buf);
        s_read_len = len;
    }
    xEventGroupSetBits(s_ev, EV_OP_DONE);
    return 0;
}

static int on_write_cb(uint16_t conn, const struct ble_gatt_error *err,
                       struct ble_gatt_attr *attr, void *arg) {
    (void)conn; (void)attr; (void)arg;
    s_op_status = err->status;
    xEventGroupSetBits(s_ev, EV_OP_DONE);
    return 0;
}

static int gap_event_cb(struct ble_gap_event *ev, void *arg) {
    (void)arg;
    switch (ev->type) {
        case BLE_GAP_EVENT_DISC: {
            struct ble_hs_adv_fields fields;
            if (ble_hs_adv_parse_fields(&fields, ev->disc.data, ev->disc.length_data) == 0 &&
                fields.name != NULL && fields.name_len == strlen(CODEC_DEVICE_NAME) &&
                memcmp(fields.name, CODEC_DEVICE_NAME, fields.name_len) == 0) {
                char addr_s[18];
                format_addr(&ev->disc.addr, addr_s);
                ESP_LOGI(TAG, "Found %s at %s (RSSI %d)", CODEC_DEVICE_NAME, addr_s, ev->disc.rssi);
                s_scan_addr = ev->disc.addr;
                s_scan_found = true;
                ble_gap_disc_cancel();
                xEventGroupSetBits(s_ev, EV_SCAN_DONE);
            }
            return 0;
        }
        case BLE_GAP_EVENT_DISC_COMPLETE:
            xEventGroupSetBits(s_ev, EV_SCAN_DONE);
            return 0;

        case BLE_GAP_EVENT_CONNECT:
            if (ev->connect.status == 0) {
                s_conn_handle = ev->connect.conn_handle;
                ESP_LOGI(TAG, "BLE connected (handle=%u)", s_conn_handle);
                xEventGroupSetBits(s_ev, EV_CONNECTED);
            } else {
                ESP_LOGW(TAG, "BLE connect failed (status=%d)", ev->connect.status);
                s_conn_handle = BLE_HS_CONN_HANDLE_NONE;
                s_last_disconnect_ms = now_ms();
                xEventGroupSetBits(s_ev, EV_CONNECT_FAIL);
            }
            return 0;

        case BLE_GAP_EVENT_DISCONNECT:
            ESP_LOGI(TAG, "BLE disconnected (reason=%d)", ev->disconnect.reason);
            s_conn_handle = BLE_HS_CONN_HANDLE_NONE;
            s_hb_active = false;
            s_last_disconnect_ms = now_ms();
            if (xSemaphoreTake(s_lock, pdMS_TO_TICKS(100)) == pdTRUE) {
                s_snap.connected = false;
                s_snap.armed = false;
                s_snap.awaiting_passkey = false;
                xSemaphoreGive(s_lock);
            }
            xEventGroupSetBits(s_ev, EV_DISCONNECTED | EV_OP_DONE | EV_ENC_DONE);
            notify_update();
            return 0;

        case BLE_GAP_EVENT_PASSKEY_ACTION:
            if (ev->passkey.params.action == BLE_SM_IOACT_INPUT) {
                ESP_LOGW(TAG, ">>> PASSKEY REQUIRED! Enter 6-digit code from T7 display via 'ble passkey <CODE>' or MQTT <<<");
                if (xSemaphoreTake(s_lock, pdMS_TO_TICKS(100)) == pdTRUE) {
                    s_snap.awaiting_passkey = true;
                    snprintf(s_snap.ble_status, sizeof(s_snap.ble_status), "awaiting_passkey");
                    xSemaphoreGive(s_lock);
                }
                notify_update();
            }
            return 0;

        case BLE_GAP_EVENT_ENC_CHANGE:
            ESP_LOGI(TAG, "BLE encryption change (status=%d)", ev->enc_change.status);
            s_enc_status = ev->enc_change.status;
            if (xSemaphoreTake(s_lock, pdMS_TO_TICKS(100)) == pdTRUE) {
                s_snap.awaiting_passkey = false;
                if (ev->enc_change.status == 0) {
                    refresh_bond_state_locked();
                }
                xSemaphoreGive(s_lock);
            }
            xEventGroupSetBits(s_ev, EV_ENC_DONE);
            notify_update();
            return 0;

        case BLE_GAP_EVENT_NOTIFY_RX: {
            gatt_chr_t *c = find_chr_val(ev->notify_rx.attr_handle);
            if (c && ev->notify_rx.om) {
                uint8_t buf[CODEC_FRAME_MAX];
                uint16_t len = OS_MBUF_PKTLEN(ev->notify_rx.om);
                if (len > 0 && len <= sizeof(buf)) {
                    os_mbuf_copydata(ev->notify_rx.om, 0, len, buf);
                    if (xSemaphoreTake(s_lock, pdMS_TO_TICKS(100)) == pdTRUE) {
                        ingest_frame_locked(c->short_id, buf, len);
                        xSemaphoreGive(s_lock);
                    }
                    notify_update();
                }
            }
            return 0;
        }

        case BLE_GAP_EVENT_REPEAT_PAIRING: {
            struct ble_gap_conn_desc desc;
            if (ble_gap_conn_find(ev->repeat_pairing.conn_handle, &desc) == 0) {
                ble_store_util_delete_peer(&desc.peer_id_addr);
            }
            return BLE_GAP_REPEAT_PAIRING_RETRY;
        }

        default:
            return 0;
    }
}

static void on_nimble_sync(void) {
    if (ble_hs_id_infer_auto(0, &s_own_addr_type) != 0) {
        s_own_addr_type = BLE_OWN_ADDR_PUBLIC;
    }
    if (xSemaphoreTake(s_lock, pdMS_TO_TICKS(200)) == pdTRUE) {
        refresh_bond_state_locked();
        snprintf(s_snap.ble_status, sizeof(s_snap.ble_status),
                 s_snap.paired ? "ready" : "unpaired");
        xSemaphoreGive(s_lock);
    }
    ESP_LOGI(TAG, "NimBLE synced (paired=%d, peer=%s)", s_snap.paired, s_snap.peer_addr);
    xEventGroupSetBits(s_ev, EV_SYNCED);
    notify_update();
}

static void on_nimble_reset(int reason) {
    ESP_LOGW(TAG, "NimBLE reset (reason=%d)", reason);
}

static void nimble_host_task(void *param) {
    (void)param;
    nimble_port_run();
    nimble_port_freertos_deinit();
}

/* ---- Synchronous GATT helpers (called only from ble_worker_task) --------- */

static int wait_op(uint32_t timeout_ms) {
    EventBits_t b = xEventGroupWaitBits(s_ev, EV_OP_DONE | EV_DISCONNECTED,
                                        pdTRUE, pdFALSE, pdMS_TO_TICKS(timeout_ms));
    if (b & EV_DISCONNECTED) return BLE_HS_ENOTCONN;
    if (!(b & EV_OP_DONE)) return BLE_HS_ETIMEOUT;
    return s_op_status;
}

static int gatt_discover(void) {
    if (s_conn_handle == BLE_HS_CONN_HANDLE_NONE) return BLE_HS_ENOTCONN;

    /* Exchange MTU first */
    xEventGroupClearBits(s_ev, EV_OP_DONE);
    if (ble_gattc_exchange_mtu(s_conn_handle, on_mtu_cb, NULL) == 0) {
        wait_op(5000);
    }

    /* Check RAM GATT handle cache for same bonded peer */
    struct ble_gap_conn_desc desc;
    if (s_cache_valid && ble_gap_conn_find(s_conn_handle, &desc) == 0 &&
        ble_addr_cmp(&desc.peer_id_addr, &s_cache_peer) == 0) {
        memcpy(s_chrs, s_cache, sizeof(s_chrs));
        s_nchrs = s_ncache;
        ESP_LOGI(TAG, "Using cached GATT table (%d chars)", s_nchrs);
        return 0;
    }

    s_nchrs = 0;
    xEventGroupClearBits(s_ev, EV_OP_DONE);
    int rc = ble_gattc_disc_all_chrs(s_conn_handle, 1, 0xFFFF, on_disc_chr_cb, NULL);
    if (rc != 0) return rc;
    rc = wait_op(10000);
    if (rc != 0) return rc;

    /* Compute end handles from consecutive declarations */
    for (int i = 0; i < s_nchrs; i++) {
        uint16_t end = 0xFFFF;
        for (int j = 0; j < s_nchrs; j++) {
            if (s_chrs[j].def_handle > s_chrs[i].val_handle && s_chrs[j].def_handle - 1 < end) {
                end = s_chrs[j].def_handle - 1;
            }
        }
        s_chrs[i].end_handle = end;
    }

    if (s_nchrs > 0 && ble_gap_conn_find(s_conn_handle, &desc) == 0) {
        memcpy(s_cache, s_chrs, sizeof(s_chrs));
        s_ncache = s_nchrs;
        s_cache_peer = desc.peer_id_addr;
        s_cache_valid = true;
    }

    ESP_LOGI(TAG, "Discovered %d VW California GATT characteristics", s_nchrs);
    return 0;
}

static int gatt_read_short(uint16_t short_id, bool ingest) {
    gatt_chr_t *c = find_chr_short(short_id);
    if (!c) return BLE_HS_ENOENT;

    xEventGroupClearBits(s_ev, EV_OP_DONE);
    int rc = ble_gattc_read(s_conn_handle, c->val_handle, on_read_cb, NULL);
    if (rc != 0) return rc;
    rc = wait_op(5000);
    if (rc == 0 && ingest && s_read_len > 0) {
        if (xSemaphoreTake(s_lock, pdMS_TO_TICKS(100)) == pdTRUE) {
            ingest_frame_locked(short_id, s_read_buf, s_read_len);
            xSemaphoreGive(s_lock);
        }
    }
    return rc;
}

static int gatt_subscribe_short(uint16_t short_id) {
    gatt_chr_t *c = find_chr_short(short_id);
    if (!c) return BLE_HS_ENOENT;
    if (!(c->props & (BLE_GATT_CHR_PROP_NOTIFY | BLE_GATT_CHR_PROP_INDICATE))) {
        return 0;
    }

    if (c->cccd_handle == 0 && c->val_handle < c->end_handle) {
        s_found_cccd = 0;
        xEventGroupClearBits(s_ev, EV_OP_DONE);
        int rc = ble_gattc_disc_all_dscs(s_conn_handle, c->val_handle, c->end_handle, on_disc_dsc_cb, NULL);
        if (rc == 0 && wait_op(4000) == 0 && s_found_cccd != 0) {
            c->cccd_handle = s_found_cccd;
            /* Persist CCCD in RAM cache too */
            for (int i = 0; i < s_ncache; i++) {
                if (s_cache[i].short_id == short_id) s_cache[i].cccd_handle = s_found_cccd;
            }
        }
    }
    if (c->cccd_handle == 0) return BLE_HS_ENOENT;

    uint8_t val[2] = {0x01, 0x00}; /* Notifications ON */
    xEventGroupClearBits(s_ev, EV_OP_DONE);
    int rc = ble_gattc_write_flat(s_conn_handle, c->cccd_handle, val, sizeof(val), on_write_cb, NULL);
    if (rc != 0) return rc;
    return wait_op(4000);
}

static int gatt_write_heartbeat(void) {
    gatt_chr_t *c = find_chr_short(CODEC_CHAR_HEARTBEAT);
    if (!c || s_conn_handle == BLE_HS_CONN_HANDLE_NONE) return BLE_HS_ENOENT;

    uint32_t cnt = s_hb_counter++;
    uint8_t be[4] = {
        (uint8_t)(cnt >> 24),
        (uint8_t)(cnt >> 16),
        (uint8_t)(cnt >> 8),
        (uint8_t)(cnt & 0xff),
    };
    xEventGroupClearBits(s_ev, EV_OP_DONE);
    int rc = ble_gattc_write_flat(s_conn_handle, c->val_handle, be, sizeof(be), on_write_cb, NULL);
    if (rc != 0) return rc;
    return wait_op(3000);
}

static int gatt_write_control(uint16_t short_id, const uint8_t *data, size_t len) {
    if (!cali_ctl_write_ok(short_id, len)) {
        ESP_LOGE(TAG, "Write %04x/%u blocked by allow-list!", short_id, (unsigned)len);
        return BLE_HS_EINVAL;
    }
    gatt_chr_t *c = find_chr_short(short_id);
    if (!c) return BLE_HS_ENOENT;

    xEventGroupClearBits(s_ev, EV_OP_DONE);
    int rc = ble_gattc_write_flat(s_conn_handle, c->val_handle, data, (uint16_t)len, on_write_cb, NULL);
    if (rc != 0) return rc;
    return wait_op(4000);
}

static void disconnect_clean(void) {
    if (s_conn_handle != BLE_HS_CONN_HANDLE_NONE) {
        uint16_t h = s_conn_handle;
        xEventGroupClearBits(s_ev, EV_DISCONNECTED);
        if (ble_gap_terminate(h, BLE_ERR_REM_USER_CONN_TERM) == 0) {
            xEventGroupWaitBits(s_ev, EV_DISCONNECTED, pdTRUE, pdFALSE, pdMS_TO_TICKS(3000));
        }
        s_conn_handle = BLE_HS_CONN_HANDLE_NONE;
        s_hb_active = false;
        s_last_disconnect_ms = now_ms();
    }
    esp_coex_preference_set(ESP_COEX_PREFER_BALANCE);
}

static void enforce_cooldown(void) {
    int64_t elapsed = now_ms() - s_last_disconnect_ms;
    if (elapsed < RECONNECT_COOLDOWN_MS) {
        int64_t wait_ms = RECONNECT_COOLDOWN_MS - elapsed;
        ESP_LOGI(TAG, "Waiting %lld ms T7 reconnect cooldown...", wait_ms);
        vTaskDelay(pdMS_TO_TICKS((uint32_t)wait_ms));
    }
}

/* Connect to bonded T7, re-encrypt, discover, handshake, subscribe, read key states */
static esp_err_t ensure_connected_and_read(bool need_arm, bool quiet_retry) {
    if (s_conn_handle != BLE_HS_CONN_HANDLE_NONE && s_hb_active) {
        s_last_activity_ms = now_ms();
        return ESP_OK;
    }

    ble_addr_t peer;
    if (!get_first_bond(&peer)) {
        return ESP_ERR_INVALID_STATE;
    }

    /* Prioritize BLE over 2.4 GHz WiFi during connect/poll so weak home WiFi never starves T7 keep-alive */
    esp_coex_preference_set(ESP_COEX_PREFER_BT);

    int max_attempts = quiet_retry ? 1 : 2;
    for (int attempt = 0; attempt < max_attempts; attempt++) {
        enforce_cooldown();

        if (!quiet_retry) {
            if (xSemaphoreTake(s_lock, pdMS_TO_TICKS(100)) == pdTRUE) {
                snprintf(s_snap.ble_status, sizeof(s_snap.ble_status), "connecting");
                xSemaphoreGive(s_lock);
            }
        }

        xEventGroupClearBits(s_ev, EV_CONNECTED | EV_CONNECT_FAIL | EV_DISCONNECTED);
        int rc = ble_gap_connect(s_own_addr_type, &peer, 15000, NULL, gap_event_cb, NULL);
        if (rc != 0) {
            ESP_LOGW(TAG, "ble_gap_connect failed rc=%d", rc);
            esp_coex_preference_set(ESP_COEX_PREFER_BALANCE);
            return ESP_FAIL;
        }

        EventBits_t b = xEventGroupWaitBits(s_ev, EV_CONNECTED | EV_CONNECT_FAIL,
                                            pdTRUE, pdFALSE, pdMS_TO_TICKS(16000));
        if (!(b & EV_CONNECTED)) {
            if (attempt + 1 < max_attempts) {
                ESP_LOGW(TAG, "BLE connect attempt 1 timed out — retrying once with BT coex priority...");
                vTaskDelay(pdMS_TO_TICKS(1500));
                continue;
            }
            esp_coex_preference_set(ESP_COEX_PREFER_BALANCE);
            if (!quiet_retry) {
                if (xSemaphoreTake(s_lock, pdMS_TO_TICKS(100)) == pdTRUE) {
                    snprintf(s_snap.ble_status, sizeof(s_snap.ble_status), "unit_unreachable");
                    xSemaphoreGive(s_lock);
                }
                notify_update();
            }
            return ESP_ERR_TIMEOUT;
        }

        /* Re-encrypt using stored LTK (retry once on transient T7 CU drop) */
        xEventGroupClearBits(s_ev, EV_ENC_DONE);
        rc = ble_gap_security_initiate(s_conn_handle);
        if (rc != 0) {
            disconnect_clean();
            if (attempt + 1 < max_attempts) {
                ESP_LOGW(TAG, "Security initiate failed (rc=%d), retrying once after cooldown...", rc);
                continue;
            }
            return ESP_FAIL;
        }
        b = xEventGroupWaitBits(s_ev, EV_ENC_DONE | EV_DISCONNECTED,
                                pdTRUE, pdFALSE, pdMS_TO_TICKS(10000));
        if (!(b & EV_ENC_DONE) || s_enc_status != 0) {
            ESP_LOGW(TAG, "Re-encryption failed (status=%d, attempt=%d)", s_enc_status, attempt + 1);
            disconnect_clean();
            if (attempt + 1 < max_attempts) {
                continue;
            }
            if (xSemaphoreTake(s_lock, pdMS_TO_TICKS(100)) == pdTRUE) {
                snprintf(s_snap.ble_status, sizeof(s_snap.ble_status), "enc_failed");
                xSemaphoreGive(s_lock);
            }
            notify_update();
            return ESP_FAIL;
        }
        break;
    }

    if (gatt_discover() != 0) {
        disconnect_clean();
        return ESP_FAIL;
    }

    /* Handshake: read 1001 + 1004, subscribe to all present state chars */
    gatt_read_short(CODEC_CHAR_VERSION, true);
    gatt_read_short(CODEC_CHAR_AUTH, true);

    static const uint16_t SUB_CHARS[] = {
        0x1004, 0x1102, 0x1202, 0x1302, 0x1402, 0x1502,
        0x1602, 0x1702, 0x1802, 0x1902, 0x2002, 0x2102
    };
    for (size_t i = 0; i < sizeof(SUB_CHARS) / sizeof(SUB_CHARS[0]); i++) {
        if (s_conn_handle == BLE_HS_CONN_HANDLE_NONE) return ESP_FAIL;
        gatt_subscribe_short(SUB_CHARS[i]);
    }

    /* Start 1003 heartbeat immediately */
    s_hb_counter = CODEC_HEARTBEAT_START;
    s_hb_active = true;
    s_armed_since_ms = now_ms();
    gatt_write_heartbeat();
    s_next_hb_ms = now_ms() + CODEC_HEARTBEAT_PERIOD_MS;

    /* Read core telemetry chars (airheater, energy, campingmode) */
    static const uint16_t READ_CHARS[] = {0x1702, 0x1602, 0x1202};
    for (size_t i = 0; i < sizeof(READ_CHARS) / sizeof(READ_CHARS[0]); i++) {
        if (s_conn_handle == BLE_HS_CONN_HANDLE_NONE) return ESP_FAIL;
        gatt_read_short(READ_CHARS[i], true);
        if (now_ms() >= s_next_hb_ms) {
            gatt_write_heartbeat();
            s_next_hb_ms = now_ms() + CODEC_HEARTBEAT_PERIOD_MS;
        }
    }

    /* Wait until 3 s arm delay has elapsed if caller needs to send a control write */
    if (need_arm) {
        while (s_conn_handle != BLE_HS_CONN_HANDLE_NONE &&
               (now_ms() - s_armed_since_ms) < CODEC_ARM_DELAY_MS) {
            if (now_ms() >= s_next_hb_ms) {
                gatt_write_heartbeat();
                s_next_hb_ms = now_ms() + CODEC_HEARTBEAT_PERIOD_MS;
            }
            vTaskDelay(pdMS_TO_TICKS(100));
        }
    }

    if (s_conn_handle == BLE_HS_CONN_HANDLE_NONE) {
        return ESP_FAIL;
    }

    int8_t rssi = 0;
    ble_gap_conn_rssi(s_conn_handle, &rssi);

    if (xSemaphoreTake(s_lock, pdMS_TO_TICKS(100)) == pdTRUE) {
        s_snap.connected = true;
        s_snap.armed = (now_ms() - s_armed_since_ms) >= CODEC_ARM_DELAY_MS;
        s_snap.rssi = rssi;
        s_snap.last_poll_uptime_s = esp_timer_get_time() / 1000000LL;
        snprintf(s_snap.ble_status, sizeof(s_snap.ble_status), "connected");
        xSemaphoreGive(s_lock);
    }

    s_last_activity_ms = now_ms();
    notify_update();
    return ESP_OK;
}

static void run_pairing_flow(void) {
    disconnect_clean();
    s_cache_valid = false;
    s_scan_found = false;

    if (xSemaphoreTake(s_lock, pdMS_TO_TICKS(100)) == pdTRUE) {
        s_snap.pairing_active = true;
        s_snap.awaiting_passkey = false;
        snprintf(s_snap.ble_status, sizeof(s_snap.ble_status), "scanning");
        xSemaphoreGive(s_lock);
    }
    notify_update();

    struct ble_gap_disc_params dp = {0};
    dp.passive = 0;
    dp.filter_duplicates = 1;

    xEventGroupClearBits(s_ev, EV_SCAN_DONE);
    int rc = ble_gap_disc(s_own_addr_type, 15000, &dp, gap_event_cb, NULL);
    if (rc != 0) {
        ESP_LOGE(TAG, "Scan start failed rc=%d", rc);
        goto fail;
    }
    xEventGroupWaitBits(s_ev, EV_SCAN_DONE, pdTRUE, pdFALSE, pdMS_TO_TICKS(16000));
    if (!s_scan_found) {
        ESP_LOGW(TAG, "%s not found during 15 s scan", CODEC_DEVICE_NAME);
        if (xSemaphoreTake(s_lock, pdMS_TO_TICKS(100)) == pdTRUE) {
            snprintf(s_snap.ble_status, sizeof(s_snap.ble_status), "not_found");
            xSemaphoreGive(s_lock);
        }
        goto fail;
    }

    xEventGroupClearBits(s_ev, EV_CONNECTED | EV_CONNECT_FAIL);
    rc = ble_gap_connect(s_own_addr_type, &s_scan_addr, 10000, NULL, gap_event_cb, NULL);
    if (rc != 0) goto fail;

    EventBits_t b = xEventGroupWaitBits(s_ev, EV_CONNECTED | EV_CONNECT_FAIL,
                                        pdTRUE, pdFALSE, pdMS_TO_TICKS(11000));
    if (!(b & EV_CONNECTED)) goto fail;

    /* Initiate SMP passkey pairing (up to 60 s for user to type the 6-digit passkey) */
    xEventGroupClearBits(s_ev, EV_ENC_DONE | EV_DISCONNECTED);
    rc = ble_gap_security_initiate(s_conn_handle);
    if (rc != 0) goto fail;

    b = xEventGroupWaitBits(s_ev, EV_ENC_DONE | EV_DISCONNECTED,
                            pdTRUE, pdFALSE, pdMS_TO_TICKS(60000));
    if (!(b & EV_ENC_DONE) || s_enc_status != 0) {
        ESP_LOGW(TAG, "Pairing failed or timed out (enc_status=%d)", s_enc_status);
        goto fail;
    }

    /* Verify bond by reading authenticated char 1004 */
    if (gatt_discover() == 0 && gatt_read_short(CODEC_CHAR_AUTH, true) == 0) {
        ESP_LOGI(TAG, "=== PAIRING VERIFIED & BOND SAVED TO NVS! ===");
        if (xSemaphoreTake(s_lock, pdMS_TO_TICKS(100)) == pdTRUE) {
            s_snap.pairing_active = false;
            s_snap.awaiting_passkey = false;
            refresh_bond_state_locked();
            snprintf(s_snap.ble_status, sizeof(s_snap.ble_status), "paired");
            xSemaphoreGive(s_lock);
        }
        s_req_poll = true; /* Follow up with a full telemetry read */
        disconnect_clean();
        notify_update();
        return;
    }

fail:
    disconnect_clean();
    if (xSemaphoreTake(s_lock, pdMS_TO_TICKS(100)) == pdTRUE) {
        s_snap.pairing_active = false;
        s_snap.awaiting_passkey = false;
        refresh_bond_state_locked();
        xSemaphoreGive(s_lock);
    }
    notify_update();
}

static void execute_pending_command(void) {
    char fn[24], what[24], value[CALI_CTL_VALUE_MAX];
    if (xSemaphoreTake(s_lock, pdMS_TO_TICKS(200)) != pdTRUE) return;
    snprintf(fn, sizeof(fn), "%s", s_cmd.fn);
    snprintf(what, sizeof(what), "%s", s_cmd.what);
    snprintf(value, sizeof(value), "%s", s_cmd.value);
    xSemaphoreGive(s_lock);

    bool ok = false;
    bool applied = false;
    char reason[128] = "unknown";

    if (!s_snap.paired) {
        snprintf(reason, sizeof(reason), "ble_not_paired");
        goto finish;
    }

    if (ensure_connected_and_read(true, false) != ESP_OK) {
        snprintf(reason, sizeof(reason), "unit_unreachable");
        goto finish;
    }

    cali_ctl_plan_t plan;
    memset(&plan, 0, sizeof(plan));
    if (xSemaphoreTake(s_lock, pdMS_TO_TICKS(200)) == pdTRUE) {
        cali_ctl_plan_ctx(fn, what, value, -1, state_field_get, NULL, &plan);
        xSemaphoreGive(s_lock);
    }

    if (plan.rc != CALI_CTL_OK) {
        snprintf(reason, sizeof(reason), "%s",
                 plan.reason ? plan.reason :
                 (plan.rc == CALI_CTL_BAD_VALUE ? "bad_value" : "refused"));
        goto finish;
    }

    /* Send planned frames one-by-one under live 1003 heartbeat */
    for (size_t i = 0; i < plan.n; i++) {
        if (plan.f[i].delay_ms > 0) {
            vTaskDelay(pdMS_TO_TICKS(plan.f[i].delay_ms));
        }
        if (now_ms() >= s_next_hb_ms) {
            gatt_write_heartbeat();
            s_next_hb_ms = now_ms() + CODEC_HEARTBEAT_PERIOD_MS;
        }
        int rc = gatt_write_control(plan.f[i].chr, plan.f[i].data, plan.f[i].len);
        if (rc != 0) {
            snprintf(reason, sizeof(reason), "write_failed_%d", rc);
            goto finish;
        }
    }

    /* Give the unit 1.5 s to actuate and push/update its state characteristic */
    for (int step = 0; step < 3; step++) {
        vTaskDelay(pdMS_TO_TICKS(500));
        if (s_conn_handle == BLE_HS_CONN_HANDLE_NONE) break;
        if (now_ms() >= s_next_hb_ms) {
            gatt_write_heartbeat();
            s_next_hb_ms = now_ms() + CODEC_HEARTBEAT_PERIOD_MS;
        }
    }

    /* Re-read the target function's state char */
    int fidx = func_index_for_name(fn);
    if (fidx >= 0 && s_conn_handle != BLE_HS_CONN_HANDLE_NONE) {
        gatt_read_short(CODEC_CHARS[fidx].state_short, true);
    }

    ok = true;
    applied = true;
    snprintf(reason, sizeof(reason), "ok");
    s_last_activity_ms = now_ms();

finish:
    if (xSemaphoreTake(s_lock, pdMS_TO_TICKS(200)) == pdTRUE) {
        s_cmd.ok = ok;
        s_cmd.applied = applied;
        snprintf(s_cmd.reason, sizeof(s_cmd.reason), "%s", reason);
        s_cmd.pending = false;
        xSemaphoreGive(s_lock);
    }
    notify_update();
    if (s_cmd.done_sem) {
        xSemaphoreGive(s_cmd.done_sem);
    }
}

static void ble_worker_task(void *arg) {
    (void)arg;
    xEventGroupWaitBits(s_ev, EV_SYNCED, pdFALSE, pdTRUE, portMAX_DELAY);

    int64_t next_poll_ms = now_ms() + 5000; /* Initial poll 5 s after boot if paired */

    while (1) {
        if (s_req_forget) {
            s_req_forget = false;
            disconnect_clean();
            s_cache_valid = false;
            ble_addr_t peers[4];
            int count = 0;
            if (ble_store_util_bonded_peers(peers, &count, 4) == 0) {
                for (int i = 0; i < count; i++) {
                    ble_store_util_delete_peer(&peers[i]);
                }
            }
            if (xSemaphoreTake(s_lock, pdMS_TO_TICKS(100)) == pdTRUE) {
                refresh_bond_state_locked();
                snprintf(s_snap.ble_status, sizeof(s_snap.ble_status), "unpaired");
                xSemaphoreGive(s_lock);
            }
            ESP_LOGI(TAG, "Cleared all BLE bonds");
            notify_update();
        }

        if (s_req_pair) {
            s_req_pair = false;
            run_pairing_flow();
        }

        if (s_cmd.pending) {
            execute_pending_command();
        }

        int poll_min = s_snap.poll_interval_min;
        bool due_periodic = (poll_min > 0 && s_snap.paired && now_ms() >= next_poll_ms);
        if (s_req_poll || due_periodic) {
            bool manual_poll = s_req_poll;
            s_req_poll = false;
            esp_err_t poll_err = ESP_OK;
            if (s_snap.paired) {
                bool was_unreachable = (strcmp(s_snap.ble_status, "unit_unreachable") == 0);
                bool quiet_retry = (!manual_poll && was_unreachable);
                ESP_LOGI(TAG, "Running BLE status poll (keep-alive=%d min, quiet_retry=%d)...",
                         poll_min, quiet_retry ? 1 : 0);
                poll_err = ensure_connected_and_read(false, quiet_retry);
                if (poll_err == ESP_OK) {
                    /* Short poll disconnects right away if no command came in */
                    if (!s_cmd.pending) {
                        disconnect_clean();
                    }
                }
            }
            if (poll_min > 0) {
                /* Fast 3-min recovery probe when T7 was unreachable/busy (0 extra MQTT bytes)
                 * so we catch the CU right after parking before its deep-sleep timer expires. */
                int next_min = poll_min;
                if (poll_err != ESP_OK && next_min > 3) {
                    next_min = 3;
                }
                next_poll_ms = now_ms() + ((int64_t)next_min * 60000LL);
            }
        }

        /* Maintain 1003 heartbeat while short armed session is open; release after idle */
        if (s_conn_handle != BLE_HS_CONN_HANDLE_NONE && s_hb_active) {
            if (now_ms() - s_last_activity_ms >= SESSION_IDLE_MS) {
                ESP_LOGI(TAG, "Releasing idle BLE session");
                disconnect_clean();
            } else if (now_ms() >= s_next_hb_ms) {
                gatt_write_heartbeat();
                s_next_hb_ms = now_ms() + CODEC_HEARTBEAT_PERIOD_MS;
            }
        }

        xEventGroupWaitBits(s_ev, EV_WORK_WAKE, pdTRUE, pdFALSE, pdMS_TO_TICKS(250));
    }
}

/* ---- Public API ---------------------------------------------------------- */

static int load_poll_min_nvs(void) {
    nvs_handle_t h;
    int32_t val = CONFIG_BCA_BLE_POLL_INTERVAL_MIN;
    if (nvs_open("bca_ble", NVS_READONLY, &h) == ESP_OK) {
        nvs_get_i32(h, "poll_min", &val);
        nvs_close(h);
    }
    if (val < 0) val = 0;
    if (val > 120) val = 120;
    return (int)val;
}

static void save_poll_min_nvs(int val) {
    nvs_handle_t h;
    if (nvs_open("bca_ble", NVS_READWRITE, &h) == ESP_OK) {
        nvs_set_i32(h, "poll_min", val);
        nvs_commit(h);
        nvs_close(h);
    }
}

esp_err_t ble_camper_init(ble_camper_update_cb_t on_update) {
    s_update_cb = on_update;
    s_lock = xSemaphoreCreateMutex();
    s_ev = xEventGroupCreate();
    s_cmd.done_sem = xSemaphoreCreateBinary();
    if (!s_lock || !s_ev || !s_cmd.done_sem) return ESP_ERR_NO_MEM;

    memset(&s_snap, 0, sizeof(s_snap));
    s_snap.poll_interval_min = load_poll_min_nvs();
    s_snap.last_poll_uptime_s = -1;
    s_snap.last_poll_age_s = -1;
    s_snap.heater_level = 5;
    s_snap.heater_runtime_min = 30;
    s_snap.soc2_pct = -1;
    s_snap.fresh_pct = -1;
    s_snap.fresh_l = -1;
    s_snap.waste_pct = -1;
    snprintf(s_snap.ble_status, sizeof(s_snap.ble_status), "initializing");

    char base_str[40];
    snprintf(base_str, sizeof(base_str), CODEC_UUID_FMT, 0);
    uuid_le_from_str(base_str, s_uuid_base);

    ESP_ERROR_CHECK(nimble_port_init());

    /* Critical: minimal GATT server so NimBLE answers the T7's ATT Exchange MTU Request */
    ble_svc_gap_init();
    ble_svc_gatt_init();
    ble_svc_gap_device_name_set("BetterCalifornia");

    ble_hs_cfg.sync_cb = on_nimble_sync;
    ble_hs_cfg.reset_cb = on_nimble_reset;
    ble_hs_cfg.sm_io_cap = BLE_SM_IO_CAP_KEYBOARD_ONLY;
    ble_hs_cfg.sm_mitm = 1;
    ble_hs_cfg.sm_bonding = 1;
    ble_hs_cfg.sm_sc = 1;
    ble_hs_cfg.sm_our_key_dist = BLE_SM_PAIR_KEY_DIST_ENC | BLE_SM_PAIR_KEY_DIST_ID;
    ble_hs_cfg.sm_their_key_dist = BLE_SM_PAIR_KEY_DIST_ENC | BLE_SM_PAIR_KEY_DIST_ID;
    ble_hs_cfg.store_status_cb = ble_store_util_status_rr;

    ble_store_config_init();
    nimble_port_freertos_init(nimble_host_task);

    xTaskCreate(ble_worker_task, "ble_worker", 6144, NULL, 5, NULL);
    return ESP_OK;
}

void ble_camper_get_snapshot(ble_camper_snapshot_t *out) {
    if (!out) return;
    if (xSemaphoreTake(s_lock, pdMS_TO_TICKS(200)) == pdTRUE) {
        *out = s_snap;
        if (out->last_poll_uptime_s >= 0) {
            out->last_poll_age_s = (esp_timer_get_time() / 1000000LL) - out->last_poll_uptime_s;
        } else {
            out->last_poll_age_s = -1;
        }
        xSemaphoreGive(s_lock);
    }
}

esp_err_t ble_camper_start_pairing(void) {
    s_req_pair = true;
    xEventGroupSetBits(s_ev, EV_WORK_WAKE);
    return ESP_OK;
}

esp_err_t ble_camper_submit_passkey(uint32_t passkey) {
    if (s_conn_handle == BLE_HS_CONN_HANDLE_NONE) {
        return ESP_ERR_INVALID_STATE;
    }
    struct ble_sm_io io = {0};
    io.action = BLE_SM_IOACT_INPUT;
    io.passkey = passkey;
    int rc = ble_sm_inject_io(s_conn_handle, &io);
    ESP_LOGI(TAG, "Injected passkey (rc=%d)", rc);
    return rc == 0 ? ESP_OK : ESP_FAIL;
}

esp_err_t ble_camper_forget_bond(void) {
    s_req_forget = true;
    xEventGroupSetBits(s_ev, EV_WORK_WAKE);
    return ESP_OK;
}

esp_err_t ble_camper_request_poll(void) {
    s_req_poll = true;
    xEventGroupSetBits(s_ev, EV_WORK_WAKE);
    return ESP_OK;
}

esp_err_t ble_camper_set_poll_interval_min(int minutes) {
    if (minutes < 0 || minutes > 120) return ESP_ERR_INVALID_ARG;
    if (xSemaphoreTake(s_lock, pdMS_TO_TICKS(100)) == pdTRUE) {
        s_snap.poll_interval_min = minutes;
        xSemaphoreGive(s_lock);
    }
    save_poll_min_nvs(minutes);
    notify_update();
    return ESP_OK;
}

esp_err_t ble_camper_send_command(const char *fn, const char *what, const char *value,
                                  bool *applied_out, char *reason_out, size_t reason_size) {
    if (applied_out) *applied_out = false;
    if (reason_out && reason_size) reason_out[0] = '\0';

    if (xSemaphoreTake(s_lock, pdMS_TO_TICKS(500)) != pdTRUE) {
        if (reason_out) snprintf(reason_out, reason_size, "busy");
        return ESP_ERR_TIMEOUT;
    }
    if (s_cmd.pending) {
        xSemaphoreGive(s_lock);
        if (reason_out) snprintf(reason_out, reason_size, "busy");
        return ESP_ERR_INVALID_STATE;
    }

    snprintf(s_cmd.fn, sizeof(s_cmd.fn), "%s", fn ? fn : "");
    snprintf(s_cmd.what, sizeof(s_cmd.what), "%s", what ? what : "");
    snprintf(s_cmd.value, sizeof(s_cmd.value), "%s", value ? value : "");
    s_cmd.ok = false;
    s_cmd.applied = false;
    s_cmd.reason[0] = '\0';
    xSemaphoreTake(s_cmd.done_sem, 0); /* drain stale signal */
    s_cmd.pending = true;
    xSemaphoreGive(s_lock);

    xEventGroupSetBits(s_ev, EV_WORK_WAKE);

    if (xSemaphoreTake(s_cmd.done_sem, pdMS_TO_TICKS(25000)) != pdTRUE) {
        if (reason_out) snprintf(reason_out, reason_size, "timeout");
        return ESP_ERR_TIMEOUT;
    }

    bool ok = false;
    if (xSemaphoreTake(s_lock, pdMS_TO_TICKS(200)) == pdTRUE) {
        ok = s_cmd.ok;
        if (applied_out) *applied_out = s_cmd.applied;
        if (reason_out && reason_size) snprintf(reason_out, reason_size, "%s", s_cmd.reason);
        xSemaphoreGive(s_lock);
    }
    return ok ? ESP_OK : ESP_FAIL;
}
