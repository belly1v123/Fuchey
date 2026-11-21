// ============================================================
// Fuchey — UsbProtocol.cpp
// ============================================================

#include "UsbProtocol.hpp"
#include "../config/Config.hpp"
#include "../events/Events.hpp"
#include "../crypto/Base58.hpp"
#include "../crypto/Base64.hpp"
#include "../wallet_manager/TxParser.hpp"
#include "../crypto/BIP39.hpp"
#include "../wearables/ItemStore.hpp"
#include "../wearables/Wardrobe.hpp"
#include "esp_random.h"
#include "esp_system.h"
#include "nvs_flash.h"
#include "cJSON.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include <algorithm>
#include <cstdio>
#include <cstring>
#include <cstdlib>
#include <unistd.h>

namespace Fuchey {

static constexpr const char* TAG = "UsbProtocol";
static constexpr uint32_t SIGN_WORKER_STACK = 20480;  // TLS price fetch + signing
static constexpr int      SIGN_WORKER_PRIO  = 4;

UsbProtocol::BleSinkFn            UsbProtocol::s_ble_sink = nullptr;
volatile TaskHandle_t UsbProtocol::s_ble_task = nullptr;
volatile TaskHandle_t UsbProtocol::s_ble_worker = nullptr;

bool UsbProtocol::on_ble() {
    if (!s_ble_sink) return false;
    const TaskHandle_t me = xTaskGetCurrentTaskHandle();
    return me != nullptr && (me == s_ble_task || me == s_ble_worker);
}

void UsbProtocol::bind_worker(bool ble) {
    if (ble) s_ble_worker = xTaskGetCurrentTaskHandle();
}

void UsbProtocol::unbind_worker() {
    if (s_ble_worker == xTaskGetCurrentTaskHandle()) s_ble_worker = nullptr;
}

UsbProtocol::UsbProtocol(WalletCore& core, WalletManager& manager,
                         PriceService& price, IsMainnetFn is_mainnet,
                         DeviceSettings* settings)
    : m_core(core), m_manager(manager), m_price(price), m_is_mainnet(is_mainnet),
      m_settings(settings) {
    m_lock = xSemaphoreCreateMutex();
}

// Bluetooth allowlist (paired, encrypted link only). Money and network
// changes still need B1 on Fuchey; joining a Wi-Fi network over Bluetooth
// also needs B1. Wallet create / restore work too: the words are only ever
// drawn on Fuchey's screen (the app sends box positions), and saving needs
// a button on Fuchey. Key export, reset and console commands are never
// reachable from Bluetooth at all (Bluetooth bytes only reach this handler,
// never the console table).
bool UsbProtocol::ble_allowed(const char* cmd) {
    static const char* const kAllowed[] = {
        "hello", "get_pubkey", "get_status", "get_settings", "set_setting",
        "sign_tx", "cancel", "show_address",
        "wifi_scan", "set_wifi", "set_location", "set_network",
        "item_begin", "item_chunk", "item_end", "item_list", "item_delete",
        "char_begin", "char_chunk", "char_end", "char_list", "char_delete",
        "recovery_start", "recovery_tap", "recovery_cancel",
        "wallet_create_start", "wallet_create_state", "wallet_create_tap", "wallet_create_cancel",
        "erase_wallet", "factory_reset",
    };
    for (const char* a : kAllowed) {
        if (strcmp(cmd, a) == 0) return true;
    }
    return false;
}

// ─── CRC32 (IEEE 802.3 / zlib) ────────────────────────────
uint32_t UsbProtocol::crc32(const uint8_t* data, size_t len) {
    uint32_t crc = 0xFFFFFFFFu;
    for (size_t i = 0; i < len; ++i) {
        crc ^= data[i];
        for (int b = 0; b < 8; ++b) {
            crc = (crc >> 1) ^ (0xEDB88320u & (0u - (crc & 1u)));
        }
    }
    return ~crc;
}

// ─── Output ───────────────────────────────────────────────
cJSON* UsbProtocol::reply(uint32_t id, bool ok) {
    cJSON* obj = cJSON_CreateObject();
    cJSON_AddNumberToObject(obj, "id", id);
    cJSON_AddBoolToObject(obj, "ok", ok);
    return obj;
}

void UsbProtocol::send(cJSON* obj) {
    if (!obj) return;
    char* json = cJSON_PrintUnformatted(obj);
    cJSON_Delete(obj);
    if (!json) return;
    uint32_t crc = crc32(reinterpret_cast<const uint8_t*>(json), strlen(json));
    // Reply to a Bluetooth request: same line, sent over the Bluetooth link.
    if (on_ble()) {
        const size_t n = strlen(json) + 2 + 1 + 8 + 1;   // @@ json * CRC \n
        char* line = static_cast<char*>(malloc(n + 1));
        if (line) {
            snprintf(line, n + 1, "%s%s*%08lX\n", PREFIX, json, static_cast<unsigned long>(crc));
            s_ble_sink(line, strlen(line));
            free(line);
        }
        cJSON_free(json);
        return;
    }
    // One printf call → one locked write, so log lines cannot split a frame.
    printf("%s%s*%08lX\n", PREFIX, json, static_cast<unsigned long>(crc));
    fflush(stdout);
    // fflush only hands bytes to the console driver; the USB CDC console keeps
    // a partial packet until fsync, so without this a reply can sit unsent
    // until the next log line (seen: ~30 s, longer than a blockhash lives).
    fsync(fileno(stdout));
    cJSON_free(json);
}

void UsbProtocol::send_error(uint32_t id, const char* code, const char* detail) {
    cJSON* obj = reply(id, false);
    cJSON_AddStringToObject(obj, "err", code);
    if (detail) cJSON_AddStringToObject(obj, "detail", detail);
    send(obj);
}

// ─── Input ────────────────────────────────────────────────
bool UsbProtocol::handle_line(const char* line, Transport from) {
    if (!line || strncmp(line, PREFIX, 2) != 0) return false;
    if (!m_lock) m_lock = xSemaphoreCreateMutex();
    if (m_lock) xSemaphoreTake(m_lock, portMAX_DELAY);
    m_from = from;
    if (from == Transport::Ble) s_ble_task = xTaskGetCurrentTaskHandle();
    const bool handled = handle_line_impl(line);
    s_ble_task = nullptr;
    m_from = Transport::Usb;
    if (m_lock) xSemaphoreGive(m_lock);
    return handled;
}

bool UsbProtocol::handle_line_impl(const char* line) {
    if (!line || strncmp(line, PREFIX, 2) != 0) return false;

    const char* json = line + 2;
    const char* star = strrchr(json, '*');
    if (!star || strlen(star + 1) != 8) {
        send_error(0, "bad_frame", "missing *CRC32");
        return true;
    }
    char* end = nullptr;
    unsigned long want = strtoul(star + 1, &end, 16);
    if (!end || *end != '\0') {
        send_error(0, "bad_frame", "bad CRC hex");
        return true;
    }
    const size_t json_len = static_cast<size_t>(star - json);
    if (crc32(reinterpret_cast<const uint8_t*>(json), json_len) != static_cast<uint32_t>(want)) {
        send_error(0, "bad_crc");
        return true;
    }

    cleanup_finished_sessions();

    cJSON* req = cJSON_ParseWithLength(json, json_len);
    if (!req) {
        send_error(0, "bad_json");
        return true;
    }

    cJSON* id_item  = cJSON_GetObjectItem(req, "id");
    cJSON* cmd_item = cJSON_GetObjectItem(req, "cmd");
    const uint32_t id = (id_item && cJSON_IsNumber(id_item) && id_item->valuedouble >= 0)
                        ? static_cast<uint32_t>(id_item->valuedouble) : 0;
    const char* cmd = (cmd_item && cJSON_IsString(cmd_item)) ? cmd_item->valuestring : nullptr;

    if (!cmd) {
        send_error(id, "bad_request", "missing cmd");
    } else if (m_from == Transport::Ble && !ble_allowed(cmd)) {
        send_error(id, "usb_only", "plug in the USB cable for this");
    } else if (strcmp(cmd, "hello") == 0) {
        cmd_hello(id);
    } else if (strcmp(cmd, "get_pubkey") == 0) {
        cmd_get_pubkey(id);
    } else if (strcmp(cmd, "sign_tx") == 0) {
        cmd_sign_tx(id, req);
    } else if (strcmp(cmd, "cancel") == 0) {
        cmd_cancel(id);
    } else if (strcmp(cmd, "show_address") == 0) {
        cmd_show_address(id);
    } else if (m_settings && strcmp(cmd, "get_status") == 0) {
        cmd_get_status(id);
    } else if (m_settings && strcmp(cmd, "wifi_scan") == 0) {
        cmd_wifi_scan(id);
    } else if (m_settings && strcmp(cmd, "set_wifi") == 0) {
        cmd_set_wifi(id, req);
    } else if (m_settings && strcmp(cmd, "set_location") == 0) {
        cmd_set_location(id, req);
    } else if (m_rc && strcmp(cmd, "recovery_start") == 0) {
        cmd_recovery_start(id, req);
    } else if (m_rc && strcmp(cmd, "recovery_tap") == 0) {
        cmd_recovery_tap(id, req);
    } else if (m_rc && strcmp(cmd, "recovery_cancel") == 0) {
        cmd_recovery_cancel(id);
    } else if (m_settings && strcmp(cmd, "set_network") == 0) {
        cmd_set_network(id, req);
    } else if (m_create && strcmp(cmd, "wallet_create_start") == 0) {
        cmd_wallet_create_start(id, req);
    } else if (m_create && strcmp(cmd, "wallet_create_state") == 0) {
        cmd_wallet_create_state(id);
    } else if (m_create && strcmp(cmd, "wallet_create_tap") == 0) {
        cmd_wallet_create_tap(id, req);
    } else if (m_create && strcmp(cmd, "wallet_create_cancel") == 0) {
        cmd_wallet_create_cancel(id);
    } else if (strcmp(cmd, "item_begin") == 0) {
        cmd_item_begin(id, req);
    } else if (strcmp(cmd, "item_chunk") == 0) {
        cmd_item_chunk(id, req);
    } else if (strcmp(cmd, "item_end") == 0) {
        cmd_item_end(id, req);
    } else if (strcmp(cmd, "item_list") == 0) {
        cmd_item_list(id, req);
    } else if (strcmp(cmd, "item_delete") == 0) {
        cmd_item_delete(id, req);
    } else if (strcmp(cmd, "char_begin") == 0) {
        cmd_char_begin(id, req);
    } else if (strcmp(cmd, "char_chunk") == 0) {
        cmd_item_chunk(id, req, "char");
    } else if (strcmp(cmd, "char_end") == 0) {
        cmd_item_end(id, req, "char");
    } else if (strcmp(cmd, "char_list") == 0) {
        cmd_char_list(id);
    } else if (strcmp(cmd, "char_delete") == 0) {
        cmd_char_delete(id, req);
    } else if (strcmp(cmd, "erase_wallet") == 0) {
        cmd_erase(id, false);
    } else if (strcmp(cmd, "factory_reset") == 0) {
        cmd_erase(id, true);
    } else if (strcmp(cmd, "get_settings") == 0) {
        cmd_get_settings(id);
    } else if (strcmp(cmd, "set_setting") == 0) {
        cmd_set_setting(id, req);
    } else {
        send_error(id, "unknown_cmd", cmd);
    }

    cJSON_Delete(req);
    return true;
}

// ─── Commands ─────────────────────────────────────────────
void UsbProtocol::cmd_hello(uint32_t id) {
    cJSON* obj = reply(id, true);
    cJSON_AddNumberToObject(obj, "proto", VERSION);
    cJSON_AddStringToObject(obj, "fw", FW_VERSION);
    cJSON_AddStringToObject(obj, "network", m_is_mainnet() ? "mainnet" : "devnet");
    cJSON_AddNumberToObject(obj, "max_tx", MAX_TX_BYTES);
    auto addr = m_core.get_address();
    cJSON_AddBoolToObject(obj, "has_wallet", addr.has_value());
    if (addr) cJSON_AddStringToObject(obj, "pubkey", addr->c_str());
    cJSON_AddBoolToObject(obj, "busy", m_busy.load());
    // Which link this reply travels on; over "ble" only read-only commands work.
    cJSON_AddStringToObject(obj, "link", on_ble() ? "ble" : "usb");
    // Optional features, so the app can adapt to older firmware.
    cJSON* caps = cJSON_AddArrayToObject(obj, "caps");
    cJSON_AddItemToArray(caps, cJSON_CreateString("show_address"));
    cJSON_AddItemToArray(caps, cJSON_CreateString("usdc_create_ata"));
    if (m_settings) {
        cJSON_AddItemToArray(caps, cJSON_CreateString("settings_v1"));
    }
    if (m_rc) cJSON_AddItemToArray(caps, cJSON_CreateString("recovery_grid"));
    if (m_create) cJSON_AddItemToArray(caps, cJSON_CreateString("wallet_create"));
    if (on_ble()) cJSON_AddItemToArray(caps, cJSON_CreateString("wifi_confirm"));
    cJSON_AddItemToArray(caps, cJSON_CreateString("reset_v1"));
    if (m_settings) cJSON_AddItemToArray(caps, cJSON_CreateString("network_switch"));
    if (item_store().mounted()) {
        cJSON_AddItemToArray(caps, cJSON_CreateString("wardrobe_v1"));
        cJSON_AddItemToArray(caps, cJSON_CreateString("characters_v1"));
    }
    send(obj);
}

void UsbProtocol::cmd_get_pubkey(uint32_t id) {
    auto addr = m_core.get_address();
    if (!addr) {
        send_error(id, "no_wallet");
        return;
    }
    cJSON* obj = reply(id, true);
    cJSON_AddStringToObject(obj, "pubkey", addr->c_str());
    send(obj);
}

void UsbProtocol::cmd_show_address(uint32_t id) {
    if (!m_core.get_address()) {
        send_error(id, "no_wallet");
        return;
    }
    if (m_busy.load()) {
        send_error(id, "busy", "a signature request is pending");
        return;
    }
    Events::Event evt{};
    evt.type = Events::EventType::UI_SHOW_ADDRESS;
    if (!Events::post(Events::g_ui_queue, evt, pdMS_TO_TICKS(50))) {
        send_error(id, "busy", "UI queue full");
        return;
    }
    send(reply(id, true));
}

// ─── Device settings (tier "settings": never keys, never signing) ───
namespace {

// Printable ASCII only: it is drawn with the device's ASCII fonts.
bool is_printable_ascii(const char* s, size_t max_len) {
    size_t n = 0;
    for (; s[n]; ++n) {
        if (n >= max_len) return false;
        const unsigned char c = static_cast<unsigned char>(s[n]);
        if (c < 0x20 || c > 0x7E) return false;
    }
    return n > 0;
}

const char* str_field(cJSON* req, const char* name) {
    cJSON* it = cJSON_GetObjectItem(req, name);
    return (it && cJSON_IsString(it)) ? it->valuestring : nullptr;
}

} // namespace

void UsbProtocol::cmd_get_status(uint32_t id) {
    const DeviceStatus st = m_settings->status();
    cJSON* obj = reply(id, true);
    cJSON* wifi = cJSON_AddObjectToObject(obj, "wifi");
    cJSON_AddBoolToObject(wifi, "configured", st.wifi_configured);
    cJSON_AddBoolToObject(wifi, "connected", st.wifi_connected);
    cJSON_AddBoolToObject(wifi, "online", st.online);
    cJSON_AddStringToObject(wifi, "ssid", st.wifi_ssid.c_str());
    cJSON* loc = cJSON_AddObjectToObject(obj, "location");
    cJSON_AddBoolToObject(loc, "configured", st.location_configured);
    cJSON_AddStringToObject(loc, "city", st.city.c_str());
    cJSON_AddNumberToObject(loc, "lat", st.lat);
    cJSON_AddNumberToObject(loc, "lon", st.lon);
    cJSON_AddBoolToObject(obj, "setup_done", st.setup_done);
    cJSON_AddStringToObject(obj, "network", m_is_mainnet() ? "mainnet" : "devnet");
    send(obj);
}

void UsbProtocol::cmd_wifi_scan(uint32_t id) {
    std::vector<WifiNetwork> nets;
    if (!m_settings->scan_wifi(nets)) {
        send_error(id, "scan_failed", "WiFi radio busy — try again in a few seconds");
        return;
    }
    cJSON* obj = reply(id, true);
    cJSON* arr = cJSON_AddArrayToObject(obj, "networks");
    for (const auto& n : nets) {
        cJSON* e = cJSON_CreateObject();
        cJSON_AddStringToObject(e, "ssid", n.ssid.c_str());
        cJSON_AddNumberToObject(e, "rssi", n.rssi);
        cJSON_AddBoolToObject(e, "secure", n.secure);
        cJSON_AddItemToArray(arr, e);
    }
    send(obj);
}

void UsbProtocol::cmd_set_wifi(uint32_t id, cJSON* req) {
    if (m_busy.load()) {
        send_error(id, "busy", "a signature request is pending");
        return;
    }
    const char* ssid = str_field(req, "ssid");
    const char* pass = str_field(req, "password");
    const size_t sl = ssid ? strlen(ssid) : 0;
    const size_t pl = pass ? strlen(pass) : 0;
    // 802.11: SSID 1..32 bytes; WPA2 passphrase 8..63 (the device requires WPA2).
    if (sl < 1 || sl > 32 || !pass || pl < 8 || pl > 63) {
        send_error(id, "bad_request", "ssid 1-32 bytes, password 8-63 characters");
        return;
    }
    if (m_from == Transport::Ble) {
        // Over Bluetooth, Fuchey shows the network name and joins only
        // after a physical B1 tap.
        bool expected = false;
        if (!m_busy.compare_exchange_strong(expected, true)) {
            send_error(id, "busy", "another request is pending");
            return;
        }
        auto* job = new WifiJob{};
        job->self = this;
        job->id = id;
        memcpy(job->ssid, ssid, sl);
        memcpy(job->pass, pass, pl);
        if (xTaskCreate(wifi_worker, "ble_wifi_task", 6144, job, SIGN_WORKER_PRIO, nullptr) != pdPASS) {
            memset(job->pass, 0, sizeof(job->pass));
            delete job;
            m_busy.store(false);
            send_error(id, "failed", "out of memory");
        }
        return;
    }
    if (!m_settings->set_wifi(ssid, pass)) {
        send_error(id, "failed", "could not save or start the connection");
        return;
    }
    send(reply(id, true));   // connection result: poll get_status
}

// ─── Erase wallet / factory reset (hold B1 3 s on Fuchey) ──
namespace {
struct EraseJob {
    UsbProtocol* self;
    uint32_t     id;
    bool         factory;
    bool         ble;
};
}

void UsbProtocol::cmd_erase(uint32_t id, bool factory) {
    if (!factory && !m_core.get_address()) {
        send_error(id, "no_wallet");
        return;
    }
    bool expected = false;
    if (!m_busy.compare_exchange_strong(expected, true)) {
        send_error(id, "busy", "another request is pending");
        return;
    }
    auto* job = new EraseJob{this, id, factory, m_from == Transport::Ble};
    if (xTaskCreate(erase_worker, "erase_task", 6144, job, SIGN_WORKER_PRIO, nullptr) != pdPASS) {
        delete job;
        m_busy.store(false);
        send_error(id, "failed", "out of memory");
    }
}

void UsbProtocol::erase_worker(void* arg) {
    auto* job = static_cast<EraseJob*>(arg);
    UsbProtocol* self = job->self;
    const uint32_t id = job->id;
    const bool factory = job->factory;
    bind_worker(job->ble);
    delete job;
    {
        cJSON* evt = cJSON_CreateObject();
        cJSON_AddNumberToObject(evt, "id", id);
        cJSON_AddStringToObject(evt, "event", "awaiting_confirmation");
        cJSON_AddNumberToObject(evt, "timeout_ms", WalletManager::CONFIRM_TIMEOUT_MS);
        send(evt);
    }
    Events::TxSummary summary{};
    summary.kind = factory ? Events::ConfirmKind::FACTORY_RESET : Events::ConfirmKind::ERASE_WALLET;
    if (auto addr = self->m_core.get_address()) {
        strncpy(summary.recipient, addr->c_str(), sizeof(summary.recipient) - 1);
    }
    const SignStatus st = self->m_manager.request_confirmation(summary,
                                                               WalletManager::CONFIRM_TIMEOUT_MS);
    if (st != SignStatus::APPROVED) {
        const char* code = st == SignStatus::REJECTED  ? "rejected"
                         : st == SignStatus::CANCELLED ? "cancelled"
                         : st == SignStatus::TIMED_OUT ? "timeout"
                         : st == SignStatus::BUSY      ? "busy" : "failed";
        send_error(id, code, "nothing was erased");
        unbind_worker();
        self->m_busy.store(false);
        vTaskDelete(nullptr);
        return;
    }

    ESP_LOGW(TAG, "%s approved with B1 hold", factory ? "FACTORY RESET" : "ERASE WALLET");
    bool ok = self->m_core.factory_reset() == WalletResult::OK;   // wallet key only
    if (ok && factory) {
        if (item_store().mounted()) ok = item_store().format_all();
    }
    {
        cJSON* obj = reply(id, ok);
        if (!ok) cJSON_AddStringToObject(obj, "err", "failed");
        cJSON_AddBoolToObject(obj, "restarting", true);
        send(obj);
    }
    vTaskDelay(pdMS_TO_TICKS(800));   // let the reply leave (USB / Bluetooth)
    if (factory) {
        // Wi-Fi, weather, settings, network choice and Bluetooth pairings.
        const esp_err_t err = nvs_flash_erase();
        ESP_LOGW(TAG, "NVS erased: %s", esp_err_to_name(err));
    }
    esp_restart();
}

void UsbProtocol::wifi_worker(void* arg) {
    auto* job = static_cast<WifiJob*>(arg);
    UsbProtocol* self = job->self;
    const uint32_t id = job->id;
    bind_worker(true);
    {
        cJSON* evt = cJSON_CreateObject();
        cJSON_AddNumberToObject(evt, "id", id);
        cJSON_AddStringToObject(evt, "event", "awaiting_confirmation");
        cJSON_AddNumberToObject(evt, "timeout_ms", WalletManager::CONFIRM_TIMEOUT_MS);
        send(evt);
    }
    Events::TxSummary summary{};
    summary.kind = Events::ConfirmKind::WIFI_CHANGE;
    strncpy(summary.recipient, job->ssid, sizeof(summary.recipient) - 1);
    const SignStatus st = self->m_manager.request_confirmation(summary,
                                                               WalletManager::CONFIRM_TIMEOUT_MS);
    if (st == SignStatus::APPROVED) {
        if (self->m_settings->set_wifi(job->ssid, job->pass)) {
            send(reply(id, true));   // connection result: poll get_status
        } else {
            send_error(id, "failed", "could not save or start the connection");
        }
    } else {
        const char* code = st == SignStatus::REJECTED  ? "rejected"
                         : st == SignStatus::CANCELLED ? "cancelled"
                         : st == SignStatus::TIMED_OUT ? "timeout"
                         : st == SignStatus::BUSY      ? "busy" : "failed";
        send_error(id, code, "Wi-Fi not changed");
    }
    memset(job->pass, 0, sizeof(job->pass));   // don't leave the password in RAM
    delete job;
    unbind_worker();
    self->m_busy.store(false);
    vTaskDelete(nullptr);
}

void UsbProtocol::cmd_set_location(uint32_t id, cJSON* req) {
    if (m_busy.load()) {
        send_error(id, "busy", "a signature request is pending");
        return;
    }
    const char* city = str_field(req, "city");
    cJSON* lat = cJSON_GetObjectItem(req, "lat");
    cJSON* lon = cJSON_GetObjectItem(req, "lon");
    if (!city || !is_printable_ascii(city, 31) || !cJSON_IsNumber(lat) || !cJSON_IsNumber(lon) ||
        lat->valuedouble < -90 || lat->valuedouble > 90 ||
        lon->valuedouble < -180 || lon->valuedouble > 180) {
        send_error(id, "bad_request", "city 1-31 printable ASCII, lat -90..90, lon -180..180");
        return;
    }
    if (!m_settings->set_location(city, static_cast<float>(lat->valuedouble),
                                  static_cast<float>(lon->valuedouble))) {
        send_error(id, "failed", "could not save the location");
        return;
    }
    send(reply(id, true));
}

// ─── Scrambled-grid recovery ──────────────────────────────
// The host only ever sends a cell position; the letters/words are drawn
// on the TFT. Replies carry progress (word n of N, mode) and the result.
void UsbProtocol::recovery_post_view() {
    // Notification only: the UI reads the live state from RecoveryController.
    Events::Event evt{};
    evt.type = Events::EventType::UI_RECOVERY_VIEW;
    Events::post(Events::g_ui_queue, evt, pdMS_TO_TICKS(50));
}

void UsbProtocol::recovery_reply_progress(uint32_t id) {
    const auto v = m_rc->view(false);          // progress only, never words
    cJSON* obj = reply(id, true);
    cJSON_AddBoolToObject(obj, "done", false);
    cJSON_AddNumberToObject(obj, "word", v.word);
    cJSON_AddNumberToObject(obj, "total", v.total);
    cJSON_AddStringToObject(obj, "mode", v.words_mode ? "words" : "letters");
    send(obj);
}

void UsbProtocol::recovery_end() {
    m_recovery_active = false;
    m_busy.store(false);
}

void UsbProtocol::cmd_recovery_start(uint32_t id, cJSON* req) {
    const char* purpose = str_field(req, "purpose");
    cJSON* words = cJSON_GetObjectItem(req, "words");
    const bool restore = purpose && strcmp(purpose, "restore") == 0;
    const bool check   = purpose && strcmp(purpose, "check") == 0;
    const int  n = (words && cJSON_IsNumber(words)) ? words->valueint : 12;
    if ((!restore && !check) || (n != 12 && n != 24)) {
        send_error(id, "bad_request", "purpose check|restore, words 12|24");
        return;
    }
    // Restore never overwrites a wallet; check needs one to compare with.
    const bool has_wallet = m_core.get_address().has_value();
    if (restore && has_wallet) { send_error(id, "wallet_exists", "erase it on the device first"); return; }
    if (check && !has_wallet)  { send_error(id, "no_wallet"); return; }

    // A restore waiting for B1 still owns the session: restarting it now
    // would wipe the grid under the worker and end with a stale result.
    if (m_recovery_confirming.load()) { send_error(id, "busy", "confirm on Fuchey first"); return; }
    bool expected = false;
    if (!m_recovery_active && !m_busy.compare_exchange_strong(expected, true)) {
        send_error(id, "busy", "another request is pending");
        return;
    }
    m_recovery_active = true;
    m_rc->start(restore, n);
    recovery_post_view();
    recovery_reply_progress(id);
}

namespace {
// Restore waiting for B1: owns a copy of the phrase until it is wiped.
struct RestoreJob {
    UsbProtocol* self;
    uint32_t     id;
    std::string  phrase;
    bool         ble;
};
} // namespace

void UsbProtocol::cmd_recovery_tap(uint32_t id, cJSON* req) {
    if (m_recovery_confirming.load()) { send_error(id, "busy", "confirm on Fuchey first"); return; }
    if (!m_recovery_active || !m_rc->active()) { send_error(id, "no_session"); return; }
    cJSON* pos = cJSON_GetObjectItem(req, "pos");
    if (!pos || !cJSON_IsNumber(pos) || pos->valueint < 0 || pos->valueint > 8) {
        send_error(id, "bad_request", "pos 0..8");
        return;
    }
    switch (m_rc->tap(pos->valueint)) {
        case RecoveryController::TapStatus::STALE:
            // The user clicked while the screen still showed the previous grid.
            send_error(id, "not_ready", "Fuchey's screen was still updating");
            return;
        case RecoveryController::TapStatus::NO_SESSION:
            send_error(id, "no_session");
            return;
        default:
            break;
    }
    if (!m_rc->complete()) {
        recovery_post_view();
        recovery_reply_progress(id);
        return;
    }

    // All words entered: validate, then compare or restore.
    using R = RecoveryController::Result;
    std::string phrase = m_rc->phrase();
    auto wipe = [&phrase] { std::fill(phrase.begin(), phrase.end(), '\0'); phrase.clear(); };

    if (!Crypto::BIP39::validate(phrase)) {
        wipe();
        finish_recovery(id, R::BAD_CHECKSUM, "");
        return;
    }
    if (!m_rc->restore()) {
        bool match = false;
        R result = R::FAILED;
        if (m_core.matches_mnemonic(phrase, match) == WalletResult::OK) {
            result = match ? R::MATCH : R::MISMATCH;
        }
        wipe();
        finish_recovery(id, result, "");
        return;
    }

    // Restore: show the address on Fuchey and wait for a hardware B1 tap
    // (off the console task — the confirmation blocks up to 30 s).
    auto* job = new RestoreJob{this, id, std::move(phrase), m_from == Transport::Ble};
    m_recovery_confirming.store(true);
    if (xTaskCreate(restore_worker, "usb_restore", 8192, job, SIGN_WORKER_PRIO, nullptr) != pdPASS) {
        std::fill(job->phrase.begin(), job->phrase.end(), '\0');
        delete job;
        m_recovery_confirming.store(false);
        finish_recovery(id, R::FAILED, "");
    }
}

void UsbProtocol::restore_worker(void* arg) {
    auto* job = static_cast<RestoreJob*>(arg);
    UsbProtocol* self = job->self;
    bind_worker(job->ble);
    using R = RecoveryController::Result;
    R result = R::FAILED;
    std::string address;

    if (self->m_core.address_from_mnemonic(job->phrase, address) == WalletResult::OK) {
        cJSON* evt = cJSON_CreateObject();
        cJSON_AddNumberToObject(evt, "id", job->id);
        cJSON_AddStringToObject(evt, "event", "awaiting_confirmation");
        cJSON_AddStringToObject(evt, "address", address.c_str());
        cJSON_AddNumberToObject(evt, "timeout_ms", WalletManager::CONFIRM_TIMEOUT_MS);
        send(evt);

        Events::TxSummary summary{};
        summary.kind = Events::ConfirmKind::RESTORE_WALLET;
        snprintf(summary.recipient, sizeof(summary.recipient), "%s", address.c_str());
        const SignStatus st = self->m_manager.request_confirmation(summary,
                                                                   WalletManager::CONFIRM_TIMEOUT_MS);
        if (st == SignStatus::APPROVED) {
            result = self->m_core.import(job->phrase) == WalletResult::OK ? R::RESTORED : R::FAILED;
        } else {
            result = R::CANCELLED;      // rejected / timed out: nothing stored
            address.clear();
        }
    }
    std::fill(job->phrase.begin(), job->phrase.end(), '\0');
    const uint32_t id = job->id;
    delete job;
    self->m_recovery_confirming.store(false);
    self->finish_recovery(id, result, result == R::RESTORED ? address : "");
    unbind_worker();
    vTaskDelete(nullptr);
}

void UsbProtocol::finish_recovery(uint32_t id, RecoveryController::Result result,
                                  const std::string& address) {
    using R = RecoveryController::Result;
    m_rc->set_result(result);       // device shows the result (bad phrase: the words, for review)
    recovery_post_view();
    recovery_end();
    if (result == R::RESTORED && m_settings) m_settings->on_wallet_restored(address);

    static constexpr const char* NAMES[] = {
        "none", "match", "mismatch", "bad_checksum", "restored", "failed", "cancelled"};
    cJSON* obj = reply(id, true);
    cJSON_AddBoolToObject(obj, "done", true);
    cJSON_AddStringToObject(obj, "result", NAMES[static_cast<int>(result)]);
    if (!address.empty()) cJSON_AddStringToObject(obj, "address", address.c_str());
    send(obj);
}

void UsbProtocol::cmd_recovery_cancel(uint32_t id) {
    if (m_recovery_confirming.load()) {
        m_manager.cancel_pending();     // worker sees CANCELLED, stores nothing
        send(reply(id, true));
        return;
    }
    if (m_recovery_active) {
        m_rc->cancel();
        recovery_post_view();
        recovery_end();
    }
    send(reply(id, true));
}

// ─── Network switch (device-confirmed tier) ───────────────
// The app can only ASK. Fuchey shows "SWITCH NETWORK?" and applies it
// only after a hardware B1 tap (WalletManager::request_confirmation:
// console-injected buttons can reject but never approve).
namespace {
struct NetworkJob {
    UsbProtocol* self;
    uint32_t     id;
    bool         mainnet;
    bool         ble;
};
}

void UsbProtocol::cmd_set_network(uint32_t id, cJSON* req) {
    const char* net = str_field(req, "network");
    const bool to_mainnet = net && strcmp(net, "mainnet") == 0;
    if (!net || (!to_mainnet && strcmp(net, "devnet") != 0)) {
        send_error(id, "bad_request", "network devnet|mainnet");
        return;
    }
    if (to_mainnet == m_is_mainnet()) {
        cJSON* obj = reply(id, true);
        cJSON_AddStringToObject(obj, "network", net);
        cJSON_AddBoolToObject(obj, "changed", false);
        send(obj);
        return;
    }
    bool expected = false;
    if (!m_busy.compare_exchange_strong(expected, true)) {
        send_error(id, "busy", "another request is pending");
        return;
    }
    auto* job = new NetworkJob{this, id, to_mainnet, m_from == Transport::Ble};
    if (xTaskCreate(network_worker, "usb_net_task", 6144, job, SIGN_WORKER_PRIO, nullptr) != pdPASS) {
        delete job;
        m_busy.store(false);
        send_error(id, "failed", "out of memory");
    }
}

void UsbProtocol::network_worker(void* arg) {
    auto* job = static_cast<NetworkJob*>(arg);
    UsbProtocol* self = job->self;
    const uint32_t id = job->id;
    const bool mainnet = job->mainnet;
    bind_worker(job->ble);
    delete job;

    {
        cJSON* evt = cJSON_CreateObject();
        cJSON_AddNumberToObject(evt, "id", id);
        cJSON_AddStringToObject(evt, "event", "awaiting_confirmation");
        cJSON_AddStringToObject(evt, "network", mainnet ? "mainnet" : "devnet");
        cJSON_AddNumberToObject(evt, "timeout_ms", WalletManager::CONFIRM_TIMEOUT_MS);
        send(evt);
    }

    Events::TxSummary summary{};
    summary.kind = Events::ConfirmKind::NETWORK_SWITCH;
    summary.mainnet = mainnet;                       // the TARGET network
    const SignStatus st = self->m_manager.request_confirmation(summary,
                                                               WalletManager::CONFIRM_TIMEOUT_MS);
    if (st == SignStatus::APPROVED) {
        self->m_settings->set_network(mainnet);
        cJSON* obj = reply(id, true);
        cJSON_AddStringToObject(obj, "network", mainnet ? "mainnet" : "devnet");
        cJSON_AddBoolToObject(obj, "changed", true);
        send(obj);
    } else {
        const char* code = st == SignStatus::REJECTED  ? "rejected"
                         : st == SignStatus::CANCELLED ? "cancelled"
                         : st == SignStatus::TIMED_OUT ? "timeout"
                         : st == SignStatus::BUSY      ? "busy" : "failed";
        send_error(id, code, "network not changed");
    }
    unbind_worker();
    self->m_busy.store(false);
    vTaskDelete(nullptr);
}

// Release the "busy" lock for sessions the device already ended (B1,
// timeout) — otherwise an abandoned session would block signing.
void UsbProtocol::cleanup_finished_sessions() {
    if (m_recovery_active && m_rc && !m_rc->active() && !m_recovery_confirming.load()) {
        recovery_end();          // cancelled on the device (B1 / timeout)
    }
    if (m_create_active && m_create) {
        const auto st = m_create->stage();
        if (st == WalletCreateSession::Stage::CANCELLED || st == WalletCreateSession::Stage::FAILED ||
            st == WalletCreateSession::Stage::IDLE) {
            m_create_active = false;
            m_busy.store(false);
        }
    }
}

// ─── Create wallet (words shown on the device only) ───────
namespace {
const char* create_stage_name(WalletCreateSession::Stage s) {
    switch (s) {
        case WalletCreateSession::Stage::INTRO:     return "intro";
        case WalletCreateSession::Stage::WORDS:     return "words";
        case WalletCreateSession::Stage::VERIFY:    return "verify";
        case WalletCreateSession::Stage::VERIFIED:  return "verified";
        case WalletCreateSession::Stage::DONE:      return "done";
        case WalletCreateSession::Stage::CANCELLED: return "cancelled";
        case WalletCreateSession::Stage::FAILED:    return "failed";
        default:                                    return "idle";
    }
}
} // namespace

void UsbProtocol::create_reply_state(uint32_t id) {
    const auto v = m_create->view(false);           // no words, ever
    cJSON* obj = reply(id, true);
    cJSON_AddStringToObject(obj, "stage", create_stage_name(v.stage));
    cJSON_AddNumberToObject(obj, "total", v.total);
    cJSON_AddNumberToObject(obj, "page", v.page + 1);
    cJSON_AddNumberToObject(obj, "pages", v.pages);
    cJSON_AddNumberToObject(obj, "verify_n", v.verify_n);
    cJSON_AddNumberToObject(obj, "verify_total", WalletCreateSession::VERIFY_COUNT);
    cJSON_AddNumberToObject(obj, "verify_word", v.verify_word);
    cJSON_AddBoolToObject(obj, "wrong", v.wrong);
    if (v.address[0]) cJSON_AddStringToObject(obj, "address", v.address);
    send(obj);
}

static void post_create_changed() {
    Events::Event evt{};
    evt.type = Events::EventType::UI_WALLET_CREATE;
    Events::post(Events::g_ui_queue, evt, pdMS_TO_TICKS(50));
}

void UsbProtocol::cmd_wallet_create_start(uint32_t id, cJSON* req) {
    if (m_core.get_address().has_value()) {
        send_error(id, "wallet_exists", "this Fuchey already has a wallet");
        return;
    }
    cJSON* words = cJSON_GetObjectItem(req, "words");
    const int n = (words && cJSON_IsNumber(words)) ? words->valueint : 12;
    if (n != 12 && n != 24) { send_error(id, "bad_request", "words 12|24"); return; }
    bool expected = false;
    if (!m_create_active && !m_busy.compare_exchange_strong(expected, true)) {
        send_error(id, "busy", "another request is pending");
        return;
    }
    m_create->reset_if_terminal();
    if (!m_create->begin(n)) {
        m_create_active = false;
        m_busy.store(false);
        send_error(id, "failed", "could not generate words");
        return;
    }
    m_create_active = true;
    post_create_changed();
    create_reply_state(id);
}

void UsbProtocol::cmd_wallet_create_state(uint32_t id) {
    create_reply_state(id);
}

void UsbProtocol::cmd_wallet_create_tap(uint32_t id, cJSON* req) {
    if (!m_create_active) { send_error(id, "no_session"); return; }
    cJSON* pos = cJSON_GetObjectItem(req, "pos");
    if (!pos || !cJSON_IsNumber(pos) || pos->valueint < 0 || pos->valueint > 8) {
        send_error(id, "bad_request", "pos 0..8");
        return;
    }
    m_create->tap(pos->valueint);
    if (m_create->stage() == WalletCreateSession::Stage::VERIFIED) {
        // Confirmed: only now is anything stored.
        std::string phrase = m_create->phrase_if_verified();
        const bool ok = !phrase.empty() && m_core.import(phrase) == WalletResult::OK;
        std::fill(phrase.begin(), phrase.end(), '\0');
        phrase.clear();
        const std::string address = ok ? m_core.get_address().value_or("") : "";
        m_create->finish(ok, address);
        m_create_active = false;
        m_busy.store(false);
        if (ok && m_settings) m_settings->on_wallet_restored(address);
    }
    post_create_changed();
    create_reply_state(id);
}

void UsbProtocol::cmd_wallet_create_cancel(uint32_t id) {
    if (m_create_active) {
        m_create->cancel();
        m_create_active = false;
        m_busy.store(false);
        post_create_changed();
    }
    send(reply(id, true));
}

void UsbProtocol::cmd_cancel(uint32_t id) {
    cJSON* obj = reply(id, true);
    cJSON_AddBoolToObject(obj, "cancelled", m_manager.cancel_pending());
    send(obj);
}

void UsbProtocol::cmd_sign_tx(uint32_t id, cJSON* req) {
    cJSON* msg_item = cJSON_GetObjectItem(req, "msg");
    cJSON* net_item = cJSON_GetObjectItem(req, "network");
    if (!msg_item || !cJSON_IsString(msg_item) || !net_item || !cJSON_IsString(net_item)) {
        send_error(id, "bad_request", "need msg (base64) and network");
        return;
    }

    // The app must be talking about the same cluster the device shows.
    const bool want_mainnet = strcmp(net_item->valuestring, "mainnet") == 0;
    if ((!want_mainnet && strcmp(net_item->valuestring, "devnet") != 0) ||
        want_mainnet != m_is_mainnet()) {
        send_error(id, "network_mismatch", m_is_mainnet() ? "device is on mainnet"
                                                          : "device is on devnet");
        return;
    }

    auto* job = new SignJob{this, id, {}, m_from == Transport::Ble};
    if (!Crypto::Base64::decode(msg_item->valuestring, job->message) ||
        job->message.empty() || job->message.size() > MAX_TX_BYTES) {
        delete job;
        send_error(id, "bad_request", "msg must be base64, 1..1232 bytes");
        return;
    }

    bool expected = false;
    if (!m_busy.compare_exchange_strong(expected, true)) {
        delete job;
        send_error(id, "busy", "a signature request is already pending");
        return;
    }

    if (xTaskCreate(sign_worker, "usb_sign_task", SIGN_WORKER_STACK, job,
                    SIGN_WORKER_PRIO, nullptr) != pdPASS) {
        m_busy.store(false);
        delete job;
        send_error(id, "sign_failed", "out of memory");
    }
}

// ─── Signing worker ───────────────────────────────────────
void UsbProtocol::sign_worker(void* arg) {
    auto* job = static_cast<SignJob*>(arg);
    UsbProtocol* self = job->self;
    bind_worker(job->ble);
    self->run_sign(*job);
    delete job;
    unbind_worker();
    self->m_busy.store(false);
    vTaskDelete(nullptr);
}

void UsbProtocol::run_sign(SignJob& job) {
    auto pubkey = m_core.get_pubkey();
    if (!pubkey) {
        send_error(job.id, "no_wallet");
        return;
    }

    // Pre-parse so the app gets a precise error immediately and can mirror
    // the device screen. WalletManager parses again before signing.
    TxParser::ParsedTransfer parsed{};
    auto perr = TxParser::parse_transfer(job.message, *pubkey, parsed);
    if (perr != TxParser::ParseError::OK) {
        send_error(job.id, "unsupported_tx", TxParser::error_to_string(perr));
        return;
    }

    // Fresh SOL/USD rate for the on-device USD figures (display only).
    const bool price_live = m_price.update_now();
    SignContext ctx{};
    ctx.mainnet    = m_is_mainnet();
    ctx.sol_usd    = m_price.has_data() ? m_price.get_sol_usd() : 0.0f;
    ctx.price_live = price_live;

    {
        char amount[24], fee[16];
        TxParser::format_units(parsed.amount, parsed.decimals, amount, sizeof(amount));
        TxParser::format_units(parsed.fee_lamports, 9, fee, sizeof(fee));
        const Crypto::PubKey& shown = parsed.creates_token_account ? parsed.owner
                                                                   : parsed.destination;
        std::string to = Crypto::Base58::pubkey_to_address(
            std::span<const uint8_t, 32>(shown.data(), 32));

        cJSON* evt = cJSON_CreateObject();
        cJSON_AddNumberToObject(evt, "id", job.id);
        cJSON_AddStringToObject(evt, "event", "awaiting_confirmation");
        cJSON_AddStringToObject(evt, "asset", parsed.asset == TxParser::Asset::SOL ? "SOL" : "USDC");
        cJSON_AddStringToObject(evt, "amount", amount);
        cJSON_AddStringToObject(evt, "fee", fee);
        cJSON_AddStringToObject(evt, "to", to.c_str());
        cJSON_AddNumberToObject(evt, "timeout_ms", WalletManager::CONFIRM_TIMEOUT_MS);
        if (parsed.creates_token_account) {
            char rent[16];
            TxParser::format_units(parsed.rent_lamports, 9, rent, sizeof(rent));
            cJSON_AddBoolToObject(evt, "creates_account", true);
            cJSON_AddStringToObject(evt, "rent", rent);
        }
        send(evt);
    }

    ESP_LOGI(TAG, "sign_tx #%lu: waiting for B1 on the device", static_cast<unsigned long>(job.id));
    SignResult res = m_manager.sign_transaction(job.message, ctx);

    if (res.status == SignStatus::SIGNED) {
        std::string sig = Crypto::Base64::encode(
            std::span<const uint8_t>(res.signature.data(), res.signature.size()));
        cJSON* obj = reply(job.id, true);
        cJSON_AddStringToObject(obj, "sig", sig.c_str());
        send(obj);
        return;
    }

    const char* code = "sign_failed";
    switch (res.status) {
        case SignStatus::REJECTED:         code = "rejected";         break;
        case SignStatus::CANCELLED:        code = "cancelled";        break;
        case SignStatus::TIMED_OUT:        code = "timeout";          break;
        case SignStatus::UNSUPPORTED_TX:   code = "unsupported_tx";   break;
        case SignStatus::NETWORK_MISMATCH: code = "network_mismatch"; break;
        case SignStatus::BUSY:             code = "busy";             break;
        case SignStatus::NO_WALLET:        code = "no_wallet";        break;
        default:                                                      break;
    }
    send_error(job.id, code, res.status == SignStatus::UNSUPPORTED_TX
                                 ? TxParser::error_to_string(res.parse_error)
                                 : WalletManager::status_to_string(res.status));
}

// ─── Wardrobe (settings tier: cosmetic data, never keys or signing) ───
// Items are FWR1 files built by the app from the marketplace catalogue;
// the device only checks they are well formed before drawing them.
namespace {
constexpr size_t MAX_ITEM_CHUNK = 1024;   // base64 1368 chars: well inside a line

} // namespace

void UsbProtocol::cmd_item_begin(uint32_t id, cJSON* req) {
    if (m_busy.load()) { send_error(id, "busy", "a signature request is pending"); return; }
    const char* item = str_field(req, "item");
    const char* character = str_field(req, "character");   // optional: default the Yeti
    cJSON* size = cJSON_GetObjectItem(req, "size");
    cJSON* crc  = cJSON_GetObjectItem(req, "crc");
    if (!item || !cJSON_IsNumber(size) || !cJSON_IsNumber(crc) || size->valuedouble < 1 ||
        crc->valuedouble < 0 || crc->valuedouble > 4294967295.0) {
        send_error(id, "bad_request", "need item, size, crc (u32)");
        return;
    }
    const auto e = item_store().begin(item, static_cast<size_t>(size->valuedouble),
                                      static_cast<uint32_t>(crc->valuedouble), character);
    if (e != ItemStore::Err::OK) { send_error(id, ItemStore::err_name(e)); return; }
    cJSON* obj = reply(id, true);
    cJSON_AddNumberToObject(obj, "chunk", MAX_ITEM_CHUNK);
    send(obj);
}

void UsbProtocol::cmd_item_chunk(uint32_t id, cJSON* req, const char* field) {
    const char* item = str_field(req, field);
    const char* data = str_field(req, "data");
    cJSON* seq = cJSON_GetObjectItem(req, "seq");
    std::vector<uint8_t> bytes;
    if (!item || !data || !cJSON_IsNumber(seq) || seq->valuedouble < 0 ||
        !Crypto::Base64::decode(data, bytes) || bytes.empty() || bytes.size() > MAX_ITEM_CHUNK) {
        send_error(id, "bad_request", "need item/char, seq, data (base64, 1..1024 bytes)");
        return;
    }
    const auto e = item_store().chunk(item, static_cast<uint32_t>(seq->valuedouble),
                                      bytes.data(), bytes.size());
    if (e != ItemStore::Err::OK) { send_error(id, ItemStore::err_name(e)); return; }
    send(reply(id, true));
}

void UsbProtocol::cmd_item_end(uint32_t id, cJSON* req, const char* field) {
    const char* item = str_field(req, field);
    if (!item) { send_error(id, "bad_request", "need item/char"); return; }
    const auto e = item_store().end(item);
    if (e != ItemStore::Err::OK) { send_error(id, ItemStore::err_name(e)); return; }
    cJSON* obj = reply(id, true);
    cJSON_AddStringToObject(obj, field, item);
    send(obj);
}

void UsbProtocol::cmd_item_list(uint32_t id, cJSON* req) {
    const char* character = str_field(req, "character");   // optional: default the Yeti
    if (!ItemStore::valid_character(character)) { send_error(id, "bad_id", "character"); return; }
    std::vector<ItemStore::Info> items;
    if (!item_store().list(items, character)) {
        send_error(id, ItemStore::err_name(ItemStore::Err::NOT_MOUNTED));
        return;
    }
    size_t used = 0, total = 0;
    item_store().usage(used, total);
    cJSON* obj = reply(id, true);
    cJSON* arr = cJSON_AddArrayToObject(obj, "items");
    for (const auto& it : items) {
        cJSON* e = cJSON_CreateObject();
        cJSON_AddStringToObject(e, "id", it.id.c_str());
        cJSON_AddStringToObject(e, "slot", WEAR_SLOTS[it.slot]);
        cJSON_AddNumberToObject(e, "z", it.z);
        cJSON_AddNumberToObject(e, "bytes", it.bytes);
        cJSON_AddNumberToObject(e, "crc", it.crc);
        cJSON_AddItemToArray(arr, e);
    }
    cJSON_AddNumberToObject(obj, "used", static_cast<double>(used));
    cJSON_AddNumberToObject(obj, "total", static_cast<double>(total));
    send(obj);
}

void UsbProtocol::cmd_item_delete(uint32_t id, cJSON* req) {
    if (m_busy.load()) { send_error(id, "busy", "a signature request is pending"); return; }
    const char* item = str_field(req, "item");
    const char* character = str_field(req, "character");   // optional: default the Yeti
    if (!item) { send_error(id, "bad_request", "need item"); return; }
    if (!ItemStore::valid_character(character)) { send_error(id, "bad_id", "character"); return; }
    wardrobe().unequip_item(item, character);   // never draw a deleted item
    const auto e = item_store().remove(item, character);
    if (e != ItemStore::Err::OK && e != ItemStore::Err::NOT_FOUND) { send_error(id, ItemStore::err_name(e)); return; }
    cJSON* obj = reply(id, true);
    cJSON_AddBoolToObject(obj, "existed", e == ItemStore::Err::OK);
    send(obj);
}

// ─── Character packs (FCP1: home-screen art for a character other than
// the built-in Yeti). Same chunked upload as items, just bigger files.
void UsbProtocol::cmd_char_begin(uint32_t id, cJSON* req) {
    if (m_busy.load()) { send_error(id, "busy", "a signature request is pending"); return; }
    const char* ch = str_field(req, "char");
    cJSON* size = cJSON_GetObjectItem(req, "size");
    cJSON* crc  = cJSON_GetObjectItem(req, "crc");
    if (!ch || !cJSON_IsNumber(size) || !cJSON_IsNumber(crc) || size->valuedouble < 1 ||
        crc->valuedouble < 0 || crc->valuedouble > 4294967295.0) {
        send_error(id, "bad_request", "need char, size, crc (u32)");
        return;
    }
    const auto e = item_store().begin_pack(ch, static_cast<size_t>(size->valuedouble),
                                           static_cast<uint32_t>(crc->valuedouble));
    if (e != ItemStore::Err::OK) { send_error(id, ItemStore::err_name(e)); return; }
    cJSON* obj = reply(id, true);
    cJSON_AddNumberToObject(obj, "chunk", MAX_ITEM_CHUNK);
    send(obj);
}

void UsbProtocol::cmd_char_list(uint32_t id) {
    std::vector<ItemStore::Info> packs;
    if (!item_store().list_packs(packs)) {
        send_error(id, ItemStore::err_name(ItemStore::Err::NOT_MOUNTED));
        return;
    }
    cJSON* obj = reply(id, true);
    cJSON_AddStringToObject(obj, "active", wardrobe().character().c_str());
    cJSON* arr = cJSON_AddArrayToObject(obj, "chars");
    for (const auto& p : packs) {
        cJSON* e = cJSON_CreateObject();
        cJSON_AddStringToObject(e, "id", p.id.c_str());
        cJSON_AddNumberToObject(e, "bytes", p.bytes);
        cJSON_AddNumberToObject(e, "crc", p.crc);
        cJSON_AddItemToArray(arr, e);
    }
    send(obj);
}

void UsbProtocol::cmd_char_delete(uint32_t id, cJSON* req) {
    if (m_busy.load()) { send_error(id, "busy", "a signature request is pending"); return; }
    const char* ch = str_field(req, "char");
    if (!ch) { send_error(id, "bad_request", "need char"); return; }
    if (wardrobe().character() == ch) wardrobe().set_character(ItemStore::BUILTIN);   // back to the Yeti
    const auto e = item_store().remove_pack(ch);
    if (e != ItemStore::Err::OK && e != ItemStore::Err::NOT_FOUND) { send_error(id, ItemStore::err_name(e)); return; }
    cJSON* obj = reply(id, true);
    cJSON_AddBoolToObject(obj, "existed", e == ItemStore::Err::OK);
    send(obj);
}

void UsbProtocol::cmd_get_settings(uint32_t id) {
    cJSON* obj = reply(id, true);
    cJSON* set = cJSON_AddObjectToObject(obj, "settings");
    // The character on screen; the wear.* keys below are its look.
    cJSON_AddStringToObject(set, "character", wardrobe().character().c_str());
    for (int i = 0; i < WEAR_SLOT_COUNT; ++i) {
        char key[24];
        snprintf(key, sizeof(key), "wear.%s", WEAR_SLOTS[i]);
        const std::string worn = wardrobe().worn(i);
        cJSON_AddStringToObject(set, key, worn.empty() ? "none" : worn.c_str());
    }
    cJSON* arr = cJSON_AddArrayToObject(set, "linked_wallets");
    for (const auto& a : wardrobe().linked_wallets()) {
        cJSON_AddItemToArray(arr, cJSON_CreateString(a.c_str()));
    }
    send(obj);
}

void UsbProtocol::cmd_set_setting(uint32_t id, cJSON* req) {
    if (m_busy.load()) { send_error(id, "busy", "a signature request is pending"); return; }
    const char* key = str_field(req, "key");
    cJSON* value = cJSON_GetObjectItem(req, "value");
    if (!key || !value) { send_error(id, "bad_request", "need key and value"); return; }

    if (strncmp(key, "wear.", 5) == 0) {
        const int slot = wear_slot_from_name(key + 5);
        const char* v = cJSON_IsString(value) ? value->valuestring : nullptr;
        if (slot < 0 || !v) { send_error(id, "bad_request", "wear.<slot> = item id | none"); return; }
        const bool off = v[0] == '\0' || strcmp(v, "none") == 0;
        if (!off) {
            // Only installed items whose own slot matches can be worn there.
            // (installed for the character on screen: wear.* is always its look)
            WearItem item;
            if (!item_store().load(v, item, wardrobe().character().c_str())) {
                send_error(id, "not_installed", v);
                return;
            }
            if (item.slot != slot) { send_error(id, "wrong_slot", WEAR_SLOTS[item.slot]); return; }
        }
        if (!wardrobe().set_worn(slot, off ? "none" : v)) { send_error(id, "failed", "could not save"); return; }
        send(reply(id, true));
        return;
    }

    if (strcmp(key, "character") == 0) {
        const char* v = cJSON_IsString(value) ? value->valuestring : nullptr;
        if (!v || !WearItem::valid_id(v)) { send_error(id, "bad_request", "character = yeti | pack id"); return; }
        if (!ItemStore::is_builtin(v)) {
            // Only a pack that is installed and loads cleanly goes on screen.
            CharacterPack pack;
            if (!item_store().load_pack(v, pack)) { send_error(id, "not_installed", v); return; }
        }
        if (!wardrobe().set_character(v)) { send_error(id, "failed", "could not save"); return; }
        send(reply(id, true));
        return;
    }

    if (strcmp(key, "linked_wallets") == 0) {
        if (!cJSON_IsArray(value) || cJSON_GetArraySize(value) > static_cast<int>(Wardrobe::MAX_WALLETS)) {
            send_error(id, "bad_request", "linked_wallets = [base58 address, ...] (max 8)");
            return;
        }
        std::vector<std::string> list;
        cJSON* it = nullptr;
        cJSON_ArrayForEach(it, value) {
            if (!cJSON_IsString(it) || !Wardrobe::valid_address(it->valuestring)) {
                send_error(id, "bad_request", "not a base58 address");
                return;
            }
            if (std::find(list.begin(), list.end(), it->valuestring) == list.end()) {
                list.emplace_back(it->valuestring);
            }
        }
        if (!wardrobe().set_linked_wallets(list)) { send_error(id, "failed", "could not save"); return; }
        send(reply(id, true));
        return;
    }

    send_error(id, "unknown_key", key);
}

} // namespace Fuchey
