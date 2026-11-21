/*
 * Fuchey — blelink.c
 * "Fuchey Link" BLE GATT service (Bluedroid). See blelink.h.
 *
 * Threading: Bluedroid callbacks run on the BTC task. They only copy
 * bytes / flags; complete lines are handed to blelink_task through a
 * small queue, and the line handler (UsbProtocol) runs there.
 */
#include "blelink.h"

#include "esp_bt.h"
#include "esp_bt_defs.h"
#include "esp_bt_main.h"
#include "esp_gap_ble_api.h"
#include "esp_gatt_common_api.h"
#include "esp_gatt_defs.h"
#include "esp_gatts_api.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_mac.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/task.h"
#include "nvs.h"
#include "nvs_flash.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define TAG "BleLink"

#define BLELINK_APP_ID        0x46   // 'F'
#define BLELINK_LOCAL_MTU     247
#define BLELINK_ATTR_MAX      512
#define BLELINK_QUEUE_DEPTH   4
#define BLELINK_TASK_STACK    8192
#define BLELINK_TASK_PRIO     4
#define BLELINK_AUTH_TIMEOUT_US (30LL * 1000 * 1000)
#define BLELINK_MEMLOG_US       (30LL * 1000 * 1000)
#define BLELINK_NVS_NS        "fuchey_ble"
#define BLELINK_NVS_KEY_ON    "on"

// ─── UUIDs (little-endian byte order, as Bluedroid wants) ──────
// ead1000X-af7a-4bd9-943a-231a21b7facb
#define FUCHEY_UUID(x) { 0xcb, 0xfa, 0xb7, 0x21, 0x1a, 0x23, 0x3a, 0x94, \
                         0xd9, 0x4b, 0x7a, 0xaf, (x), 0x00, 0xd1, 0xea }
static const uint8_t s_svc_uuid[16] = FUCHEY_UUID(0x01);
static const uint8_t s_rx_uuid[16]  = FUCHEY_UUID(0x02);
static const uint8_t s_tx_uuid[16]  = FUCHEY_UUID(0x03);

static const uint16_t s_primary_service_uuid = ESP_GATT_UUID_PRI_SERVICE;
static const uint16_t s_char_decl_uuid       = ESP_GATT_UUID_CHAR_DECLARE;
static const uint16_t s_cccd_uuid            = ESP_GATT_UUID_CHAR_CLIENT_CONFIG;
static const uint8_t  s_prop_write  = ESP_GATT_CHAR_PROP_BIT_WRITE | ESP_GATT_CHAR_PROP_BIT_WRITE_NR;
static const uint8_t  s_prop_notify = ESP_GATT_CHAR_PROP_BIT_NOTIFY;
static uint8_t s_rx_dummy[1];
static uint8_t s_tx_dummy[1];
static uint8_t s_cccd_val[2] = {0x00, 0x00};

enum {
    IDX_SVC,
    IDX_RX_CHAR,
    IDX_RX_VAL,
    IDX_TX_CHAR,
    IDX_TX_VAL,
    IDX_TX_CCC,
    IDX_NB,
};

// Every value needs an encrypted + MITM-authenticated (code-confirmed) link.
static const esp_gatts_attr_db_t s_gatt_db[IDX_NB] = {
    [IDX_SVC] = {{ESP_GATT_AUTO_RSP},
                 {ESP_UUID_LEN_16, (uint8_t *)&s_primary_service_uuid, ESP_GATT_PERM_READ,
                  sizeof(s_svc_uuid), sizeof(s_svc_uuid), (uint8_t *)s_svc_uuid}},
    [IDX_RX_CHAR] = {{ESP_GATT_AUTO_RSP},
                     {ESP_UUID_LEN_16, (uint8_t *)&s_char_decl_uuid, ESP_GATT_PERM_READ,
                      1, 1, (uint8_t *)&s_prop_write}},
    // Responses are sent by us (handles long / prepared writes too).
    [IDX_RX_VAL] = {{ESP_GATT_RSP_BY_APP},
                    {ESP_UUID_LEN_128, (uint8_t *)s_rx_uuid, ESP_GATT_PERM_WRITE_ENC_MITM,
                     BLELINK_ATTR_MAX, 0, s_rx_dummy}},
    [IDX_TX_CHAR] = {{ESP_GATT_AUTO_RSP},
                     {ESP_UUID_LEN_16, (uint8_t *)&s_char_decl_uuid, ESP_GATT_PERM_READ,
                      1, 1, (uint8_t *)&s_prop_notify}},
    [IDX_TX_VAL] = {{ESP_GATT_AUTO_RSP},
                    {ESP_UUID_LEN_128, (uint8_t *)s_tx_uuid, ESP_GATT_PERM_READ_ENC_MITM,
                     BLELINK_ATTR_MAX, 0, s_tx_dummy}},
    [IDX_TX_CCC] = {{ESP_GATT_AUTO_RSP},
                    {ESP_UUID_LEN_16, (uint8_t *)&s_cccd_uuid,
                     ESP_GATT_PERM_READ_ENC_MITM | ESP_GATT_PERM_WRITE_ENC_MITM,
                     sizeof(s_cccd_val), sizeof(s_cccd_val), s_cccd_val}},
};

// ─── Advertising: service UUID in the packet, name in scan response ───
// No wallet data is ever advertised.
static esp_ble_adv_data_t s_adv_data = {
    .set_scan_rsp = false,
    .include_name = false,
    .include_txpower = false,
    .min_interval = 0x0010,   // preferred conn interval 20 ms
    .max_interval = 0x0020,   // 40 ms
    .appearance = 0x00,
    .manufacturer_len = 0,
    .p_manufacturer_data = NULL,
    .service_data_len = 0,
    .p_service_data = NULL,
    .service_uuid_len = sizeof(s_svc_uuid),
    .p_service_uuid = (uint8_t *)s_svc_uuid,
    .flag = (ESP_BLE_ADV_FLAG_GEN_DISC | ESP_BLE_ADV_FLAG_BREDR_NOT_SPT),
};
static esp_ble_adv_data_t s_scan_rsp = {
    .set_scan_rsp = true,
    .include_name = true,
    .include_txpower = false,
    .appearance = 0x00,
    .manufacturer_len = 0,
    .p_manufacturer_data = NULL,
    .service_data_len = 0,
    .p_service_data = NULL,
    .service_uuid_len = 0,
    .p_service_uuid = NULL,
    .flag = 0,
};
static esp_ble_adv_params_t s_adv_params = {
    .adv_int_min = 0x00A0,    // 100 ms (gentle on Wi-Fi coexistence)
    .adv_int_max = 0x00F0,    // 150 ms
    .adv_type = ADV_TYPE_IND,
    .own_addr_type = BLE_ADDR_TYPE_RPA_PUBLIC,   // private (changing) address made by the controller
    .channel_map = ADV_CHNL_ALL,
    .adv_filter_policy = ADV_FILTER_ALLOW_SCAN_ANY_CON_ANY,
};

// ─── State ──────────────────────────────────────────────────
static volatile bool s_started = false;
static volatile bool s_stopping = false;
static bool s_classic_released = false;
static esp_gatt_if_t s_gatts_if = ESP_GATT_IF_NONE;
static uint16_t s_handles[IDX_NB];
static uint8_t s_adv_pending = 0;            // bit0 adv data, bit1 scan rsp

static volatile bool s_connected = false;
static volatile bool s_authed = false;
static volatile bool s_notify_on = false;
static volatile bool s_congested = false;
static uint16_t s_conn_id = 0;
static esp_bd_addr_t s_peer;
static volatile uint16_t s_mtu = 23;
static volatile int64_t s_auth_deadline_us = 0;

static volatile int64_t s_pair_until_us = 0; // pairing window end (0 = closed)
static volatile bool s_pair_pending = false;  // waiting for the user's B1/B2
static volatile bool s_pair_active = false;   // a new pairing is in progress
static esp_bd_addr_t s_pair_bda;
static volatile uint32_t s_pair_passkey = 0;
static volatile int s_pair_result = 0;

// Line reassembly (BTC task only).
static char s_line[BLELINK_MAX_LINE + 1];
static size_t s_line_len = 0;
static bool s_line_overflow = false;
// Prepared (long) write buffer (BTC task only).
static uint8_t s_prep[BLELINK_ATTR_MAX];
static size_t s_prep_len = 0;

static QueueHandle_t s_rx_q = NULL;
static TaskHandle_t s_task = NULL;
static blelink_line_cb_t s_line_cb = NULL;
static char s_name[20] = "";

static int64_t now_us(void) { return esp_timer_get_time(); }

// ─── Name ──────────────────────────────────────────────────
static void make_name(void) {
    if (s_name[0]) return;
    uint8_t mac[6] = {0};
    esp_read_mac(mac, ESP_MAC_BT);
    snprintf(s_name, sizeof(s_name), "Fuchey-%02X%02X", mac[4], mac[5]);
}

void blelink_get_name(char *out, size_t out_len) {
    if (!out || !out_len) return;
    make_name();
    strncpy(out, s_name, out_len - 1);
    out[out_len - 1] = '\0';
}

// ─── Saved on/off ──────────────────────────────────────────
bool blelink_get_enabled(void) {
    nvs_handle_t h;
    uint8_t v = 1;   // default ON: Bluetooth is the app's main link
    if (nvs_open(BLELINK_NVS_NS, NVS_READONLY, &h) == ESP_OK) {
        if (nvs_get_u8(h, BLELINK_NVS_KEY_ON, &v) != ESP_OK) v = 1;
        nvs_close(h);
    }
    return v == 1;
}

void blelink_set_enabled(bool on) {
    nvs_handle_t h;
    if (nvs_open(BLELINK_NVS_NS, NVS_READWRITE, &h) != ESP_OK) {
        ESP_LOGE(TAG, "cannot save Bluetooth setting");
        return;
    }
    nvs_set_u8(h, BLELINK_NVS_KEY_ON, on ? 1 : 0);
    nvs_commit(h);
    nvs_close(h);
}

// ─── Memory / NVS log (P0: is there room for BT + Wi-Fi?) ───
static void log_memory(const char *why) {
    nvs_stats_t st = {0};
    nvs_get_stats(NULL, &st);
    ESP_LOGI(TAG,
             "[mem] %s: internal free %u (largest %u, lowest ever %u), psram free %u, "
             "nvs used %u / %u entries",
             why,
             (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT),
             (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT),
             (unsigned)heap_caps_get_minimum_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT),
             (unsigned)heap_caps_get_free_size(MALLOC_CAP_SPIRAM),
             (unsigned)st.used_entries, (unsigned)st.total_entries);
}

// ─── Connection helpers ────────────────────────────────────
static void reset_link_state(void) {
    s_connected = false;
    s_authed = false;
    s_notify_on = false;
    s_congested = false;
    s_mtu = 23;
    s_auth_deadline_us = 0;
    s_line_len = 0;
    s_line_overflow = false;
    s_prep_len = 0;
}

static void drop_link(const char *why) {
    if (!s_connected) return;
    ESP_LOGW(TAG, "dropping phone link: %s", why);
    esp_ble_gap_disconnect(s_peer);
}

static void start_advertising(void) {
    if (!s_started || s_stopping || s_connected) return;
    esp_ble_gap_start_advertising(&s_adv_params);
}

static void config_adv(void) {
    s_adv_pending = 0x03;
    esp_ble_gap_config_adv_data(&s_adv_data);
    esp_ble_gap_config_adv_data(&s_scan_rsp);
}

// ─── Incoming bytes → lines (BTC task) ─────────────────────
static void push_line(void) {
    if (s_line_len == 0) return;
    s_line[s_line_len] = '\0';
    char *copy = heap_caps_malloc(s_line_len + 1, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!copy) copy = malloc(s_line_len + 1);
    if (!copy) {
        ESP_LOGW(TAG, "no memory for line, dropped");
        return;
    }
    memcpy(copy, s_line, s_line_len + 1);
    if (!s_rx_q || xQueueSend(s_rx_q, &copy, 0) != pdTRUE) {
        ESP_LOGW(TAG, "phone is sending too fast, line dropped");
        free(copy);
    }
}

static void rx_bytes(const uint8_t *data, size_t len) {
    if (!s_authed) return;   // belt and braces: the stack already enforces MITM
    for (size_t i = 0; i < len; ++i) {
        const char c = (char)data[i];
        if (c == '\n') {
            if (!s_line_overflow) push_line();
            s_line_len = 0;
            s_line_overflow = false;
        } else if (c == '\r') {
            continue;
        } else if (s_line_len < BLELINK_MAX_LINE) {
            s_line[s_line_len++] = c;
        } else if (!s_line_overflow) {
            s_line_overflow = true;
            s_line_len = 0;
            drop_link("line too long");
        }
    }
}

// ─── GAP callback ──────────────────────────────────────────
static void gap_cb(esp_gap_ble_cb_event_t event, esp_ble_gap_cb_param_t *param) {
    switch (event) {
    case ESP_GAP_BLE_SET_LOCAL_PRIVACY_COMPLETE_EVT:
        if (param->local_privacy_cmpl.status != ESP_BT_STATUS_SUCCESS) {
            ESP_LOGW(TAG, "private address unavailable, using the fixed one");
            s_adv_params.own_addr_type = BLE_ADDR_TYPE_PUBLIC;
        }
        config_adv();
        break;
    case ESP_GAP_BLE_ADV_DATA_SET_COMPLETE_EVT:
        s_adv_pending &= (uint8_t)~0x01;
        if (!s_adv_pending) start_advertising();
        break;
    case ESP_GAP_BLE_SCAN_RSP_DATA_SET_COMPLETE_EVT:
        s_adv_pending &= (uint8_t)~0x02;
        if (!s_adv_pending) start_advertising();
        break;
    case ESP_GAP_BLE_ADV_START_COMPLETE_EVT:
        if (param->adv_start_cmpl.status != ESP_BT_STATUS_SUCCESS) {
            if (s_adv_params.own_addr_type != BLE_ADDR_TYPE_PUBLIC) {
                // Private address not ready: advertise with the fixed one so
                // the phone can still find Fuchey (pairing is still required).
                ESP_LOGW(TAG, "private address not ready (%d), using the fixed one",
                         param->adv_start_cmpl.status);
                s_adv_params.own_addr_type = BLE_ADDR_TYPE_PUBLIC;
                start_advertising();
            } else {
                ESP_LOGE(TAG, "advertising failed to start (%d)", param->adv_start_cmpl.status);
            }
        } else {
            ESP_LOGI(TAG, "advertising as %s", s_name);
        }
        break;
    case ESP_GAP_BLE_SEC_REQ_EVT:
        // Phone asks for security. Accept: an already-paired phone just
        // re-encrypts; a new pairing still has to pass the NC gate below.
        esp_ble_gap_security_rsp(param->ble_security.ble_req.bd_addr, true);
        break;
    case ESP_GAP_BLE_NC_REQ_EVT: {
        // New pairing: numeric comparison. Only inside the pairing window,
        // and only the user's physical B1 answers it (blelink_pairing_reply).
        const bool window = s_pair_until_us != 0 && now_us() < s_pair_until_us;
        if (!window || s_pair_pending) {
            ESP_LOGW(TAG, "pairing refused: %s", window ? "another request waiting" : "pair mode is off");
            esp_ble_confirm_reply(param->ble_security.key_notif.bd_addr, false);
            break;
        }
        memcpy(s_pair_bda, param->ble_security.key_notif.bd_addr, sizeof(esp_bd_addr_t));
        s_pair_passkey = param->ble_security.key_notif.passkey;
        s_pair_pending = true;
        s_pair_active = true;
        s_auth_deadline_us = now_us() + BLELINK_AUTH_TIMEOUT_US;  // give the user time
        ESP_LOGI(TAG, "pairing request: compare the code on Fuchey's screen");
        break;
    }
    case ESP_GAP_BLE_PASSKEY_REQ_EVT:
        // Fuchey has no keyboard: never accept typed passkeys.
        esp_ble_passkey_reply(param->ble_security.ble_req.bd_addr, false, 0);
        break;
    case ESP_GAP_BLE_AUTH_CMPL_EVT: {
        const bool ok = param->ble_security.auth_cmpl.success;
        const bool was_pairing = s_pair_active;
        s_pair_active = false;
        s_pair_pending = false;
        if (ok) {
            s_authed = true;
            s_auth_deadline_us = 0;
            ESP_LOGI(TAG, "phone authenticated (mode 0x%x)", param->ble_security.auth_cmpl.auth_mode);
            if (was_pairing) {
                s_pair_result = 1;
                s_pair_until_us = 0;   // one phone per pairing window
            }
        } else {
            s_authed = false;
            ESP_LOGW(TAG, "phone authentication failed (reason 0x%x)",
                     param->ble_security.auth_cmpl.fail_reason);
            if (was_pairing) s_pair_result = 2;
            drop_link("not authenticated");
        }
        break;
    }
    default:
        break;
    }
}

// ─── GATT server callback ──────────────────────────────────
static void send_write_rsp(esp_gatt_if_t gatts_if, esp_ble_gatts_cb_param_t *param,
                           esp_gatt_status_t status) {
    if (!param->write.need_rsp) return;
    if (param->write.is_prep) {
        esp_gatt_rsp_t rsp;
        memset(&rsp, 0, sizeof(rsp));
        rsp.attr_value.handle = param->write.handle;
        rsp.attr_value.offset = param->write.offset;
        rsp.attr_value.len = param->write.len;
        rsp.attr_value.auth_req = ESP_GATT_AUTH_REQ_NONE;
        if (param->write.len <= sizeof(rsp.attr_value.value)) {
            memcpy(rsp.attr_value.value, param->write.value, param->write.len);
        }
        esp_ble_gatts_send_response(gatts_if, param->write.conn_id, param->write.trans_id,
                                    status, &rsp);
    } else {
        esp_ble_gatts_send_response(gatts_if, param->write.conn_id, param->write.trans_id,
                                    status, NULL);
    }
}

static void gatts_cb(esp_gatts_cb_event_t event, esp_gatt_if_t gatts_if,
                     esp_ble_gatts_cb_param_t *param) {
    switch (event) {
    case ESP_GATTS_REG_EVT:
        if (param->reg.status != ESP_GATT_OK) {
            ESP_LOGE(TAG, "app register failed (%d)", param->reg.status);
            break;
        }
        s_gatts_if = gatts_if;
        make_name();
        esp_ble_gap_set_device_name(s_name);
        esp_ble_gap_config_local_privacy(true);   // → SET_LOCAL_PRIVACY_COMPLETE → adv
        esp_ble_gatts_create_attr_tab(s_gatt_db, gatts_if, IDX_NB, 0);
        break;
    case ESP_GATTS_CREAT_ATTR_TAB_EVT:
        if (param->add_attr_tab.status != ESP_GATT_OK || param->add_attr_tab.num_handle != IDX_NB) {
            ESP_LOGE(TAG, "service table failed (status %d, %d handles)",
                     param->add_attr_tab.status, param->add_attr_tab.num_handle);
            break;
        }
        memcpy(s_handles, param->add_attr_tab.handles, sizeof(s_handles));
        esp_ble_gatts_start_service(s_handles[IDX_SVC]);
        break;
    case ESP_GATTS_CONNECT_EVT:
        if (s_connected) {
            // One phone at a time.
            ESP_LOGW(TAG, "second phone refused");
            esp_ble_gap_disconnect(param->connect.remote_bda);
            break;
        }
        reset_link_state();
        s_connected = true;
        s_conn_id = param->connect.conn_id;
        memcpy(s_peer, param->connect.remote_bda, sizeof(esp_bd_addr_t));
        s_auth_deadline_us = now_us() + BLELINK_AUTH_TIMEOUT_US;
        ESP_LOGI(TAG, "phone connected, securing link");
        // Encrypt with MITM protection right away: a paired phone re-uses its
        // keys silently; a new phone must go through numeric comparison.
        esp_ble_set_encryption(param->connect.remote_bda, ESP_BLE_SEC_ENCRYPT_MITM);
        break;
    case ESP_GATTS_DISCONNECT_EVT:
        if (!s_connected || param->disconnect.conn_id != s_conn_id) break;
        ESP_LOGI(TAG, "phone disconnected (reason 0x%x)", param->disconnect.reason);
        if (s_pair_active) {
            s_pair_pending = false;
            s_pair_active = false;
            s_pair_result = 2;
        }
        reset_link_state();
        start_advertising();
        break;
    case ESP_GATTS_MTU_EVT:
        if (param->mtu.conn_id == s_conn_id) s_mtu = param->mtu.mtu;
        break;
    case ESP_GATTS_CONGEST_EVT:
        if (param->congest.conn_id == s_conn_id) s_congested = param->congest.congested;
        break;
    case ESP_GATTS_WRITE_EVT: {
        if (!s_connected || param->write.conn_id != s_conn_id) break;
        const uint16_t h = param->write.handle;
        if (h == s_handles[IDX_TX_CCC]) {
            if (param->write.len == 2) s_notify_on = (param->write.value[0] & 0x01) != 0;
            break;   // auto response
        }
        if (h != s_handles[IDX_RX_VAL]) {
            send_write_rsp(gatts_if, param, ESP_GATT_WRITE_NOT_PERMIT);
            break;
        }
        if (param->write.is_prep) {
            if ((size_t)param->write.offset != s_prep_len ||
                s_prep_len + param->write.len > sizeof(s_prep)) {
                s_prep_len = 0;
                send_write_rsp(gatts_if, param, ESP_GATT_INVALID_OFFSET);
                break;
            }
            memcpy(s_prep + s_prep_len, param->write.value, param->write.len);
            s_prep_len += param->write.len;
            send_write_rsp(gatts_if, param, ESP_GATT_OK);
        } else {
            rx_bytes(param->write.value, param->write.len);
            send_write_rsp(gatts_if, param, ESP_GATT_OK);
        }
        break;
    }
    case ESP_GATTS_EXEC_WRITE_EVT:
        if (s_connected && param->exec_write.conn_id == s_conn_id &&
            param->exec_write.exec_write_flag == ESP_GATT_PREP_WRITE_EXEC) {
            rx_bytes(s_prep, s_prep_len);
        }
        s_prep_len = 0;
        esp_ble_gatts_send_response(gatts_if, param->exec_write.conn_id,
                                    param->exec_write.trans_id, ESP_GATT_OK, NULL);
        break;
    default:
        break;
    }
}

// ─── Worker task: runs the line handler, timeouts, memory log ───
static void blelink_task(void *arg) {
    (void)arg;
    int64_t next_memlog = 0;
    for (;;) {
        char *line = NULL;
        if (xQueueReceive(s_rx_q, &line, pdMS_TO_TICKS(1000)) == pdTRUE && line) {
            if (s_started && s_authed && s_line_cb) s_line_cb(line);
            free(line);
        }
        if (!s_started) continue;
        const int64_t now = now_us();
        if (s_connected && !s_authed && s_auth_deadline_us && now > s_auth_deadline_us) {
            s_auth_deadline_us = 0;
            drop_link("pairing/encryption took too long");
        }
        if (s_pair_until_us && now > s_pair_until_us) {
            blelink_close_pairing();
        }
        if (now > next_memlog) {
            log_memory(s_authed ? "phone connected" : "bluetooth on");
            next_memlog = now + BLELINK_MEMLOG_US;
        }
    }
}

// ─── Public API ────────────────────────────────────────────
bool blelink_is_started(void) { return s_started; }

blelink_state_t blelink_state(void) {
    if (!s_started) return BLELINK_OFF;
    if (!s_connected) return BLELINK_ADVERTISING;
    return s_authed ? BLELINK_READY : BLELINK_SECURING;
}

void blelink_set_line_handler(blelink_line_cb_t cb) { s_line_cb = cb; }

void blelink_open_pairing(uint32_t seconds) {
    if (!s_started) return;
    s_pair_result = 0;
    s_pair_until_us = now_us() + (int64_t)seconds * 1000000LL;
    ESP_LOGI(TAG, "pair mode on for %u s", (unsigned)seconds);
}

void blelink_close_pairing(void) {
    s_pair_until_us = 0;
    if (s_pair_pending) {
        s_pair_pending = false;
        esp_ble_confirm_reply(s_pair_bda, false);
        s_pair_result = 2;
    }
}

uint32_t blelink_pairing_seconds_left(void) {
    const int64_t until = s_pair_until_us;
    if (!until) return 0;
    const int64_t left = until - now_us();
    return left > 0 ? (uint32_t)((left + 999999) / 1000000) : 0;
}

bool blelink_pairing_request(uint32_t *passkey_out) {
    if (!s_pair_pending) return false;
    if (passkey_out) *passkey_out = s_pair_passkey;
    return true;
}

void blelink_pairing_reply(bool accept) {
    if (!s_pair_pending) return;
    s_pair_pending = false;
    ESP_LOGI(TAG, "pairing %s on Fuchey", accept ? "accepted" : "rejected");
    esp_ble_confirm_reply(s_pair_bda, accept);
    if (!accept) s_pair_result = 2;
}

int blelink_take_pair_result(void) {
    const int r = s_pair_result;
    s_pair_result = 0;
    return r;
}

int blelink_bond_count(void) {
    if (!s_started) return -1;
    return esp_ble_get_bond_device_num();
}

void blelink_forget_all(void) {
    if (!s_started) return;
    int n = esp_ble_get_bond_device_num();
    if (n <= 0) return;
    esp_ble_bond_dev_t *list = malloc(sizeof(esp_ble_bond_dev_t) * (size_t)n);
    if (!list) return;
    if (esp_ble_get_bond_device_list(&n, list) == ESP_OK) {
        for (int i = 0; i < n; ++i) esp_ble_remove_bond_device(list[i].bd_addr);
    }
    free(list);
    drop_link("all phones forgotten");
    ESP_LOGI(TAG, "forgot %d paired device(s)", n);
}

bool blelink_send(const char *data, size_t len) {
    if (!s_started || !s_connected || !s_authed || !s_notify_on || s_gatts_if == ESP_GATT_IF_NONE) {
        return false;
    }
    size_t off = 0;
    while (off < len) {
        size_t chunk = (size_t)(s_mtu > 23 ? s_mtu - 3 : 20);
        if (chunk > 244) chunk = 244;
        if (chunk > len - off) chunk = len - off;
        int waited = 0;
        while (s_congested && waited < 100) {   // ≤ 1 s
            vTaskDelay(pdMS_TO_TICKS(10));
            ++waited;
        }
        esp_err_t err = ESP_FAIL;
        for (int tries = 0; tries < 20; ++tries) {
            if (!s_connected) return false;
            err = esp_ble_gatts_send_indicate(s_gatts_if, s_conn_id, s_handles[IDX_TX_VAL],
                                              (uint16_t)chunk, (uint8_t *)(data + off), false);
            if (err == ESP_OK) break;
            vTaskDelay(pdMS_TO_TICKS(10));
        }
        if (err != ESP_OK) {
            ESP_LOGW(TAG, "notify failed: %s", esp_err_to_name(err));
            return false;
        }
        off += chunk;
    }
    return true;
}

bool blelink_begin(void) {
    if (s_started) return true;
    make_name();

    if (!s_rx_q) s_rx_q = xQueueCreate(BLELINK_QUEUE_DEPTH, sizeof(char *));
    if (!s_task && s_rx_q) {
        xTaskCreatePinnedToCore(blelink_task, "blelink_task", BLELINK_TASK_STACK, NULL,
                                BLELINK_TASK_PRIO, &s_task, 0);
    }
    if (!s_rx_q || !s_task) {
        ESP_LOGE(TAG, "cannot create worker");
        return false;
    }
    log_memory("before bluetooth");

    // Classic-BT memory is released exactly once per boot (see blehid).
    esp_err_t ret;
    if (!s_classic_released) {
        ret = esp_bt_controller_mem_release(ESP_BT_MODE_CLASSIC_BT);
        if (ret != ESP_OK) {
            ESP_LOGW(TAG, "classic mem release: %s (continuing)", esp_err_to_name(ret));
        }
        s_classic_released = true;
    }

    esp_bt_controller_config_t bt_cfg = BT_CONTROLLER_INIT_CONFIG_DEFAULT();
    ret = esp_bt_controller_init(&bt_cfg);
    if (ret) {
        ESP_LOGE(TAG, "controller init: %s", esp_err_to_name(ret));
        return false;
    }
    ret = esp_bt_controller_enable(ESP_BT_MODE_BLE);
    if (ret) {
        ESP_LOGE(TAG, "controller enable: %s", esp_err_to_name(ret));
        esp_bt_controller_deinit();
        return false;
    }
    ret = esp_bluedroid_init();
    if (ret) {
        ESP_LOGE(TAG, "bluedroid init: %s", esp_err_to_name(ret));
        esp_bt_controller_disable();
        esp_bt_controller_deinit();
        return false;
    }
    ret = esp_bluedroid_enable();
    if (ret) {
        ESP_LOGE(TAG, "bluedroid enable: %s", esp_err_to_name(ret));
        esp_bluedroid_deinit();
        esp_bt_controller_disable();
        esp_bt_controller_deinit();
        return false;
    }

    // Security: LE Secure Connections + MITM (numeric comparison) + bonding
    // only. ONLY_ACCEPT_SPECIFIED refuses phones that offer less.
    esp_ble_auth_req_t auth_req = ESP_LE_AUTH_REQ_SC_MITM_BOND;
    esp_ble_io_cap_t iocap = ESP_IO_CAP_IO;          // screen + yes/no buttons
    uint8_t key_size = 16;
    uint8_t init_key = ESP_BLE_ENC_KEY_MASK | ESP_BLE_ID_KEY_MASK;
    uint8_t rsp_key = ESP_BLE_ENC_KEY_MASK | ESP_BLE_ID_KEY_MASK;
    uint8_t only_specified = ESP_BLE_ONLY_ACCEPT_SPECIFIED_AUTH_ENABLE;
    esp_ble_gap_set_security_param(ESP_BLE_SM_AUTHEN_REQ_MODE, &auth_req, sizeof(uint8_t));
    esp_ble_gap_set_security_param(ESP_BLE_SM_IOCAP_MODE, &iocap, sizeof(uint8_t));
    esp_ble_gap_set_security_param(ESP_BLE_SM_MAX_KEY_SIZE, &key_size, sizeof(uint8_t));
    esp_ble_gap_set_security_param(ESP_BLE_SM_SET_INIT_KEY, &init_key, sizeof(uint8_t));
    esp_ble_gap_set_security_param(ESP_BLE_SM_SET_RSP_KEY, &rsp_key, sizeof(uint8_t));
    esp_ble_gap_set_security_param(ESP_BLE_SM_ONLY_ACCEPT_SPECIFIED_SEC_AUTH, &only_specified,
                                   sizeof(uint8_t));

    reset_link_state();
    s_pair_until_us = 0;
    s_pair_pending = false;
    s_pair_active = false;
    s_adv_params.own_addr_type = BLE_ADDR_TYPE_RPA_PUBLIC;
    s_stopping = false;
    s_started = true;

    esp_ble_gap_register_callback(gap_cb);
    esp_ble_gatts_register_callback(gatts_cb);
    esp_ble_gatt_set_local_mtu(BLELINK_LOCAL_MTU);
    ret = esp_ble_gatts_app_register(BLELINK_APP_ID);
    if (ret) {
        ESP_LOGE(TAG, "gatts app register: %s", esp_err_to_name(ret));
        blelink_end();
        return false;
    }
    ESP_LOGI(TAG, "Fuchey Link started as %s", s_name);
    return true;
}

void blelink_end(void) {
    if (!s_started) return;
    s_stopping = true;
    blelink_close_pairing();
    esp_ble_gap_stop_advertising();
    if (s_connected) {
        esp_ble_gap_disconnect(s_peer);
        vTaskDelay(pdMS_TO_TICKS(200));
    }
    s_started = false;                 // worker stops running the handler
    if (s_gatts_if != ESP_GATT_IF_NONE) {
        esp_ble_gatts_app_unregister(s_gatts_if);
        s_gatts_if = ESP_GATT_IF_NONE;
    }
    esp_bluedroid_disable();
    esp_bluedroid_deinit();
    esp_bt_controller_disable();
    esp_bt_controller_deinit();
    // BLE controller memory is intentionally NOT released (re-init needs it).
    reset_link_state();
    char *line = NULL;
    while (s_rx_q && xQueueReceive(s_rx_q, &line, 0) == pdTRUE) free(line);
    s_stopping = false;
    ESP_LOGI(TAG, "Fuchey Link stopped");
    log_memory("bluetooth off");
}
