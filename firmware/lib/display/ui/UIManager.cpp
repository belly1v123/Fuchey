// ============================================================
// Fuchey — UIManager.cpp
// UI state machine, OLED rendering, and setup wizard.
// ============================================================

#include "UIManager.hpp"
#include "Animations.hpp"
#include "SpritePlayer.hpp"
#include "YetiIdle96.hpp"
#include "DndAnim.hpp"
#include "HappyAnim.hpp"
#include "HeadAnchors.hpp"
#include "FairPass.hpp"
#include "PassDesign.hpp"
#include "PassBlurTop.hpp"
#include "WeatherIcons.hpp"
#include "WalletInfoIcon.hpp"
#include "ViewBalanceIcon.hpp"
#include "QrIcon.hpp"
#include "SolPriceIcon.hpp"
#include "SolanaPixelArt.hpp"
#include "PomodoroIcon.hpp"
#include "BadgeIcon.hpp"
#include "BleHidIcon.hpp"
#include "HidIcons.hpp"
#include "BalanceSolIcon.hpp"
#include "BalanceUsdcIcon.hpp"
#include "FreeSans9pt7b.h"
#include "FreeMonoBold12pt7b.h"
#include "esp_heap_caps.h"
#include "FreeSansBold9pt7b.h"
#include "FreeSerifBold9pt7b.h"
#include "PoppinsRegular9pt7b.h"
#include "PoppinsBold9pt7b.h"
#include "../../config/Config.hpp"
#include "../../wearables/ItemStore.hpp"
#include "../../wearables/Wardrobe.hpp"
#include "../../buttons/ButtonDriver.hpp"
#include "../../led_indicator/LedIndicator.hpp"
#include "../../price/PriceService.hpp"
#include "esp_log.h"
#include "esp_timer.h"
#include "../../wallet/WalletCore.hpp"
#include "blehid_remote.h"
#include "blelink.h"
#include "nvs.h"
#include <algorithm>
#include <cstdio>
#include <cstring>
#include <time.h>
extern "C" {
#include "qrcodegen.h"
}

namespace Fuchey {

namespace {
// Media Remote Bluetooth switch (defined next to the remote code below).
bool hid_bt_saved_on();
void hid_bt_save(bool on);
} // namespace

static constexpr const char* TAG = "UIManager";

// Happy mood (money received): the generated frames at 8 fps, looping
// for as long as Behaviour keeps the mood (Behaviour::kHappyMs).
static const SpriteAnim kHappyClip = {
    HappyAnim_data, HappyAnim.w, HappyAnim.h, HappyAnim.frames, 8, true,
};

// Extended palette (RGB565) for a richer TFT look — the built-in set only
// has white/black/red/green/yellow/blue.
inline constexpr Color TFT_CYAN   = 0x07FF;
inline constexpr Color TFT_GRAY   = 0x8410;
inline constexpr Color TFT_ORANGE = 0xFD20;
inline constexpr Color TFT_SILVER = 0xC618; // light gray body text
inline constexpr Color TFT_NAVY   = 0x10A2; // dark command-pill fill

namespace {
// ─── Setup-screen GFX helpers (Poppins mix, all size 1) ────
void gfx_centered(Display& d, int y, std::string_view t,
                  const GFXfont* f, Color c) {
    int w = 0, h = 0;
    d.gfx_text_bounds(t, f, 1, &w, &h);
    d.draw_gfx_text((Display::WIDTH - w) / 2, y, t, f, 1, c);
}

// Centered command pill: cyan-on-navy by default, auto-measured + padded.
void command_pill(Display& d, int y, std::string_view t,
                  const GFXfont* f, Color fg, Color bg = TFT_NAVY) {
    int w = 0, h = 0;
    d.gfx_text_bounds(t, f, 1, &w, &h);
    constexpr int kPadX = 8, kPadTop = 5, kPadBot = 5;
    const int px = (Display::WIDTH - w) / 2 - kPadX;
    d.fill_rect(px, y - kPadTop, w + 2 * kPadX, h + kPadTop + kPadBot, bg);
    d.draw_gfx_text((Display::WIDTH - w) / 2, y, t, f, 1, fg);
}

// Trim text with "..." until it fits max_w (for user data like SSIDs).
std::string fit_gfx(Display& d, std::string_view t,
                    const GFXfont* f, int max_w) {
    int w = 0, h = 0;
    d.gfx_text_bounds(t, f, 1, &w, &h);
    if (w <= max_w) return std::string(t);
    std::string head(t);
    while (!head.empty()) {
        head.pop_back();
        std::string cand = head + "...";
        d.gfx_text_bounds(cand, f, 1, &w, &h);
        if (w <= max_w) return cand;
    }
    return "...";
}

void setup_header(Display& d) {
    gfx_centered(d, 8, "First Boot Setup", &PoppinsBold9pt7b, Colors::WHITE);
    d.draw_hline(0, 30, Display::WIDTH, TFT_GRAY);
}

// Open-Meteo (WMO) weathercode -> home icon (30x32 RGB565, null = no data yet).
const SpritePixel* home_weather_bits(uint8_t code) {
    switch (code) {
        case 0:  return image_weather_sunny_bits;         // clear sky
        case 1:
        case 2:  return image_weather_partly_sunny_bits;  // mainly clear / partly cloudy
        case 3:
        case 45:
        case 48: return image_weather_cloud_bits;         // overcast / fog
        case 95:
        case 96:
        case 99: return image_weather_thunder_bits;       // thunderstorm (± hail)
        default:
            if (code > 99) return nullptr;                // 255 = unknown
            return image_weather_rain_bits;               // drizzle / rain / showers / snow
    }
}
} // namespace

UIManager::UIManager(Display& display) : m_display(display) {}

void UIManager::set_price_service(PriceService* ps) {
    m_price_service = ps;
    if (m_price_service) {
        // Non-blocking sync of the latest cached market data (no HTTP here;
        // PriceService fetches on its own task). Until the first successful
        // fetch, keep the -1 sentinel so the screen shows placeholders.
        m_sol_price = m_price_service->has_data() ? m_price_service->get_sol_usd() : -1.0f;
        m_sol_high_24h = m_price_service->get_high_24h();
        m_sol_low_24h = m_price_service->get_low_24h();
        m_sol_change_pct = m_price_service->get_change_pct_24h();
    }
}

bool UIManager::init() {
    m_last_idle_cycle_ms = static_cast<uint32_t>(esp_timer_get_time() / 1000);
    ESP_LOGI(TAG, "UIManager initialized");
    return true;
}

void UIManager::set_screen(UIScreen screen) {
    // Stop BLE HID when leaving its screen (stop-on-exit: frees BT RAM,
    // avoids WiFi contention). Entering MENU_MAIN/HOME via go_back() lands here.
    if (m_current_screen == UIScreen::HID_REMOTE && screen != UIScreen::HID_REMOTE) {
        hid_bt_stop(); // also gives the Bluetooth stack back to the app link
    }
    if (m_current_screen == UIScreen::BLE_LINK && screen != UIScreen::BLE_LINK) {
        blelink_close_pairing();   // pair mode only while this screen is open
        m_ble_forget_armed_until_ms = 0;
    }
    m_current_screen = screen;
    if (screen == UIScreen::BLE_LINK) {
        m_ble_index = 0;
        m_ble_forget_armed_until_ms = 0;
        m_ble_msg_until_ms = 0;
        m_ble_bonds = blelink_bond_count();
        (void)blelink_take_pair_result();   // forget stale outcomes
    }
    if (screen == UIScreen::HID_REMOTE) {
        m_hid_connected = blehid_is_connected();
        m_hid_on = hid_bt_saved_on();
        // Bluetooth off: open on the switch row so one B2 turns it on.
        m_hid_index = m_hid_on ? 0 : 3;
        if (m_hid_on && !hid_bt_start()) {
            ESP_LOGE(TAG, "[HID] BT init failed — showing Bluetooth OFF");
            m_hid_on = false;
            m_hid_index = 3;
        }
    }
    if (screen == UIScreen::MENU_MAIN) {
        m_menu_anim_last_ms = static_cast<uint32_t>(esp_timer_get_time() / 1000);
        // No in-flight slide when (re-)entering the menu.
        m_menu_prev_index = -1;
    }
    if (screen == UIScreen::POMODORO_VIEW) {
        // Fresh setup session on every entry; countdown/buzzer state resets.
        m_pomo.reset();
        m_pomo_holding = false;
        m_pomo_last_sec = UINT32_MAX;
    }
    if (screen == UIScreen::HOME) {
        m_home_started = false;
        m_home_chrome = false;
        m_home_last_frame = 255;
        m_home_last_minute = -2;
        m_home_tx = m_home_ty = m_home_tw = m_home_th = 0;
    }
    if (screen == UIScreen::IDLE_PRICE && m_price_service) {
        // Sync cached market data on entry (no blocking HTTP on UI task).
        m_sol_price = m_price_service->has_data() ? m_price_service->get_sol_usd() : -1.0f;
        m_sol_high_24h = m_price_service->get_high_24h();
        m_sol_low_24h = m_price_service->get_low_24h();
        m_sol_change_pct = m_price_service->get_change_pct_24h();
        // Silently refresh in the background so the screen populates by
        // itself (no serial `p` needed). Non-blocking: only wakes the price
        // task. Throttled to one request per 15s against rapid re-entry.
        const uint32_t now_ms = static_cast<uint32_t>(esp_timer_get_time() / 1000);
        if (m_price_req_last_ms == 0 || now_ms - m_price_req_last_ms >= 15000) {
            m_price_req_last_ms = now_ms;
            m_price_service->request_update();
        }
    }
    request_redraw();
}

// ─── Idle screen cycling ──────────────────────────────────
void UIManager::cycle_idle_screen() {
    uint32_t now = static_cast<uint32_t>(esp_timer_get_time() / 1000);
    if (now - m_last_idle_cycle_ms >= Timing::IDLE_SCREEN_CYCLE_MS) {
        m_last_idle_cycle_ms = now;
        switch (m_current_screen) {
            case UIScreen::HOME:         break; // home is the only idle screen
            case UIScreen::IDLE_WEATHER:
            case UIScreen::IDLE_PRICE:
            case UIScreen::IDLE_MESSAGE: set_screen(UIScreen::HOME); break; // retired; park on HOME
            default: break; // Stay on active wallet/menu screens
        }
        // Note: set_screen() (not direct assignment) so per-screen entry
        // state resets — e.g. HOME must fully repaint its background chrome
        // instead of resuming incremental window flushes over a stale frame.
        request_redraw();
    }
}

// ─── Event processing ─────────────────────────────────────
void UIManager::process_event(const Events::Event& evt) {
    request_redraw();
    switch (evt.type) {
        case Events::EventType::WIFI_GOT_IP:
            ESP_LOGI(TAG, "WIFI_GOT_IP received — advancing setup stage");
            m_wifi_up = true;
            on_wifi_got_ip();
            break;

        case Events::EventType::WIFI_DISCONNECTED:
            m_wifi_up = false;
            break;

        case Events::EventType::WEATHER_UPDATED:
            m_weather_temp = evt.data.weather.temp_celsius;
            m_weather_code = evt.data.weather.weather_code;
            m_weather_city = evt.data.weather.city;
            ESP_LOGI(TAG, "Weather updated: %.1f C code %u in %s",
                     m_weather_temp, m_weather_code, m_weather_city.c_str());
            break;

        case Events::EventType::PRICE_UPDATED:
            m_sol_price = evt.data.price.sol_usd;
            m_sol_high_24h = evt.data.price.high_24h;
            m_sol_low_24h = evt.data.price.low_24h;
            m_sol_change_pct = evt.data.price.change_pct_24h;
            ESP_LOGI(TAG, "SOL price updated: $%.2f hi=%.2f lo=%.2f chg=%+.2f%%",
                     m_sol_price, m_sol_high_24h, m_sol_low_24h, m_sol_change_pct);
            if (m_current_screen == UIScreen::IDLE_PRICE) {
                // Fresh data just landed while the user is reading it —
                // restart the hub-timeout window so the screen isn't yanked
                // away mid-read (console `p` doesn't count as button activity).
                m_last_idle_cycle_ms = static_cast<uint32_t>(esp_timer_get_time() / 1000);
            }
            break;

        case Events::EventType::BALANCE_UPDATED:
            m_bal_sol = evt.data.balance.sol;
            m_bal_usdc = evt.data.balance.usdc;
            m_bal_ok = evt.data.balance.ok;
            m_bal_fetched = true;
            m_bal_fetching = false;
            ESP_LOGI(TAG, "Balance updated: %.4f SOL ($%.2f USDC) ok=%d",
                     m_bal_sol, m_bal_usdc, m_bal_ok);
            break;

        case Events::EventType::FUNDS_RECEIVED: {
            const uint32_t now = static_cast<uint32_t>(esp_timer_get_time() / 1000);
            ESP_LOGI(TAG, "Funds received: +%.9f SOL, +%.6f USDC",
                     evt.data.funds.sol, evt.data.funds.usdc);
            m_behaviour.on_funds_received(now);
            m_bal_fetched = false;   // cached balance is stale now
            // Two short chirps, unless DND is on or Pomodoro owns the buzzer.
            if (m_buzzer && !m_dnd_mode && !m_buzz.is_active()) {
                m_buzz.start(now, *m_buzzer, 2, 90, 90);
            }
            break;
        }

        case Events::EventType::TX_REQUEST:
            m_confirm = evt.data.confirm;
            m_confirm.asset[sizeof(m_confirm.asset) - 1] = '\0';
            m_confirm.amount[sizeof(m_confirm.amount) - 1] = '\0';
            m_confirm.fee[sizeof(m_confirm.fee) - 1] = '\0';
            m_confirm.recipient[sizeof(m_confirm.recipient) - 1] = '\0';
            m_confirm.rent[sizeof(m_confirm.rent) - 1] = '\0';
            m_tx_pending_accept = false;
            m_tx_press_start_ms = 0;
            m_erase_hold_start_ms = 0;
            ESP_LOGI(TAG, "Confirm request #%lu received — showing confirmation",
                     static_cast<unsigned long>(m_confirm.request_id));
            set_screen(UIScreen::TX_CONFIRM);
            break;

        case Events::EventType::UI_RECOVERY_VIEW:
            if (m_rc) {
                const auto v = m_rc->view(false);
                if (v.result != RecoveryController::Result::NONE) {
                    m_recovery_ms = static_cast<uint32_t>(esp_timer_get_time() / 1000);
                }
                if (m_current_screen != UIScreen::TX_CONFIRM &&
                    (v.active || v.result != RecoveryController::Result::NONE)) {
                    if (m_current_screen != UIScreen::RECOVERY) set_screen(UIScreen::RECOVERY);
                } else if (m_current_screen == UIScreen::RECOVERY) {
                    set_screen(UIScreen::HOME);
                }
            }
            break;

        case Events::EventType::UI_WALLET_CREATE:
            if (m_create && m_current_screen != UIScreen::TX_CONFIRM) {
                using St = WalletCreateSession::Stage;
                const St st = m_create->stage();
                if (st == St::INTRO || st == St::WORDS || st == St::VERIFY) {
                    if (m_current_screen != UIScreen::WALLET_CREATE) set_screen(UIScreen::WALLET_CREATE);
                } else if (st == St::DONE || st == St::FAILED || st == St::CANCELLED) {
                    if (m_current_screen != UIScreen::WALLET_CREATE) set_screen(UIScreen::WALLET_CREATE);
                    m_create_result_ms = static_cast<uint32_t>(esp_timer_get_time() / 1000);
                }
            }
            break;

        case Events::EventType::UI_SHOW_ADDRESS:
            // Companion app "Show on Fuchey": read-only, never interrupts a
            // pending confirmation or the first-boot setup. UsbProtocol has
            // already checked a wallet exists; render_wallet_qr() loads the
            // address itself (the cache is empty after a normal boot).
            if (!m_setup_needed &&
                m_current_screen != UIScreen::TX_CONFIRM) {
                ESP_LOGI(TAG, "Screen: WALLET_QR (companion show_address)");
                m_last_idle_cycle_ms = static_cast<uint32_t>(esp_timer_get_time() / 1000);
                set_screen(UIScreen::WALLET_QR);
            }
            break;

        case Events::EventType::TX_REJECTED:
            // WalletManager gave up on this request (timeout): leave the screen.
            if (m_current_screen == UIScreen::TX_CONFIRM &&
                evt.data.u32 == m_confirm.request_id) {
                ESP_LOGW(TAG, "Confirm request #%lu cancelled", static_cast<unsigned long>(evt.data.u32));
                m_tx_pending_accept = false;
                set_screen(UIScreen::HOME);
            }
            break;

        case Events::EventType::TX_BROADCAST_OK:
        case Events::EventType::TX_BROADCAST_FAIL: {
            m_tx_result_ok = (evt.type == Events::EventType::TX_BROADCAST_OK);
            m_tx_result_amount_cents = evt.data.tx.amount_cents;

            // Parse tx_data: "ASSET:amount_str:recipient" or "error message|recipient" or "error message"
            const char* data = reinterpret_cast<const char*>(evt.data.tx.tx_data);
            const char* bar = strchr(data, '|');
            const char* colon1 = strchr(data, ':');
            const char* colon2 = colon1 ? strchr(colon1 + 1, ':') : nullptr;

            m_tx_result_asset[0] = '\0';
            m_tx_result_amount[0] = '\0';
            m_tx_result_recipient[0] = '\0';
            m_tx_result_msg[0] = '\0';

            if (bar) {
                // "error message|recipient" — split on '|'
                size_t msg_len = std::min<size_t>(bar - data, sizeof(m_tx_result_msg) - 1);
                memcpy(m_tx_result_msg, data, msg_len);
                m_tx_result_msg[msg_len] = '\0';

                const char* rec = bar + 1;
                size_t rec_len = std::min<size_t>(strlen(rec), sizeof(m_tx_result_recipient) - 1);
                memcpy(m_tx_result_recipient, rec, rec_len);
                m_tx_result_recipient[rec_len] = '\0';

                // Truncate recipient for display
                size_t rlen = strlen(m_tx_result_recipient);
                if (rlen > 12) {
                    memmove(m_tx_result_recipient + 4, m_tx_result_recipient + rlen - 4, 5);
                    memcpy(m_tx_result_recipient + 4, "...", 3);
                }
            } else if (colon1 && colon2) {
                size_t asset_len = std::min<size_t>(colon1 - data, sizeof(m_tx_result_asset) - 1);
                memcpy(m_tx_result_asset, data, asset_len);
                m_tx_result_asset[asset_len] = '\0';

                size_t amt_len = std::min<size_t>(colon2 - colon1 - 1, sizeof(m_tx_result_amount) - 1);
                memcpy(m_tx_result_amount, colon1 + 1, amt_len);
                m_tx_result_amount[amt_len] = '\0';

                const char* rec = colon2 + 1;
                size_t rec_len = std::min<size_t>(strlen(rec), sizeof(m_tx_result_recipient) - 1);
                memcpy(m_tx_result_recipient, rec, rec_len);
                m_tx_result_recipient[rec_len] = '\0';

                // Truncate recipient for display
                size_t rlen = strlen(m_tx_result_recipient);
                if (rlen > 12) {
                    memmove(m_tx_result_recipient + 4, m_tx_result_recipient + rlen - 4, 5);
                    memcpy(m_tx_result_recipient + 4, "...", 3);
                }
            } else {
                // Error message in tx_data
                size_t msg_len = std::min<size_t>(strlen(data), sizeof(m_tx_result_msg) - 1);
                memcpy(m_tx_result_msg, data, msg_len);
                m_tx_result_msg[msg_len] = '\0';
            }

            m_tx_result_start_ms = static_cast<uint32_t>(esp_timer_get_time() / 1000);
            ESP_LOGI(TAG, "TX broadcast %s — showing result screen",
                     m_tx_result_ok ? "OK" : "FAIL");
            set_screen(m_tx_result_ok ? UIScreen::TX_SUCCESS : UIScreen::TX_FAIL);

            if (m_led_indicator) {
                if (m_tx_result_ok) {
                    m_led_indicator->blink_success();
                } else {
                    m_led_indicator->blink_failure();
                }
            }
            break;
        }

        default:
            break;
    }
}

// ─── TX approve / reject ──────────────────────────────────
// Decisions go only to g_tx_confirm_queue, tagged with the request id so
// WalletManager can ignore anything stale.
void UIManager::approve_transaction() {
    m_tx_pending_accept = false;
    ESP_LOGI(TAG, "[TX] User CONFIRMED request #%lu (hardware B1)",
             static_cast<unsigned long>(m_confirm.request_id));
    Events::Event tx_evt{};
    tx_evt.type = Events::EventType::TX_APPROVED;
    tx_evt.data.u32 = m_confirm.request_id;
    if (g_tx_confirm_queue) Events::post(g_tx_confirm_queue, tx_evt, pdMS_TO_TICKS(50));
    set_screen(UIScreen::HOME);
}

void UIManager::reject_transaction() {
    m_tx_pending_accept = false;
    ESP_LOGI(TAG, "[TX] User REJECTED request #%lu (double/long press)",
             static_cast<unsigned long>(m_confirm.request_id));
    Events::Event tx_evt{};
    tx_evt.type = Events::EventType::TX_REJECTED;
    tx_evt.data.u32 = m_confirm.request_id;
    if (g_tx_confirm_queue) Events::post(g_tx_confirm_queue, tx_evt, pdMS_TO_TICKS(50));
    set_screen(UIScreen::HOME);
}

// ─── Hierarchical Back (B1 outside TX_CONFIRM) ─────────────
// WALLET_QR / BALANCE_VIEW / IDLE_PRICE (wallet subs) -> WALLET_INFO hub
// (one level); hub and all other sub-screens -> MENU_MAIN;
// MENU_MAIN -> HOME. Idle/TX screens: no-op.
void UIManager::go_back() {
    switch (m_current_screen) {
        case UIScreen::WALLET_QR:
        case UIScreen::BALANCE_VIEW:
        case UIScreen::IDLE_PRICE:
            ESP_LOGI(TAG, "Screen: wallet sub -> WALLET_INFO hub");
            set_screen(UIScreen::WALLET_INFO);
            break;
        case UIScreen::WALLET_INFO:
        case UIScreen::POMODORO_VIEW:
        case UIScreen::HID_REMOTE:
        case UIScreen::BLE_LINK:
        case UIScreen::BADGE_VIEW:
        case UIScreen::FAIR_PASS:
            ESP_LOGI(TAG, "Screen: sub -> MENU_MAIN");
            set_screen(UIScreen::MENU_MAIN);
            break;
        case UIScreen::MENU_MAIN:
            ESP_LOGI(TAG, "Screen: MENU_MAIN -> HOME");
            set_screen(UIScreen::HOME);
            break;
        case UIScreen::TX_SUCCESS:
        case UIScreen::TX_FAIL:
            ESP_LOGI(TAG, "Screen: TX result -> HOME");
            set_screen(UIScreen::HOME);
            break;
        default:
            break;
    }
}

// ─── Menu helpers ──────────────────────────────────────────
// Main menu (horizontal icon carousel, 5 entries):
//   0 = Wallet Info (hub)  1 = Pomodoro  2 = Badge (opens the pass)
//   3 = Media Remote (BLE HID)  4 = DND mood toggle (swaps home Yeti anim)
//   5 = Bluetooth (companion-app link: on/off, pair phone, forget phones)
// View Balance and QR live under the Wallet Info hub, not top-level.
void UIManager::open_menu_index(uint8_t index) {
    m_menu_index = index % 6;
    m_menu_prev_index = -1; // direct open: no slide animation
    if (m_menu_index == 0) {
        ESP_LOGI(TAG, "Screen: WALLET_INFO hub");
        m_wallet_tab = 0;
        set_screen(UIScreen::WALLET_INFO);
    } else if (m_menu_index == 1) {
        ESP_LOGI(TAG, "Screen: POMODORO_VIEW");
        set_screen(UIScreen::POMODORO_VIEW);
    } else if (m_menu_index == 2) {
        ESP_LOGI(TAG, "Screen: FAIR_PASS (via Badge)");
        set_screen(UIScreen::FAIR_PASS);
    } else if (m_menu_index == 3) {
        ESP_LOGI(TAG, "Screen: HID_REMOTE (BLE media)");
        set_screen(UIScreen::HID_REMOTE);
    } else if (m_menu_index == 5) {
        ESP_LOGI(TAG, "Screen: BLE_LINK (companion app)");
        set_screen(UIScreen::BLE_LINK);
    } else {
        // DND mood toggle: flip the flag and jump home so the Yeti swap
        // is visible immediately. render_home rebuilds chrome + swaps anim.
        m_dnd_mode = !m_dnd_mode;
        ESP_LOGI(TAG, "[Menu] DND mood -> %s", m_dnd_mode ? "ON" : "OFF");
        set_screen(UIScreen::HOME);
    }
}

// Wallet Info hub sub-tabs: 0 = View Balance, 1 = Receive QR, 2 = SOL Price.
void UIManager::open_wallet_tab(uint8_t tab) {
    m_wallet_tab = tab % 3;
    if (m_wallet_tab == 0) {
        ESP_LOGI(TAG, "Screen: WALLET_INFO hub -> BALANCE_VIEW");
        m_bal_fetched = false;
        m_bal_ok = false;
        m_bal_fetching = false;
        m_bal_fetch_start_ms = static_cast<uint32_t>(esp_timer_get_time() / 1000);
        set_screen(UIScreen::BALANCE_VIEW);
    } else if (m_wallet_tab == 1) {
        ESP_LOGI(TAG, "Screen: WALLET_INFO hub -> WALLET_QR");
        set_screen(UIScreen::WALLET_QR);
    } else {
        ESP_LOGI(TAG, "Screen: WALLET_INFO hub -> IDLE_PRICE");
        set_screen(UIScreen::IDLE_PRICE);
    }
}

void UIManager::step_wallet_tab(int8_t dir) {
    // Hub-only: flip the focused tab and stay in the hub. Content screens
    // (Balance / QR / Price) deliberately do NOT flip — go back first.
    if (m_current_screen != UIScreen::WALLET_INFO) return;
    static constexpr const char* kNames[3] = {"Balance", "QR", "SOL Price"};
    m_wallet_tab = static_cast<uint8_t>((m_wallet_tab + dir + 3) % 3);
    ESP_LOGI(TAG, "[Wallet] hub tab -> %s", kNames[m_wallet_tab]);
    request_redraw();
}

void UIManager::step_menu(int8_t dir) {
    int idx = static_cast<int>(m_menu_index);
    idx = (idx + dir + 6) % 6;
    ESP_LOGI(TAG, "[Menu] %s -> index: %d", dir > 0 ? "Next" : "Prev", idx);
    if (m_current_screen == UIScreen::MENU_MAIN) {
        m_menu_index = static_cast<uint8_t>(idx);
        m_menu_prev_index = -1; // carousel is static; no slide animation
    } else {
        // In a sub-screen: carousel-jump directly to prev/next destination.
        open_menu_index(static_cast<uint8_t>(idx));
    }
}

// ─── Pomodoro input + tick ─────────────────────────────────
// Button contract: time phases: B3 (left) = +sec, B4 (right) = +min;
// SetLoops: B4 = +1 loop, B3 = -1 loop; B2 = confirm, B1 = back.
// B3/B4 auto-repeat while held (setup phases only).
void UIManager::handle_pomodoro_button(const ButtonState& btn) {
    using Phase = PomodoroTimer::Phase;
    const uint32_t now = static_cast<uint32_t>(esp_timer_get_time() / 1000);
    const Phase phase = m_pomo.phase();

    if (btn.id == ButtonId::B3_PREV || btn.id == ButtonId::B4_NEXT) {
        const bool is_right = (btn.id == ButtonId::B4_NEXT);
        if (btn.event == ButtonEvent::PRESS) {
            if (phase == Phase::SetWork || phase == Phase::SetBreak) {
                if (is_right) m_pomo.adjust_min(); else m_pomo.adjust_sec();
            } else if (phase == Phase::SetLoops) {
                m_pomo.adjust_loops(is_right ? +1 : -1);
            } else {
                return; // Ready/Done/running/paused ignore B3/B4
            }
            // Arm hold-to-repeat; RELEASE disarms (LONG_PRESS ignored so the
            // repeat keeps running while still held).
            m_pomo_holding = true;
            m_pomo_hold_id = btn.id;
            m_pomo_hold_start_ms = now;
            m_pomo_next_repeat_ms = now + Pomodoro::HOLD_REPEAT_START_MS;
            m_last_idle_cycle_ms = now;
            request_redraw();
        } else if (btn.event == ButtonEvent::RELEASE) {
            if (m_pomo_holding && m_pomo_hold_id == btn.id) m_pomo_holding = false;
        }
        return;
    }

    if (btn.id == ButtonId::B2_MENU_SELECT) {
        if (btn.event != ButtonEvent::PRESS) return;
        m_last_idle_cycle_ms = now;
        m_pomo_holding = false;
        switch (phase) {
            case Phase::SetWork:
            case Phase::SetBreak:
            case Phase::SetLoops:
                m_pomo.confirm();
                break;
            case Phase::Ready:
                if (m_pomo.start(now)) {
                    m_pomo_last_sec = UINT32_MAX;
                    if (m_buzzer) m_buzz.start(now, *m_buzzer, 1, 120, 0); // start blip
                }
                break;
            case Phase::RunWork:
            case Phase::RunBreak:
                m_pomo.pause(now);
                break;
            case Phase::Paused:
                m_pomo.resume(now);
                m_pomo_last_sec = UINT32_MAX;
                break;
            case Phase::Done:
                m_pomo.cancel(); // Done -> Ready (settings kept)
                break;
        }
        request_redraw();
        return;
    }

    if (btn.id == ButtonId::B1_TX_BACK) {
        if (btn.event != ButtonEvent::PRESS) return;
        m_last_idle_cycle_ms = now;
        m_pomo_holding = false;
        if (phase == Phase::RunWork || phase == Phase::RunBreak ||
            phase == Phase::Paused) {
            m_pomo.cancel(); // stop run, keep settings
            if (m_buzzer) m_buzz.stop(*m_buzzer);
        } else if (phase == Phase::Done) {
            go_back(); // Done -> MENU_MAIN
        } else if (!m_pomo.back()) {
            go_back(); // SetWork -> MENU_MAIN
        }
        request_redraw();
        return;
    }
}

// pomo_tick(): countdown + hold-repeat + per-second redraw.
// Called from run() while POMODORO_VIEW is open. Never blocks.
void UIManager::pomo_tick(uint32_t now_ms) {
    using Phase = PomodoroTimer::Phase;
    if (m_pomo_holding && m_pomo.is_setup()) {
        if (static_cast<int32_t>(now_ms - m_pomo_next_repeat_ms) >= 0) {
            const bool is_right = (m_pomo_hold_id == ButtonId::B4_NEXT);
            const auto phase = m_pomo.phase();
            if (phase == Phase::SetLoops) {
                m_pomo.adjust_loops(is_right ? +1 : -1);
            } else if (phase == Phase::SetWork || phase == Phase::SetBreak) {
                if (is_right) m_pomo.adjust_min(); else m_pomo.adjust_sec();
            } else {
                m_pomo_holding = false; // Ready: nothing to repeat
            }
            m_pomo_next_repeat_ms = now_ms + Pomodoro::HOLD_REPEAT_RATE_MS;
            m_last_idle_cycle_ms = now_ms;
            request_redraw();
        }
    }
    if (m_pomo.is_running()) {
        auto ev = m_pomo.tick(now_ms);
        if (ev != PomodoroTimer::TickEvent::None && m_buzzer) {
            m_buzz.start(now_ms, *m_buzzer,
                         Pomodoro::ALERT_BEEPS, Pomodoro::ALERT_ON_MS, Pomodoro::ALERT_OFF_MS);
        }
    }
    const uint32_t sec = now_ms / 1000;
    if (sec != m_pomo_last_sec) {
        m_pomo_last_sec = sec;
        request_redraw(); // countdown digit + colon blink advance
    }
}

// ─── Setup wizard ─────────────────────────────────────────
void UIManager::set_setup_needed(bool wifi_missing, bool wallet_missing, bool location_missing) {
    m_wifi_missing     = wifi_missing;
    m_wallet_missing   = wallet_missing;
    m_location_missing = location_missing;
    m_setup_needed     = wifi_missing || wallet_missing || location_missing;
    if (!m_setup_needed) {
        m_setup_stage = SetupStage::DONE;   // fully set up at boot
        return;
    }
    advance_setup();
}

// The wizard always shows the FIRST step that is still missing, so the
// steps can be completed in any order (console or companion app).
void UIManager::advance_setup() {
    if (!m_setup_needed) return;
    request_redraw();
    SetupStage next;
    if (m_wifi_missing) {
        next = m_wifi_connecting ? SetupStage::WIFI_CONNECTING : SetupStage::WIFI_PROMPT;
    } else if (m_wallet_missing) {
        next = SetupStage::WALLET_PROMPT;
    } else if (m_location_missing) {
        next = SetupStage::LOCATION_PROMPT;
    } else {
        m_setup_needed = false;
        m_setup_stage  = SetupStage::DONE;
        ESP_LOGI(TAG, "=================================================");
        ESP_LOGI(TAG, "  SETUP COMPLETE — Entering idle mode");
        ESP_LOGI(TAG, "=================================================");
        set_screen(UIScreen::HOME);
        return;
    }
    if (next == m_setup_stage) return;
    m_setup_stage = next;
    ESP_LOGI(TAG, "=================================================");
    switch (next) {
        case SetupStage::WIFI_PROMPT:
            ESP_LOGI(TAG, "  SETUP: WiFi — Fuchey app (Device setup) or: w <SSID> <PASSWORD>");
            break;
        case SetupStage::WIFI_CONNECTING:
            ESP_LOGI(TAG, "  SETUP: connecting to '%s' — waiting for IP...", m_connecting_ssid.c_str());
            break;
        case SetupStage::WALLET_PROMPT:
            ESP_LOGI(TAG, "  SETUP: Wallet — Fuchey app (Create / Restore) or: wallet_create");
            break;
        case SetupStage::LOCATION_PROMPT:
            ESP_LOGI(TAG, "  SETUP: Location — Fuchey app (Device setup) or: setloc <CITY> <LAT> <LON>");
            break;
        default:
            break;
    }
    ESP_LOGI(TAG, "=================================================");
}

void UIManager::mark_wifi_configured(const char* ssid) {
    if (ssid) m_connecting_ssid = ssid;
    m_connecting_dots_ms = static_cast<uint32_t>(esp_timer_get_time() / 1000);
    m_connecting_dots = 0;
    m_wifi_connecting = true;           // wait for an IP before calling WiFi done
    advance_setup();
}

void UIManager::on_wifi_got_ip() {
    m_wifi_connecting = false;
    m_wifi_missing = false;
    advance_setup();
}

void UIManager::mark_wallet_configured(const char* address) {
    if (address) m_wallet_address = address;
    m_wallet_missing = false;
    advance_setup();
}

void UIManager::mark_location_configured(const char* city) {
    if (city) m_location_city = city;
    m_location_missing = false;
    advance_setup();
}

// ─── Render dispatch ──────────────────────────────────────
void UIManager::render() {
    // HOME is self-flushing (static chrome via full flush once, then
    // sprite/window flushes per changed frame). Keep it out of the
    // clear()+full-flush path below.
    if (!m_setup_needed && m_current_screen == UIScreen::HOME) {
        render_home();
        return;
    }

    m_display.clear();

    // A pending signature/export confirmation always wins over the setup
    // wizard: B1 must never approve something that is not on screen.
    // (Recovery is also drawn over it: restoring a wallet IS a setup step.)
    if (m_setup_needed && m_current_screen != UIScreen::TX_CONFIRM &&
        m_current_screen != UIScreen::RECOVERY &&
        m_current_screen != UIScreen::WALLET_CREATE) {
        render_setup();
        m_display.flush();
        return;
    }

    switch (m_current_screen) {
        case UIScreen::IDLE_CLOCK:   render_clock();       break;
        case UIScreen::IDLE_WEATHER: render_weather();     break;
        case UIScreen::IDLE_PRICE:   render_price();       break;
        case UIScreen::IDLE_MESSAGE: render_message();     break;
        case UIScreen::MENU_MAIN:    render_menu();        break;
        case UIScreen::WALLET_INFO:  render_wallet_info(); break;
        case UIScreen::WALLET_QR:    render_wallet_qr();   break;
        case UIScreen::RECOVERY:     render_recovery();    break;
        case UIScreen::WALLET_CREATE: render_wallet_create(); break;
        case UIScreen::TX_CONFIRM:   render_tx_confirm();  break;
        case UIScreen::TX_SUCCESS:
        case UIScreen::TX_FAIL:      render_tx_result();   break;
        case UIScreen::BALANCE_VIEW: render_balance();     break;
        case UIScreen::POMODORO_VIEW: render_pomodoro();   break;
        case UIScreen::HID_REMOTE:    render_hid();         break;
        case UIScreen::BLE_LINK:      render_ble();         break;
        case UIScreen::BADGE_VIEW:    render_badge();      break;
        case UIScreen::HOME:         break; // handled by early-return above (self-flushing)
        case UIScreen::FAIR_PASS:    render_fair_pass();   break;
    }

    m_display.flush();
    // The recovery grid is now physically on screen: taps may refer to it.
    if (m_current_screen == UIScreen::RECOVERY && m_rc) m_rc->mark_rendered(m_recovery_drawn);
}

// ─── Idle screens ─────────────────────────────────────────
// Layout system (240x240): MEDIUM header + divider at y=30, SMALL gray
// footer hints above y=218, hero values in LARGE centered in between.
void UIManager::render_clock() {
    m_display.draw_text_centered(8, "FUCHEY", Display::FontSize::MEDIUM);
    m_display.draw_hline(0, 30, Display::WIDTH, TFT_GRAY);

    char buf[16];
    time_t now = time(nullptr);
    struct tm timeinfo;
    bool synced = now > 100000 && localtime_r(&now, &timeinfo);
    if (synced) {
        strftime(buf, sizeof(buf), "%I:%M %p", &timeinfo);
    } else {
        snprintf(buf, sizeof(buf), "--:--");
    }
    // "08:34 PM" = 8 chars x 18px = 144px — fits centered
    m_display.draw_text_centered(86, buf, Display::FontSize::LARGE);

    char date_buf[20];
    if (synced) {
        struct tm ti;
        localtime_r(&now, &ti);
        strftime(date_buf, sizeof(date_buf), "%a %b %d", &ti);
    } else {
        snprintf(date_buf, sizeof(date_buf), "Syncing time...");
    }
    m_display.draw_text_centered(134, date_buf, Display::FontSize::MEDIUM, TFT_CYAN);
    m_display.draw_text_centered(200, "solana hardware wallet", Display::FontSize::SMALL, TFT_GRAY);
}

void UIManager::render_weather() {
    m_display.draw_text_centered(8, "WEATHER", Display::FontSize::MEDIUM);
    m_display.draw_hline(0, 30, Display::WIDTH, TFT_GRAY);

    char buf[32];
    if (m_weather_temp < -100.0f) {
        snprintf(buf, sizeof(buf), "--.- C");
    } else {
        snprintf(buf, sizeof(buf), "%.1f C", m_weather_temp);
    }
    m_display.draw_text_centered(82, buf, Display::FontSize::LARGE, TFT_CYAN);
    m_display.draw_text_centered(136, m_weather_city.c_str(), Display::FontSize::MEDIUM);
    m_display.draw_text_centered(200, "open-meteo", Display::FontSize::SMALL, TFT_GRAY);
}

void UIManager::render_price() {
    // Lopaka SOL-price layout on the Fuchey dark theme. Positions match the
    // reference (5,6 icon; values at size 2, labels at size 1); colors are
    // remapped: labels SILVER, values WHITE, up GREEN / down RED.
    static constexpr Color kTransparent = 0xF81F;

    // Solana pixel-art icon (60x60 at 5,0).
    m_display.draw_sprite_transparent(5, 0, 60, 60, SolanaPixelArt_data, kTransparent);

    const bool up = (m_sol_change_pct >= 0.0f);
    const Color trend = up ? Colors::GREEN : Colors::RED;

    char price_buf[24], high_buf[24], low_buf[24], chg_buf[16];
    if (m_sol_price < 0.0f) {
        snprintf(price_buf, sizeof(price_buf), "$--.--");
    } else {
        snprintf(price_buf, sizeof(price_buf), "$ %.2f", static_cast<double>(m_sol_price));
    }
    if (m_sol_high_24h < 0.0f) {
        snprintf(high_buf, sizeof(high_buf), "$--.--");
    } else {
        snprintf(high_buf, sizeof(high_buf), "$ %.2f", static_cast<double>(m_sol_high_24h));
    }
    if (m_sol_low_24h < 0.0f) {
        snprintf(low_buf, sizeof(low_buf), "$--.--");
    } else {
        snprintf(low_buf, sizeof(low_buf), "$ %.2f", static_cast<double>(m_sol_low_24h));
    }
    if (m_sol_price < 0.0f && m_sol_high_24h < 0.0f) {
        snprintf(chg_buf, sizeof(chg_buf), "--.--%%");
    } else {
        snprintf(chg_buf, sizeof(chg_buf), "%+.2f%%", static_cast<double>(m_sol_change_pct));
    }

    // Labels (FreeSans regular, size 1) + "24h Change" in FreeSerif Bold.
    // Values in FreeSans Bold size 2; the % value uses FreeSans regular
    // size 2 exactly like the Lopaka reference.
    m_display.draw_gfx_text(76, 7, "Current Price", &FreeSans9pt7b, 1, TFT_SILVER);
    m_display.draw_gfx_text(12, 68, "24h High", &FreeSans9pt7b, 1, TFT_SILVER);
    m_display.draw_gfx_text(13, 124, "24h Low", &FreeSans9pt7b, 1, TFT_SILVER);
    m_display.draw_gfx_text(14, 185, "24h Change", &FreeSerifBold9pt7b, 1, TFT_SILVER);

    // Values (FreeSans Bold, size 2).
    m_display.draw_gfx_text(76, 25, price_buf, &FreeSansBold9pt7b, 2, Colors::WHITE);
    m_display.draw_gfx_text(11, 86, high_buf, &FreeSansBold9pt7b, 2, Colors::WHITE);
    m_display.draw_gfx_text(12, 142, low_buf, &FreeSansBold9pt7b, 2, Colors::WHITE);
    const bool chg_known = !(m_sol_price < 0.0f && m_sol_high_24h < 0.0f);
    m_display.draw_gfx_text(14, 203, chg_buf, &FreeSans9pt7b, 2,
                            chg_known ? trend : TFT_SILVER);

    // Current-price trend triangle: green ▲ when up, inverted red ▼ on drop.
    if (up) {
        m_display.fill_triangle(195, 8, 201, 19, 189, 19, Colors::GREEN);
    } else {
        m_display.fill_triangle(189, 8, 201, 8, 195, 19, Colors::RED);
    }
    // 24h high marker: fixed green ▲.
    m_display.fill_triangle(96, 69, 102, 81, 90, 81, Colors::GREEN);
    // 24h low marker: fixed inverted red ▼.
    m_display.fill_triangle(90, 125, 102, 125, 96, 137, Colors::RED);
}

void UIManager::render_message() {
    m_display.draw_text_centered(8, "FUCHEY", Display::FontSize::MEDIUM);
    m_display.draw_hline(0, 30, Display::WIDTH, TFT_GRAY);
    m_display.draw_text_centered(78, "Have a great day!", Display::FontSize::MEDIUM);
    m_display.draw_text_centered(112, "Solana hardware", Display::FontSize::MEDIUM, TFT_CYAN);
    m_display.draw_text_centered(146, "wallet desk pet", Display::FontSize::MEDIUM, TFT_CYAN);
}

// ─── Menu / Wallet screens ─────────────────────────
// Main menu: horizontal icon carousel. One 96x96 icon is focused (centered,
// name below it); B4/next slides the next icon in from the right, B3/prev
// from the left. Entries without a PNG asset get a navy monogram tile.
void UIManager::render_menu() {
    static constexpr Color kTransparent = 0xF81F;
    static constexpr int kIcon = 96;
    static constexpr int kIconY = 52;
    static constexpr int kFocusX = (Display::WIDTH - kIcon) / 2; // 72;

    struct MenuEntry {
        const char* label;
        const SpritePixel* icon; // nullptr -> monogram tile
        const char* mono;        // tile text when icon == nullptr
    };
    static const MenuEntry kItems[6] = {
        {"Wallet Info",  WalletInfoIcon_data, nullptr},
        {"Pomodoro",     PomodoroIcon_data,   nullptr},
        {"Badge",        BadgeIcon_data,      nullptr},
        {"Media Remote", BleHidIcon_data,      nullptr},
        {"DND",          nullptr,             "DND"}, // monogram tile, label live
        {"Bluetooth",    nullptr,             "BT"},  // companion-app link
    };

    auto draw_entry = [&](int x, uint8_t idx) {
        const MenuEntry& e = kItems[idx % 6];
        // DND entry shows live state under the icon.
        const char* label = (idx % 6 == 4)
            ? (m_dnd_mode ? "DND: ON" : "DND: OFF")
            : e.label;
        if (e.icon != nullptr) {
            m_display.draw_sprite_transparent(x, kIconY, kIcon, kIcon, e.icon, kTransparent);
        } else {
            m_display.fill_rect(x, kIconY, kIcon, kIcon, TFT_NAVY);
            m_display.draw_rect(x, kIconY, kIcon, kIcon, TFT_GRAY);
            const int mlen = static_cast<int>(strlen(e.mono));
            m_display.draw_text(x + (kIcon - mlen * 12) / 2, kIconY + 40, e.mono,
                                Display::FontSize::MEDIUM, TFT_CYAN);
        }
        // Name below the icon, clipped to the visible strip.
        const int cx = x + kIcon / 2;
        const int half = 110;
        const int x0 = std::max(0, cx - half);
        const int x1 = std::min(Display::WIDTH, cx + half);
        if (x1 > x0) {
            char buf[16];
            snprintf(buf, sizeof(buf), "%s", label);
            // Center manually so off-screen entries slide out cleanly.
            const int len = static_cast<int>(strlen(buf));
            const int tx = cx - (len * 12) / 2; // MEDIUM ~= 12px/char
            m_display.draw_text(std::max(x0, std::min(tx, x1)), kIconY + kIcon + 12,
                                buf, Display::FontSize::MEDIUM, Colors::WHITE);
        }
    };

    m_display.draw_text_centered(8, "MENU", Display::FontSize::MEDIUM);
    m_display.draw_hline(0, 30, Display::WIDTH, TFT_GRAY);

    // Focused icon is static and centered — no slide offset, so it never
    // shifts or jitters on button presses. Direction is shown by < / >.
    if (m_menu_prev_index >= 0) m_menu_prev_index = -1;
    draw_entry(kFocusX, m_menu_index);

    // Side arrows (carousel wraps, so both are always live).
    m_display.draw_text(6, kIconY + 36, "<", Display::FontSize::LARGE, TFT_GRAY);
    m_display.draw_text(Display::WIDTH - 24, kIconY + 36, ">", Display::FontSize::LARGE, TFT_GRAY);

    m_display.draw_hline(0, 214, Display::WIDTH, TFT_GRAY);
    m_display.draw_text_centered(222, "B2:ok B3:< B4:> B1:back", Display::FontSize::SMALL, TFT_GRAY);
}

// Wallet Info hub: three sub-functions, one focused at a time.
//   [0] View Balance (ViewBalanceIcon + "View Balance" below it)
//   [1] Receive QR   (framed "QR" tile + "QR" below it)
//   [2] SOL Price    (SolPriceIcon + "SOL Price" below it)
// B3/B4 flips the focused tab, B2 opens it, B1 goes back to the menu.
void UIManager::render_wallet_info() {
    static constexpr Color kTransparent = 0xF81F;
    static constexpr int kIcon = 96;
    static constexpr int kIconY = 52;
    static constexpr int kFocusX = (Display::WIDTH - kIcon) / 2; // 72
    static constexpr const char* kNames[3] = {"View Balance", "Receive QR", "SOL Price"};

    m_display.draw_text_centered(8, "Wallet Info", Display::FontSize::MEDIUM);
    m_display.draw_hline(0, 30, Display::WIDTH, TFT_GRAY);

    // Auto-fetch cached address via global pointer set in app_main()
    if (m_wallet_address.empty()) {
        extern Fuchey::WalletCore* g_wallet_core_ptr;
        if (g_wallet_core_ptr) {
            auto addr = g_wallet_core_ptr->get_address();
            if (addr) m_wallet_address = *addr;
        }
    }

    const uint8_t tab = m_wallet_tab % 3;
    if (tab == 0) {
        m_display.draw_sprite_transparent(kFocusX, kIconY, kIcon, kIcon,
                                          ViewBalanceIcon_data, kTransparent);
    } else if (tab == 1) {
        m_display.draw_sprite_transparent(kFocusX, kIconY, kIcon, kIcon,
                                          QrIcon_data, kTransparent);
    } else {
        m_display.draw_sprite_transparent(kFocusX, kIconY, kIcon, kIcon,
                                          SolPriceIcon_data, kTransparent);
    }
    m_display.draw_text_centered(kIconY + kIcon + 12, kNames[tab],
                                 Display::FontSize::MEDIUM, Colors::WHITE);

    // Side arrows (hub wraps across the 3 tabs, so both are always live).
    m_display.draw_text(6, kIconY + 36, "<", Display::FontSize::LARGE, TFT_GRAY);
    m_display.draw_text(Display::WIDTH - 24, kIconY + 36, ">", Display::FontSize::LARGE, TFT_GRAY);

    // Truncated address reminder (first 4 ... last 4), gray.
    if (!m_wallet_address.empty() && m_wallet_address.size() > 12) {
        char trunc[16];
        snprintf(trunc, sizeof(trunc), "%.4s...%.4s",
                 m_wallet_address.c_str(),
                 m_wallet_address.c_str() + m_wallet_address.size() - 4);
        m_display.draw_text_centered(192, trunc, Display::FontSize::SMALL, TFT_GRAY);
    }

    m_display.draw_hline(0, 214, Display::WIDTH, TFT_GRAY);
    m_display.draw_text_centered(222, "B3:< B4:> B2:open B1:back", Display::FontSize::SMALL, TFT_GRAY);
}

void UIManager::render_wallet_qr() {
    // Ensure we have the wallet address cached
    if (m_wallet_address.empty()) {
        extern Fuchey::WalletCore* g_wallet_core_ptr;
        if (g_wallet_core_ptr) {
            auto addr = g_wallet_core_ptr->get_address();
            if (addr) m_wallet_address = *addr;
        }
    }

    if (m_wallet_address.empty()) {
        m_display.draw_text_centered(8, "WALLET QR", Display::FontSize::MEDIUM);
        m_display.draw_hline(0, 30, Display::WIDTH, TFT_GRAY);
        m_display.draw_text_centered(100, "No wallet", Display::FontSize::MEDIUM);
        m_display.draw_hline(0, 214, Display::WIDTH, TFT_GRAY);
        m_display.draw_text_centered(222, "B1:hub", Display::FontSize::SMALL, TFT_GRAY);
        return;
    }

    // qrcodegen buffers (stack-allocated, no heap needed)
    // Version 10 max → (4*10+17)^2 = 57^2 = 3249 bits → 407 bytes per buffer
    static constexpr int MAX_VERSION = 10;
    static constexpr int BUF_LEN = qrcodegen_BUFFER_LEN_FOR_VERSION(MAX_VERSION);
    uint8_t qr_code[BUF_LEN];
    uint8_t tmp_buf[BUF_LEN];

    bool ok = qrcodegen_encodeText(
        m_wallet_address.c_str(),
        tmp_buf,
        qr_code,
        qrcodegen_Ecc_LOW,
        qrcodegen_VERSION_MIN,
        MAX_VERSION,
        qrcodegen_Mask_AUTO,
        true
    );

    if (!ok) {
        m_display.draw_text_centered(8, "WALLET QR", Display::FontSize::MEDIUM);
        m_display.draw_hline(0, 30, Display::WIDTH, TFT_GRAY);
        m_display.draw_text_centered(100, "QR gen failed", Display::FontSize::MEDIUM);
        m_display.draw_hline(0, 214, Display::WIDTH, TFT_GRAY);
        m_display.draw_text_centered(222, "B1:hub", Display::FontSize::SMALL, TFT_GRAY);
        return;
    }

    int qr_size = qrcodegen_getSize(qr_code);   // number of modules (e.g. 33 for V4)
    // Largest module size that fits the 240px panel with a quiet zone
    int px = 196 / qr_size;
    if (px > 6) px = 6;
    if (px < 2) px = 2;
    int total = qr_size * px;

    // Center the QR code on the full panel (no header — maximum scan size)
    int x_off = (Display::WIDTH  - total) / 2;
    int y_off = (Display::HEIGHT - total) / 2;

    // Quiet zone: clear margin around the code
    m_display.draw_text_centered(222, "B1:hub", Display::FontSize::SMALL, TFT_GRAY);

    // Draw QR modules
    for (int row = 0; row < qr_size; row++) {
        for (int col = 0; col < qr_size; col++) {
            if (qrcodegen_getModule(qr_code, col, row)) {
                m_display.fill_rect(x_off + col * px, y_off + row * px, px, px);
            }
        }
    }
}

// Micro-dollars → "$12.34"; sub-cent values keep 4 decimals ("$0.0008") so a
// tiny fee is not shown as $0.00.
static void format_usd_micro(uint64_t micro, char* out, size_t len) {
    if (micro >= 10000) {
        uint64_t cents = (micro + 5000) / 10000;
        snprintf(out, len, "$%llu.%02llu", static_cast<unsigned long long>(cents / 100),
                 static_cast<unsigned long long>(cents % 100));
    } else if (micro >= 100) {
        snprintf(out, len, "$0.%04llu", static_cast<unsigned long long>((micro + 50) / 100));
    } else {
        snprintf(out, len, "<$0.0001");
    }
}

// Full base58 address in 15-char MEDIUM rows (max 44 chars → 3 rows), so
// the user can check every character against the intended recipient.
static void draw_address_rows(Display& d, int y, const char* addr, Color c) {
    constexpr size_t kRow = 15;
    size_t len = strlen(addr);
    for (size_t off = 0; off < len; off += kRow) {
        d.draw_text_centered(y, std::string_view(addr + off, std::min(kRow, len - off)),
                             Display::FontSize::MEDIUM, c);
        y += 18;
    }
}

void UIManager::render_tx_confirm() {
    if (m_confirm.kind == Events::ConfirmKind::EXPORT_KEY) {
        render_export_confirm();
        return;
    }
    if (m_confirm.kind == Events::ConfirmKind::NETWORK_SWITCH) {
        render_network_confirm();
        return;
    }
    if (m_confirm.kind == Events::ConfirmKind::RESTORE_WALLET) {
        render_restore_confirm();
        return;
    }
    if (m_confirm.kind == Events::ConfirmKind::WIFI_CHANGE) {
        render_wifi_confirm();
        return;
    }
    if (confirm_is_erase()) {
        render_erase_confirm();
        return;
    }

    char buf[48];
    snprintf(buf, sizeof(buf), "SEND %s?", m_confirm.asset);
    m_display.draw_text_centered(8, buf, Display::FontSize::MEDIUM, TFT_ORANGE);
    m_display.draw_hline(0, 30, Display::WIDTH, TFT_GRAY);

    // Network badge — mainnet in red so real funds are never a surprise.
    m_display.draw_text_centered(38, m_confirm.mainnet ? "MAINNET" : "DEVNET",
                                 Display::FontSize::SMALL,
                                 m_confirm.mainnet ? Colors::RED : Colors::YELLOW);

    // Exact native amount (from the parsed message), largest font that fits.
    snprintf(buf, sizeof(buf), "%s %s", m_confirm.amount, m_confirm.asset);
    const size_t n = strlen(buf);
    Display::FontSize fs = n <= 13 ? Display::FontSize::LARGE
                         : n <= 20 ? Display::FontSize::MEDIUM
                                   : Display::FontSize::SMALL;
    m_display.draw_text_centered(52, buf, fs);

    char usd[20];
    if (m_confirm.usd_micro > 0) {
        format_usd_micro(m_confirm.usd_micro, usd, sizeof(usd));
        snprintf(buf, sizeof(buf), "= %s", usd);
        m_display.draw_text_centered(80, buf, Display::FontSize::SMALL, TFT_SILVER);
    }

    const bool token = strcmp(m_confirm.asset, "SOL") != 0;
    m_display.draw_text_centered(96, !token ? "TO"
                                     : m_confirm.creates_account ? "TO WALLET"
                                                                 : "TO TOKEN ACCOUNT",
                                 Display::FontSize::SMALL, TFT_GRAY);
    draw_address_rows(m_display, 108, m_confirm.recipient, TFT_CYAN);

    // Network fee in SOL (exact, from the message) + its USD value.
    if (m_confirm.fee_usd_micro > 0) {
        format_usd_micro(m_confirm.fee_usd_micro, usd, sizeof(usd));
        snprintf(buf, sizeof(buf), "Fee %s SOL = %s", m_confirm.fee, usd);
    } else {
        snprintf(buf, sizeof(buf), "Fee %s SOL", m_confirm.fee);
    }
    m_display.draw_text_centered(168, buf, Display::FontSize::SMALL, TFT_SILVER);

    // SOL/USD rate used for the USD figures, and whether it is fresh.
    if (m_confirm.sol_usd_cents > 0) {
        snprintf(buf, sizeof(buf), "1 SOL = $%lu.%02lu %s",
                 static_cast<unsigned long>(m_confirm.sol_usd_cents / 100),
                 static_cast<unsigned long>(m_confirm.sol_usd_cents % 100),
                 m_confirm.price_live ? "(live)" : "(cached)");
        m_display.draw_text_centered(184, buf, Display::FontSize::SMALL,
                                     m_confirm.price_live ? TFT_GRAY : Colors::YELLOW);
    } else {
        m_display.draw_text_centered(184, "SOL price unavailable", Display::FontSize::SMALL,
                                     Colors::YELLOW);
    }

    if (m_confirm.creates_account) {
        // Extra cost beyond the fee: rent for the recipient's new USDC account.
        snprintf(buf, sizeof(buf), "+ new USDC acct %s SOL", m_confirm.rent);
        m_display.draw_text_centered(199, buf, Display::FontSize::SMALL, Colors::YELLOW);
    }

    m_display.draw_hline(0, 214, Display::WIDTH, TFT_GRAY);
    m_display.draw_text_centered(222, "B1 tap:SIGN  2x/hold:NO", Display::FontSize::SMALL, TFT_GRAY);
}

// ─── Scrambled-grid recovery screen ───────────────────────
// Only this screen knows what each cell means; the app shows 9 blank
// buttons and sends the position the user clicked.
void UIManager::render_recovery() {
    if (!m_rc) return;
    using R = RecoveryController::Result;
    const auto r = m_rc->view(true);
    m_recovery_drawn = r.layout;
    char buf[48];
    m_display.draw_text_centered(6, r.restore ? "RESTORE WALLET" : "CHECK WORDS",
                                 Display::FontSize::MEDIUM, TFT_ORANGE);

    if (r.result == R::BAD_CHECKSUM) {
        // Review: what Fuchey recorded (device screen only) vs your paper.
        m_display.draw_text_centered(28, "Invalid phrase - compare:", Display::FontSize::SMALL, Colors::RED);
        const int rows = (r.review_count + 1) / 2;
        const int dy = rows > 6 ? 14 : 20;
        for (int i = 0; i < r.review_count; ++i) {
            const int col = i / rows, row = i % rows;
            snprintf(buf, sizeof(buf), "%2d.%s", i + 1, r.review[i]);
            m_display.draw_text(16 + col * 116, 50 + row * dy, buf,
                                Display::FontSize::SMALL, Colors::WHITE);
        }
        m_display.draw_text_centered(229, "B1: close (words are erased)", Display::FontSize::SMALL, TFT_GRAY);
        return;
    }
    if (r.result != R::NONE) {
        const char* l1 = "Failed";
        const char* l2 = "";
        Color c = Colors::RED;
        switch (r.result) {
            case R::MATCH:     l1 = "Words MATCH";     l2 = "your wallet";      c = Colors::GREEN; break;
            case R::MISMATCH:  l1 = "NO MATCH";        l2 = "different wallet"; break;
            case R::RESTORED:  l1 = "Wallet restored"; c = Colors::GREEN;       break;
            case R::CANCELLED: l1 = "Cancelled";       c = TFT_GRAY;            break;
            default: break;
        }
        m_display.draw_text_centered(100, l1, Display::FontSize::MEDIUM, c);
        m_display.draw_text_centered(128, l2, Display::FontSize::SMALL, TFT_SILVER);
        return;
    }

    if (r.prev[0]) {
        snprintf(buf, sizeof(buf), "Word %u of %u   prev: %s", static_cast<unsigned>(r.word),
                 static_cast<unsigned>(r.total), r.prev);
    } else {
        snprintf(buf, sizeof(buf), "Word %u of %u", static_cast<unsigned>(r.word),
                 static_cast<unsigned>(r.total));
    }
    m_display.draw_text_centered(28, buf, Display::FontSize::SMALL, Colors::WHITE);
    snprintf(buf, sizeof(buf), "%s", r.typed[0] ? r.typed : (r.words_mode ? "" : "pick 1st letter"));
    m_display.draw_text_centered(42, buf, Display::FontSize::SMALL, TFT_CYAN);

    // 3x3 grid, cells 78x56 from y=58; B1 hint at the bottom.
    static constexpr int kX0 = 3, kY0 = 58, kW = 78, kH = 56;
    for (int i = 0; i < 9; ++i) {
        const int x = kX0 + (i % 3) * kW, y = kY0 + (i / 3) * kH;
        m_display.draw_rect(x, y, kW - 2, kH - 2, TFT_GRAY);
        const char* label = r.cells[i];
        if (!label[0]) continue;
        const bool back = strcmp(label, "<-") == 0;
        const size_t n = strlen(label);
        const Display::FontSize fs = (n <= 4 && !back) ? Display::FontSize::MEDIUM
                                                       : Display::FontSize::SMALL;
        const int cw = (fs == Display::FontSize::MEDIUM) ? 12 : 6;   // 5x7 font, scaled
        const int tx = x + (kW - 2 - static_cast<int>(n) * cw) / 2;
        const int ty = y + (kH - 2) / 2 - (fs == Display::FontSize::MEDIUM ? 7 : 4);
        m_display.draw_text(tx, ty, label, fs, back ? Colors::YELLOW : Colors::WHITE);
    }
    m_display.draw_text_centered(229, "Click same spot in app  B1:cancel",
                                 Display::FontSize::SMALL, TFT_GRAY);
}

// ─── Create wallet (words on the device only) ─────────────
void UIManager::render_wallet_create() {
    if (!m_create) return;
    using St = WalletCreateSession::Stage;
    const auto v = m_create->view(true);
    char buf[40];
    m_display.draw_text_centered(6, "NEW WALLET", Display::FontSize::MEDIUM, TFT_ORANGE);

    switch (v.stage) {
        case St::INTRO:
            snprintf(buf, sizeof(buf), "Write down %u words", static_cast<unsigned>(v.total));
            m_display.draw_text_centered(44, buf, Display::FontSize::MEDIUM, Colors::WHITE);
            m_display.draw_text_centered(80, "on paper, in order.", Display::FontSize::SMALL, TFT_SILVER);
            m_display.draw_text_centered(104, "Anyone with these words", Display::FontSize::SMALL, Colors::YELLOW);
            m_display.draw_text_centered(118, "owns your funds.", Display::FontSize::SMALL, Colors::YELLOW);
            m_display.draw_text_centered(142, "Never type them into", Display::FontSize::SMALL, TFT_SILVER);
            m_display.draw_text_centered(156, "a phone or computer.", Display::FontSize::SMALL, TFT_SILVER);
            m_display.draw_text_centered(186, "Make sure no one is watching.", Display::FontSize::SMALL, TFT_GRAY);
            m_display.draw_text_centered(222, "B4: show words   B1: cancel", Display::FontSize::SMALL, TFT_GRAY);
            break;

        case St::WORDS: {
            snprintf(buf, sizeof(buf), "Words %u-%u of %u", static_cast<unsigned>(v.first),
                     static_cast<unsigned>(v.first + WalletCreateSession::WORDS_PER_PAGE - 1),
                     static_cast<unsigned>(v.total));
            m_display.draw_text_centered(30, buf, Display::FontSize::SMALL, TFT_SILVER);
            for (int i = 0; i < WalletCreateSession::WORDS_PER_PAGE; ++i) {
                snprintf(buf, sizeof(buf), "%2u. %s", static_cast<unsigned>(v.first + i), v.words[i]);
                m_display.draw_text(10, 52 + i * 34, buf, Display::FontSize::LARGE, Colors::WHITE);
            }
            if (v.wrong) {
                m_display.draw_text_centered(194, "Wrong word - check your paper", Display::FontSize::SMALL, Colors::RED);
            }
            const bool last = v.page + 1 >= v.pages;
            m_display.draw_text_centered(222, last ? "B3:back  B4:confirm  B1:cancel"
                                                   : "B3:back  B4:next  B1:cancel",
                                         Display::FontSize::SMALL, TFT_GRAY);
            break;
        }

        case St::VERIFY: {
            snprintf(buf, sizeof(buf), "Confirm word #%u  (%u/%u)", static_cast<unsigned>(v.verify_word),
                     static_cast<unsigned>(v.verify_n),
                     static_cast<unsigned>(WalletCreateSession::VERIFY_COUNT));
            m_display.draw_text_centered(30, buf, Display::FontSize::SMALL, Colors::WHITE);
            m_display.draw_text_centered(44, "find it, click its spot in the app", Display::FontSize::SMALL, TFT_CYAN);
            static constexpr int kX0 = 3, kY0 = 58, kW = 78, kH = 56;
            for (int i = 0; i < 9; ++i) {
                const int x = kX0 + (i % 3) * kW, y = kY0 + (i / 3) * kH;
                m_display.draw_rect(x, y, kW - 2, kH - 2, TFT_GRAY);
                const size_t n = strlen(v.cells[i]);
                if (!n) continue;
                m_display.draw_text(x + (kW - 2 - static_cast<int>(n) * 6) / 2, y + (kH - 2) / 2 - 4,
                                    v.cells[i], Display::FontSize::SMALL, Colors::WHITE);
            }
            m_display.draw_text_centered(229, "B3: see words again   B1: cancel", Display::FontSize::SMALL, TFT_GRAY);
            break;
        }

        case St::DONE:
            m_display.draw_text_centered(84, "Wallet created", Display::FontSize::MEDIUM, Colors::GREEN);
            if (v.address[0]) draw_address_rows(m_display, 120, v.address, TFT_CYAN);
            break;
        case St::CANCELLED:
            m_display.draw_text_centered(100, "Cancelled", Display::FontSize::MEDIUM, TFT_GRAY);
            m_display.draw_text_centered(128, "nothing was saved", Display::FontSize::SMALL, TFT_SILVER);
            break;
        default:
            m_display.draw_text_centered(100, "Failed", Display::FontSize::MEDIUM, Colors::RED);
            m_display.draw_text_centered(128, "nothing was saved", Display::FontSize::SMALL, TFT_SILVER);
            break;
    }
}

// Network switch requested by the companion app (target = m_confirm.mainnet).
void UIManager::render_network_confirm() {
    const bool main = m_confirm.mainnet;
    m_display.draw_text_centered(8, "SWITCH NETWORK?", Display::FontSize::MEDIUM, TFT_ORANGE);
    m_display.draw_hline(0, 30, Display::WIDTH, TFT_GRAY);
    m_display.draw_text_centered(44, "to", Display::FontSize::SMALL, TFT_GRAY);
    m_display.draw_text_centered(60, main ? "MAINNET" : "DEVNET", Display::FontSize::LARGE,
                                 main ? Colors::RED : Colors::YELLOW);
    if (main) {
        m_display.draw_text_centered(104, "REAL SOL and USDC.", Display::FontSize::SMALL, Colors::RED);
        m_display.draw_text_centered(124, "This Fuchey is a prototype:", Display::FontSize::SMALL, TFT_SILVER);
        m_display.draw_text_centered(138, "no PIN, key not encrypted.", Display::FontSize::SMALL, TFT_SILVER);
        m_display.draw_text_centered(160, "Use small amounts only.", Display::FontSize::SMALL, Colors::YELLOW);
    } else {
        m_display.draw_text_centered(110, "Test network:", Display::FontSize::SMALL, TFT_SILVER);
        m_display.draw_text_centered(124, "free test tokens,", Display::FontSize::SMALL, TFT_SILVER);
        m_display.draw_text_centered(138, "no real value.", Display::FontSize::SMALL, TFT_SILVER);
    }
    m_display.draw_text_centered(186, "Requested by the Fuchey app", Display::FontSize::SMALL, TFT_GRAY);
    m_display.draw_hline(0, 214, Display::WIDTH, TFT_GRAY);
    m_display.draw_text_centered(222, "B1 tap:SWITCH  2x/hold:NO", Display::FontSize::SMALL, TFT_GRAY);
}

namespace {
constexpr uint32_t ERASE_HOLD_MS = 3000;
}

bool UIManager::confirm_is_erase() const {
    return m_confirm.kind == Events::ConfirmKind::ERASE_WALLET ||
           m_confirm.kind == Events::ConfirmKind::FACTORY_RESET;
}

// Erase wallet / factory reset: red warning, B1 held 3 s fills the bar.
void UIManager::render_erase_confirm() {
    const bool factory = m_confirm.kind == Events::ConfirmKind::FACTORY_RESET;
    m_display.draw_text_centered(8, factory ? "FACTORY RESET?" : "ERASE WALLET?",
                                 Display::FontSize::MEDIUM, Colors::RED);
    m_display.draw_hline(0, 30, Display::WIDTH, TFT_GRAY);
    int y = 40;
    if (m_confirm.recipient[0]) {
        m_display.draw_text_centered(y, "Deletes this wallet:", Display::FontSize::SMALL, TFT_SILVER);
        draw_address_rows(m_display, y + 16, m_confirm.recipient, TFT_CYAN);
        y += 16 + 3 * 18 + 4;
    } else {
        y += 10;
    }
    m_display.draw_text_centered(y, "No recovery words =", Display::FontSize::SMALL, Colors::YELLOW);
    m_display.draw_text_centered(y + 14, "money lost forever.", Display::FontSize::SMALL, Colors::YELLOW);
    if (factory) {
        m_display.draw_text_centered(y + 32, "Also Wi-Fi, settings,", Display::FontSize::SMALL, TFT_SILVER);
        m_display.draw_text_centered(y + 46, "pairings and items.", Display::FontSize::SMALL, TFT_SILVER);
    }
    uint32_t pct = 0;
    if (m_erase_hold_start_ms) {
        const uint32_t now = static_cast<uint32_t>(esp_timer_get_time() / 1000);
        pct = std::min<uint32_t>(100, (now - m_erase_hold_start_ms) * 100 / ERASE_HOLD_MS);
        m_display.draw_progress_bar(20, 190, 200, 12, static_cast<uint8_t>(pct), Colors::RED);
    }
    m_display.draw_hline(0, 214, Display::WIDTH, TFT_GRAY);
    m_display.draw_text_centered(222, "HOLD B1 3s:ERASE  2x:NO", Display::FontSize::SMALL, TFT_GRAY);
}

// Wi-Fi asked for over Bluetooth: show the network name, join only on B1.
void UIManager::render_wifi_confirm() {
    m_display.draw_text_centered(8, "JOIN WI-FI?", Display::FontSize::MEDIUM, TFT_ORANGE);
    m_display.draw_hline(0, 30, Display::WIDTH, TFT_GRAY);
    m_display.draw_text_centered(48, "Network:", Display::FontSize::SMALL, TFT_SILVER);
    draw_address_rows(m_display, 70, m_confirm.recipient, TFT_CYAN);
    m_display.draw_text_centered(150, "Requested over Bluetooth", Display::FontSize::SMALL, TFT_GRAY);
    m_display.draw_text_centered(164, "by the Fuchey app.", Display::FontSize::SMALL, TFT_GRAY);
    m_display.draw_hline(0, 214, Display::WIDTH, TFT_GRAY);
    m_display.draw_text_centered(222, "B1 tap:JOIN  2x/hold:NO", Display::FontSize::SMALL, TFT_GRAY);
}

// Restore via the grid: show the wallet the words produce before saving.
void UIManager::render_restore_confirm() {
    m_display.draw_text_centered(8, "SAVE WALLET?", Display::FontSize::MEDIUM, TFT_ORANGE);
    m_display.draw_hline(0, 30, Display::WIDTH, TFT_GRAY);
    m_display.draw_text_centered(44, "Your words restore", Display::FontSize::SMALL, TFT_SILVER);
    m_display.draw_text_centered(58, "this wallet:", Display::FontSize::SMALL, TFT_SILVER);
    draw_address_rows(m_display, 82, m_confirm.recipient, TFT_CYAN);
    m_display.draw_text_centered(150, "Check it matches the address", Display::FontSize::SMALL, TFT_GRAY);
    m_display.draw_text_centered(164, "you expect before saving.", Display::FontSize::SMALL, TFT_GRAY);
    m_display.draw_hline(0, 214, Display::WIDTH, TFT_GRAY);
    m_display.draw_text_centered(222, "B1 tap:SAVE  2x/hold:NO", Display::FontSize::SMALL, TFT_GRAY);
}

void UIManager::render_export_confirm() {
    m_display.draw_text_centered(8, "EXPORT KEY?", Display::FontSize::MEDIUM, Colors::RED);
    m_display.draw_hline(0, 30, Display::WIDTH, TFT_GRAY);

    m_display.draw_text_centered(40, "DEBUG ONLY", Display::FontSize::SMALL, Colors::YELLOW);
    m_display.draw_text_centered(58, "Private key will", Display::FontSize::MEDIUM);
    m_display.draw_text_centered(76, "print to USB log", Display::FontSize::MEDIUM);

    m_display.draw_text_centered(100, "WALLET", Display::FontSize::SMALL, TFT_GRAY);
    draw_address_rows(m_display, 112, m_confirm.recipient, TFT_CYAN);

    m_display.draw_hline(0, 214, Display::WIDTH, TFT_GRAY);
    m_display.draw_text_centered(222, "B1 tap:EXPORT 2x/hold:NO", Display::FontSize::SMALL, TFT_GRAY);
}

void UIManager::render_tx_result() {
    bool ok = m_tx_result_ok;

    if (!ok) {
        // Paint-4 animation for failed transfers — centered, red on black
        m_display.draw_text_centered(8, "FAILED", Display::FontSize::MEDIUM, Colors::RED);
        m_display.draw_hline(0, 30, Display::WIDTH, TFT_GRAY);
        m_display.draw_bitmap((Display::WIDTH - 123) / 2, 56, 123, 30,
                              image_tx_fail_bits, Colors::RED);

        if (m_tx_result_msg[0]) m_display.draw_text_centered(140, m_tx_result_msg, Display::FontSize::MEDIUM);
        if (m_tx_result_recipient[0]) m_display.draw_text_centered(192, m_tx_result_recipient, Display::FontSize::SMALL, TFT_GRAY);
        return;
    }

    // Paint success frame — centered, green on black
    m_display.draw_text_centered(8, "SENT", Display::FontSize::MEDIUM, Colors::GREEN);
    m_display.draw_hline(0, 30, Display::WIDTH, TFT_GRAY);
    m_display.draw_bitmap((Display::WIDTH - 120) / 2, 56, 120, 29,
                          image_tx_success_bits, Colors::GREEN);

    // ── Transaction details ──
    char line1[32];
    char line2[56];
    if (m_tx_result_asset[0]) {
        snprintf(line1, sizeof(line1), "%s %s", m_tx_result_amount, m_tx_result_asset);
        snprintf(line2, sizeof(line2), "-> %s", m_tx_result_recipient);
    } else {
        line1[0] = '\0';
        line2[0] = '\0';
    }

    if (line1[0]) m_display.draw_text_centered(140, line1, Display::FontSize::MEDIUM);
    if (line2[0]) m_display.draw_text_centered(184, line2, Display::FontSize::SMALL, TFT_GRAY);
}

void UIManager::render_balance() {
    static constexpr Color kTransparent = 0xF81F;

    // Hero title, left-aligned like the mock, drawn once for every state.
    m_display.draw_gfx_text(22, 2, "BALANCE", &FreeMonoBold12pt7b, 2, 0x53FE);

    if (!m_balance_monitor) {
        m_display.draw_text_centered(100, "No balance service", Display::FontSize::MEDIUM);
        return;
    }

    if (m_wallet_address.empty()) {
        extern Fuchey::WalletCore* g_wallet_core_ptr;
        if (g_wallet_core_ptr) {
            auto addr = g_wallet_core_ptr->get_address();
            if (addr) m_wallet_address = *addr;
        }
    }

    if (m_wallet_address.empty()) {
        m_display.draw_text_centered(100, "No wallet setup", Display::FontSize::MEDIUM);
        m_display.draw_hline(0, 214, Display::WIDTH, TFT_GRAY);
        m_display.draw_text_centered(222, "B1:back", Display::FontSize::SMALL, TFT_GRAY);
        return;
    }

    if (!m_bal_fetched) {
        // Boot-style loading screen under the shared hero title: label +
        // left-to-right sliding block (sawtooth wrap) at the ~4fps throttle
        // below — progress is unknowable so it slides instead of filling.
        int fw = 0, fh = 0;
        m_display.gfx_text_bounds("Fetching...", &FreeSansBold9pt7b, 1, &fw, &fh);
        m_display.draw_gfx_text((Display::WIDTH - fw) / 2, 150,
                                "Fetching...", &FreeSansBold9pt7b, 1, TFT_CYAN);
        static constexpr int kBarX = 20, kBarY = 196;
        static constexpr int kBarW = Display::WIDTH - 40, kBarH = 16, kBlk = 40;
        m_display.draw_rect(kBarX, kBarY, kBarW, kBarH, Colors::WHITE);
        const uint32_t now =
            static_cast<uint32_t>(esp_timer_get_time() / 1000);
        const int range = kBarW - 2 - kBlk;
        // ~20px per 250ms frame => full sweep in ~2s, then wraps to the left.
        const int pos = static_cast<int>(((now / 250u) * 20u) % static_cast<uint32_t>(range));
        m_display.fill_rect(kBarX + 1 + pos, kBarY + 1, kBlk, kBarH - 2, TFT_CYAN);
        return;
    }

    if (!m_bal_ok) {
        m_display.draw_text_centered(8, "BALANCE", Display::FontSize::MEDIUM);
        m_display.draw_hline(0, 30, Display::WIDTH, TFT_GRAY);
        m_display.draw_text_centered(100, "Fetch failed", Display::FontSize::MEDIUM, Colors::RED);
        m_display.draw_text_centered(140, "Check WiFi, go back", Display::FontSize::SMALL, TFT_GRAY);
        m_display.draw_hline(0, 214, Display::WIDTH, TFT_GRAY);
        m_display.draw_text_centered(222, "B1:back", Display::FontSize::SMALL, TFT_GRAY);
        return;
    }

    // Lopaka "BALANCE" hero layout on the dark theme: large coin artwork
    // bleeding off the left edge, FreeMono title, FreeSans labels, and the
    // live on-chain balances at 6 decimals (no placeholders anywhere).
    char sol_buf[24], usdc_buf[24];
    snprintf(sol_buf, sizeof(sol_buf), "%.5f", m_bal_sol);
    snprintf(usdc_buf, sizeof(usdc_buf), "%.5f", m_bal_usdc);

    // Coin artwork first — mock sizes/positions (77px SOL at (8,48),
    // 81px USDC at (6,132)); rows shifted up ~5/18px vs the mock so the
    // 81px USDC art clears the 214 footer divider (mock has no footer).
    m_display.draw_sprite_transparent(8, 48, 77, 77, BalanceSolIcon_data, kTransparent);
    m_display.draw_sprite_transparent(6, 132, 81, 81, BalanceUsdcIcon_data, kTransparent);

    // Value renderer: size 2 right-aligned to x=236; only whale-sized
    // values that still overflow shrink to size 1 (right-aligned too).
    auto draw_fit_value = [&](const char* txt, int x, int y) {
        int vw = 0, vh = 0;
        m_display.gfx_text_bounds(txt, &FreeSans9pt7b, 2, &vw, &vh);
        int size = 2, vx = x;
        if (vx + vw > Display::WIDTH - 4) vx = Display::WIDTH - 4 - vw;
        if (vx < 0) {
            size = 1;
            m_display.gfx_text_bounds(txt, &FreeSans9pt7b, 1, &vw, &vh);
            vx = Display::WIDTH - 4 - vw;
            if (vx < 0) vx = 0;
        }
        m_display.draw_gfx_text(vx, y, txt, &FreeSans9pt7b, size, Colors::GREEN);
    };

    // SOL label + live value, always the same size as USDC.
    m_display.draw_gfx_text(89, 67, "SOL", &FreeSans9pt7b, 1, 0xF4E0);
    draw_fit_value(sol_buf, 86, 85);

    // USDC label + live value.
    m_display.draw_gfx_text(89, 149, "USDC", &FreeSans9pt7b, 1, 0x12B6);
    draw_fit_value(usdc_buf, 88, 167);

    m_display.draw_hline(0, 214, Display::WIDTH, TFT_GRAY);
    m_display.draw_text_centered(222, "B1:hub", Display::FontSize::SMALL, TFT_GRAY);
}

// ─── Pomodoro timer ─────────────────────────────────────────
// Poppins hero time (Bold, auto-fit size 3->2) + Regular labels.
// B3 (left) = +sec, B4 (right) = +min, B2 = confirm, B1 = back.
void UIManager::render_pomodoro() {
    using Phase = PomodoroTimer::Phase;
    const PomodoroSettings& s = m_pomo.settings();
    const Phase phase = m_pomo.phase();
    const uint32_t now = static_cast<uint32_t>(esp_timer_get_time() / 1000);
    // Colon blinks at 1Hz — flips only when the second changes, so no
    // extra redraws beyond the per-second pomo_tick() request.
    const bool colon = ((now / 1000) % 2) == 0;

    char hero[16]{};
    char step[24]{};
    char sub[40]{};
    const char* footer = "B1:back";
    Color hero_color = Colors::WHITE;
    uint8_t pct = 0;
    bool show_bar = false;

    auto fmt = [](char* out, size_t n, uint8_t m, uint8_t sec, bool c) {
        if (c) snprintf(out, n, "%02u:%02u", m, sec);
        else   snprintf(out, n, "%02u %02u", m, sec);
    };

    switch (phase) {
        case Phase::SetWork:
            snprintf(step, sizeof(step), "SET WORK TIME");
            fmt(hero, sizeof(hero), s.work_min, s.work_sec, colon);
            sub[0] = '\0'; // no sub-line on work setup
            footer = "B4:+min B3:+sec B2:ok";
            break;
        case Phase::SetBreak:
            snprintf(step, sizeof(step), "SET BREAK TIME");
            fmt(hero, sizeof(hero), s.brk_min, s.brk_sec, colon);
            snprintf(sub, sizeof(sub), "00:00 = Skip Break");
            footer = "B4:+min B3:+sec B2:ok";
            break;
        case Phase::SetLoops:
            snprintf(step, sizeof(step), "SET LOOPS");
            snprintf(hero, sizeof(hero), "x%u", s.loops);
            sub[0] = '\0'; // summary lives on the Ready screen
            footer = "B4:+ B3:- B2:ok";
            break;
        case Phase::Ready:
            snprintf(step, sizeof(step), "READY?");
            fmt(hero, sizeof(hero), s.work_min, s.work_sec, true);
            snprintf(sub, sizeof(sub), "Break %02u:%02u - x%u",
                     s.brk_min, s.brk_sec, s.loops);
            footer = "B2:start B1:back";
            break;
        case Phase::RunWork:
        case Phase::RunBreak: {
            const bool work = (phase == Phase::RunWork);
            const uint32_t total = work ? m_pomo.work_ms() : m_pomo.break_ms();
            const uint32_t rem = m_pomo.remaining_ms();
            snprintf(step, sizeof(step), "%s %u/%u",
                     work ? "WORK" : "BREAK", m_pomo.loop_index(), s.loops);
            fmt(hero, sizeof(hero),
                static_cast<uint8_t>(rem / 60000),
                static_cast<uint8_t>((rem / 1000) % 60), colon);
            snprintf(sub, sizeof(sub), work ? "STAY FOCUSED" : "relax");
            if (total > 0) pct = static_cast<uint8_t>(100 - (100 * rem / total));
            show_bar = true;
            hero_color = work ? Colors::WHITE : TFT_CYAN;
            footer = "B2:pause B1:cancel";
            break;
        }
        case Phase::Paused:
            snprintf(step, sizeof(step), "PAUSED");
            fmt(hero, sizeof(hero),
                static_cast<uint8_t>(m_pomo.remaining_ms() / 60000),
                static_cast<uint8_t>((m_pomo.remaining_ms() / 1000) % 60), true);
            snprintf(sub, sizeof(sub), "%s %u/%u",
                     m_pomo.paused_from() == Phase::RunWork ? "work" : "break",
                     m_pomo.loop_index(), s.loops);
            footer = "B2:resume B1:cancel";
            break;
        case Phase::Done:
            snprintf(step, sizeof(step), "DONE!");
            snprintf(hero, sizeof(hero), "x%u/%u", s.loops, s.loops);
            snprintf(sub, sizeof(sub), "nice work");
            hero_color = Colors::GREEN;
            footer = "B2:again B1:menu";
            break;
    }

    m_display.draw_text_centered(8, "POMODORO", Display::FontSize::MEDIUM);
    m_display.draw_hline(0, 30, Display::WIDTH, TFT_GRAY);

    gfx_centered(m_display, 42, step, &PoppinsBold9pt7b, TFT_ORANGE);

    // Hero time: largest Poppins Bold size that fits with side margins.
    int tw = 0, th = 0, hs = 3;
    m_display.gfx_text_bounds(hero, &PoppinsBold9pt7b, hs, &tw, &th);
    if (tw > Display::WIDTH - 16) {
        hs = 2;
        m_display.gfx_text_bounds(hero, &PoppinsBold9pt7b, hs, &tw, &th);
    }
    // Screens without a sub-line (SET WORK / SET LOOPS) center the hero
    // vertically in the content area (y 30..214) instead of parking at y=72.
    int hero_y = 72;
    if (sub[0] == '\0') {
        hero_y = 30 + (184 - th) / 2;
    }
    m_display.draw_gfx_text((Display::WIDTH - tw) / 2, hero_y,
                            hero, &PoppinsBold9pt7b, hs, hero_color);

    if (sub[0] != '\0') {
        gfx_centered(m_display, 152, sub, &PoppinsRegular9pt7b, TFT_SILVER);
    }
    if (show_bar) {
        m_display.draw_progress_bar(20, 176, 200, 14, pct,
                                    hero_color == TFT_CYAN ? TFT_CYAN : TFT_ORANGE);
    }

    m_display.draw_hline(0, 214, Display::WIDTH, TFT_GRAY);
    m_display.draw_text_centered(222, footer, Display::FontSize::SMALL, TFT_GRAY);
}

// ─── BLE HID media remote (port of badge-hackgdl-2025 hid_device) ───
// Media keys only: Vol Up / Vol Down / Play-Pause via consumer report.
// B3/B4 moves cursor, B2 sends press+release, B1 stops BLE + back to menu.
namespace {
// Hold-to-repeat timing for the HID remote (mirrors Pomodoro hold-repeat):
// first repeat after a short pause, then a steady stream while B2 is held.
constexpr uint32_t HID_REPEAT_START_MS = 400;
constexpr uint32_t HID_REPEAT_RATE_MS = 120;
// Badge-style focus fill (bright HID blue, cf. badge-hackgdl-2025 HID screen).
constexpr Color HID_FOCUS_BLUE = 0x033F;
constexpr uint8_t HID_ROWS = 4;   // Vol Up, Vol Down, Play/Pause, Bluetooth switch
constexpr uint8_t HID_BT_ROW = 3;

// Media Remote Bluetooth switch, remembered across restarts (default ON,
// which is how the remote always behaved before the switch existed).
bool hid_bt_saved_on() {
    nvs_handle_t h;
    uint8_t on = 1;
    if (nvs_open("fuchey_ble", NVS_READONLY, &h) == ESP_OK) {
        (void)nvs_get_u8(h, "hid_on", &on);
        nvs_close(h);
    }
    return on != 0;
}

void hid_bt_save(bool on) {
    nvs_handle_t h;
    if (nvs_open("fuchey_ble", NVS_READWRITE, &h) != ESP_OK) return;
    nvs_set_u8(h, "hid_on", on ? 1 : 0);
    nvs_commit(h);
    nvs_close(h);
}
} // namespace

// Start the Media Remote's Bluetooth. One Bluetooth stack: the app link
// pauses while the remote is on and comes back when it goes off.
bool UIManager::hid_bt_start() {
    if (m_hid_started) return true;
    if (blelink_is_started()) {
        blelink_end();
        m_ble_paused_for_hid = true;
    }
    m_hid_started = blehid_begin();
    if (!m_hid_started && m_ble_paused_for_hid) {
        m_ble_paused_for_hid = false;
        if (!blelink_begin()) ESP_LOGE(TAG, "[BLE] app link failed to restart");
    }
    return m_hid_started;
}

void UIManager::hid_bt_stop() {
    m_hid_repeating = false; // no repeat stream survives Bluetooth going off
    if (m_hid_started) {
        blehid_end();
        m_hid_started = false;
    }
    m_hid_connected = false;
    if (m_ble_paused_for_hid) {
        m_ble_paused_for_hid = false;
        if (!blelink_begin()) ESP_LOGE(TAG, "[BLE] app link failed to restart");
    }
}

// One press+release pair for a control row (badge sends true then false).
void UIManager::hid_send_row(uint8_t row) {
    if (row == 0) {
        blehid_volume_up(true);
        blehid_volume_up(false);
        ESP_LOGI(TAG, "[HID] Vol Up sent (connected=%d)", blehid_is_connected());
    } else if (row == 1) {
        blehid_volume_down(true);
        blehid_volume_down(false);
        ESP_LOGI(TAG, "[HID] Vol Down sent (connected=%d)", blehid_is_connected());
    } else {
        blehid_play_pause(true);
        blehid_play_pause(false);
        ESP_LOGI(TAG, "[HID] Play/Pause sent (connected=%d)", blehid_is_connected());
    }
}

// Repeat pump, called from run() while HID_REMOTE is open. Never blocks.
void UIManager::hid_tick(uint32_t now_ms) {
    if (!m_hid_repeating) {
        return;
    }
    if (!blehid_is_connected()) {
        // Link dropped mid-hold: stop quietly (RELEASE disarms the rest).
        m_hid_repeating = false;
        return;
    }
    if (static_cast<int32_t>(now_ms - m_hid_repeat_next_ms) >= 0) {
        hid_send_row(m_hid_repeat_row);
        m_hid_repeat_next_ms = now_ms + HID_REPEAT_RATE_MS;
        m_last_idle_cycle_ms = now_ms; // a long hold is activity, not idle
    }
}

void UIManager::handle_hid_button(const ButtonState& btn) {
    // B2 release ends a hold-repeat stream.
    if (btn.id == ButtonId::B2_MENU_SELECT && btn.event == ButtonEvent::RELEASE) {
        m_hid_repeating = false;
        return;
    }
    if (btn.event != ButtonEvent::PRESS) {
        return;
    }
    m_last_idle_cycle_ms = static_cast<uint32_t>(esp_timer_get_time() / 1000);
    if (btn.id == ButtonId::B1_TX_BACK) {
        m_hid_repeating = false;
        go_back(); // set_screen() stops BLE
        return;
    }
    if (btn.id == ButtonId::B3_PREV) {
        m_hid_repeating = false;
        m_hid_index = static_cast<uint8_t>((m_hid_index + HID_ROWS - 1) % HID_ROWS);
        request_redraw();
        return;
    }
    if (btn.id == ButtonId::B4_NEXT) {
        m_hid_repeating = false;
        m_hid_index = static_cast<uint8_t>((m_hid_index + 1) % HID_ROWS);
        request_redraw();
        return;
    }
    if (btn.id == ButtonId::B2_MENU_SELECT && m_hid_index == HID_BT_ROW) {
        m_hid_repeating = false;
        if (m_hid_on) {
            hid_bt_stop();
            m_hid_on = false;
        } else {
            m_hid_on = hid_bt_start();
            if (!m_hid_on) ESP_LOGE(TAG, "[HID] BT init failed");
        }
        hid_bt_save(m_hid_on);
        ESP_LOGI(TAG, "[HID] Bluetooth %s", m_hid_on ? "ON" : "OFF");
        request_redraw();
        return;
    }
    if (btn.id == ButtonId::B2_MENU_SELECT && !m_hid_on) {
        return; // media keys do nothing while Bluetooth is off
    }
    if (btn.id == ButtonId::B2_MENU_SELECT) {
        hid_send_row(m_hid_index); // tap = single step (unchanged)
        // Arm hold-to-repeat; RELEASE disarms (LONG_PRESS ignored so the
        // stream keeps running while still held).
        m_hid_repeating = true;
        m_hid_repeat_row = m_hid_index;
        m_hid_repeat_next_ms =
            static_cast<uint32_t>(esp_timer_get_time() / 1000) + HID_REPEAT_START_MS;
        request_redraw();
    }
}

// Badge-style layout (cf. badge-hackgdl-2025 HID screen photo):
// title + device name + status dot/text, icon rows with a blue focus box,
// button-hint footer. Icons: speaker masks (HidIcons.hpp), play/pause drawn
// with primitives (triangle + twin bars).
void UIManager::render_hid() {
    static constexpr const char* kRows[3] = {"Vol Up", "Vol Down", "Play/Pause"};
    static constexpr int kBoxX = 16, kBoxW = Display::WIDTH - 32, kBoxH = 28;
    static constexpr int kIconX = 28, kIconW = 20, kIconH = 16;
    static constexpr int kTextX = 56;
    char name[24]{};
    blehid_get_device_name(name, sizeof(name));

    m_display.draw_text_centered(8, "MEDIA REMOTE", Display::FontSize::MEDIUM);
    m_display.draw_hline(0, 30, Display::WIDTH, TFT_GRAY);

    char line[40];
    snprintf(line, sizeof(line), "%s", name[0] ? name : "FUCHEY_HID");
    m_display.draw_text_centered(40, line, Display::FontSize::MEDIUM, TFT_CYAN);

    // Status dot + text centered as one unit (SMALL = 6px/char).
    const bool connected = blehid_is_connected();
    m_hid_connected = connected;
    const char* st = !m_hid_on ? "Bluetooth off" : connected ? "Connected" : "Waiting for pair...";
    const Color st_color = !m_hid_on ? TFT_GRAY : connected ? Colors::GREEN : TFT_ORANGE;
    const int st_w = 7 + 4 + static_cast<int>(strlen(st)) * 6;
    const int st_x = (Display::WIDTH - st_w) / 2;
    m_display.draw_bitmap(st_x, 62, 7, 7, HidIconDot, st_color);
    m_display.draw_text(st_x + 11, 62, st, Display::FontSize::SMALL, st_color);

    for (int i = 0; i < 3; ++i) {
        const int y = 82 + i * 30;
        const bool focused = (m_hid_index == i);
        if (focused) {
            m_display.fill_rect(kBoxX, y - 5, kBoxW, kBoxH, HID_FOCUS_BLUE);
        }
        // Icon color: white on the blue focus box, per-row color otherwise
        // (white / cyan / yellow, like the badge screen).
        Color icon = Colors::WHITE;
        if (!focused) {
            icon = (i == 1) ? TFT_CYAN : (i == 2) ? Colors::YELLOW : Colors::WHITE;
        }
        if (!m_hid_on && !focused) icon = TFT_GRAY;   // keys are idle while off
        const int iy = y + (kBoxH - 10 - kIconH) / 2 + 2;
        if (i == 0) {
            m_display.draw_bitmap(kIconX, iy, kIconW, kIconH, HidIconVolUp, icon);
        } else if (i == 1) {
            m_display.draw_bitmap(kIconX, iy, kIconW, kIconH, HidIconVolDown, icon);
        } else {
            // Play triangle + pause bars, yellow like the badge screen.
            m_display.fill_triangle(kIconX, iy, kIconX, iy + kIconH - 1,
                                    kIconX + 9, iy + (kIconH - 1) / 2, icon);
            m_display.fill_rect(kIconX + 12, iy, 3, kIconH, icon);
            m_display.fill_rect(kIconX + 17, iy, 3, kIconH, icon);
        }
        m_display.draw_text(kTextX, y, kRows[i], Display::FontSize::MEDIUM,
                            focused ? Colors::WHITE : (m_hid_on ? TFT_SILVER : TFT_GRAY));
    }
    {
        // Row 4: Bluetooth switch for the remote.
        const int y = 82 + 3 * 30;
        const bool focused = (m_hid_index == HID_BT_ROW);
        if (focused) {
            m_display.fill_rect(kBoxX, y - 5, kBoxW, kBoxH, HID_FOCUS_BLUE);
        }
        m_display.draw_text(kIconX, y + 2, "BT", Display::FontSize::SMALL,
                            focused ? Colors::WHITE : TFT_CYAN);
        m_display.draw_text(kTextX, y, m_hid_on ? "Bluetooth: ON" : "Bluetooth: OFF",
                            Display::FontSize::MEDIUM,
                            focused ? Colors::WHITE : (m_hid_on ? Colors::GREEN : TFT_ORANGE));
    }

    m_display.draw_hline(0, 214, Display::WIDTH, TFT_GRAY);
    m_display.draw_text_centered(222, "B2:Select B3/B4:Nav B1:Back",
                                 Display::FontSize::SMALL, TFT_GRAY);
}

void UIManager::render_badge() {
    static constexpr Color kTransparent = 0xF81F;
    m_display.draw_text_centered(8, "BADGE", Display::FontSize::MEDIUM);
    m_display.draw_hline(0, 30, Display::WIDTH, TFT_GRAY);
    m_display.draw_sprite_transparent((Display::WIDTH - 96) / 2, 52, 96, 96,
                                      BadgeIcon_data, kTransparent);
    m_display.draw_text_centered(160, "Badge", Display::FontSize::MEDIUM);
    m_display.draw_text_centered(186, "Coming soon", Display::FontSize::SMALL, TFT_GRAY);
    m_display.draw_hline(0, 214, Display::WIDTH, TFT_GRAY);
    m_display.draw_text_centered(222, "B1:menu", Display::FontSize::SMALL, TFT_GRAY);
}

// ─── Worlds Fair banner (static full-screen image) ──────────
// render() clear()s + flush()es around us; one full flush (~115ms @8MHz)
// is fine for a static image.
void UIManager::render_fair_pass() {
    m_display.draw_sprite(0, 0, FairPass.w, FairPass.h, FairPass.data);
}

// ─── Home screen (Pass_design bg + clock/date/weather + animated Yeti) ─
// Self-flushing: because the background is a photo, every overlay redraw
// first restores its bg crop via draw_sprite_crop (a black clear would
// leave a box), then draws, then flush_window()s only that region.
// Clock/date/weather live on ONE frosted band (pre-blurred PassBlurTop asset
// covers y 0..130) so overlapping pads can't clobber each other.
void UIManager::render_home() {
    // Exact lopaka placement: time (5,4) size 3, date (5,53) size 2,
    // temp (5,88) size 2, icon 30x32 at (88,88), yeti 120x120 at (133,111).
    // Frosted pill hugs the glyphs (pad 1), not a filled band.
    static constexpr int kTimeX = 5,   kTimeY = 4, kTimeScale = 3;
    static constexpr int kDateX = 5,   kDateY = 53, kDateSize = 2;
    static constexpr int kWx = 5,      kWy = 88, kWSize = 2;
    static constexpr int kIx = 88,     kIy = 88;
    static constexpr Color kClock = 0xFFE0;  // yellow

    uint32_t now = static_cast<uint32_t>(esp_timer_get_time() / 1000);
    // Mood anim: idle / Happy Yeti (96x96 drawn at 1.25x) vs DND Yeti
    // (120x120); all fill the same 120x120 box at (133,111) (see draw_home_yeti).
    const Mood mood = m_behaviour.home_mood(now, m_dnd_mode);
    // Character switched or its pack replaced (companion app): restart the clip.
    if (refresh_character()) m_home_started = false;
    const SpriteAnim* want_anim = m_pack                ? &m_pack_anims[static_cast<uint8_t>(mood)]
                                : mood == Mood::Dnd   ? &DndAnim
                                : mood == Mood::Happy ? &kHappyClip
                                                      : &YetiIdle96;
    // Wardrobe or item files changed (companion app): rebuild the screen.
    if (m_wear.refresh()) m_home_chrome = false;
    if (!m_home_started) {
        m_home_yeti.set_anim(want_anim, now);
        m_home_started = true;
        m_home_mood = mood;
        m_home_chrome = false;
    }
    if (m_home_mood != mood) {
        // Mood flipped while home was live: swap anim + force full chrome
        // rebuild (bg/crop state is wiped by the chrome path below).
        m_home_yeti.set_anim(want_anim, now);
        m_home_mood = mood;
        m_home_chrome = false;
    }

    time_t t = time(nullptr);
    struct tm ti{};
    const bool synced = (t > 100000 && localtime_r(&t, &ti));

    char buf[16];
    if (synced) {
        int h12 = ti.tm_hour % 12;
        if (h12 == 0) h12 = 12;
        snprintf(buf, sizeof(buf), "%d:%02d %s", h12, ti.tm_min,
                 ti.tm_hour < 12 ? "AM" : "PM");
    } else {
        snprintf(buf, sizeof(buf), "--:--");
    }
    char dbuf[16];
    if (synced) {
        strftime(dbuf, sizeof(dbuf), "%d %a", &ti); // "09 Wed"
    } else {
        dbuf[0] = '\0';
    }
    const int minute = synced ? ti.tm_hour * 60 + ti.tm_min : -1;

    // Weather text + condition icon (dynamic).
    char wbuf[16];
    uint8_t wcode = 255;
    const SpritePixel* wbits = nullptr;
    if (m_weather_temp < -100.0f) {
        snprintf(wbuf, sizeof(wbuf), "-- C");
    } else {
        snprintf(wbuf, sizeof(wbuf), "%.0f C", static_cast<double>(m_weather_temp));
        wcode = m_weather_code;
        wbits = home_weather_bits(wcode);
    }
    if (!m_wifi_up) {
        // Offline: say so (and where to fix it) instead of blank rows.
        if (!synced) {
            snprintf(dbuf, sizeof(dbuf), "No WiFi");
            snprintf(wbuf, sizeof(wbuf), "Use app");
        } else {
            snprintf(wbuf, sizeof(wbuf), "No WiFi");
        }
        wcode = 254;
        wbits = nullptr;
    }

    // Fixed lopaka geometry: time size 3 left-aligned (even the widest
    // "12:59 PM" fits from x=0), date/temp size 2 below it.
    static constexpr int scale = kTimeScale;
    int tw = 0, th = 0;
    m_display.gfx_text_bounds(buf, &FreeSansBold9pt7b, scale, &tw, &th);
    const int tx = kTimeX;
    // Three tight frosted rows (time / date / weather) instead of one band,
    // so empty space right of short rows stays sharp photo. The band bbox
    // below is only the sharp-restore + SPI flush envelope.
    int dw = 0, dh = 0, ww = 0, wh = 0;
    m_display.gfx_text_bounds(dbuf, &FreeSansBold9pt7b, kDateSize, &dw, &dh);
    m_display.gfx_text_bounds(wbuf, &FreeSansBold9pt7b, kWSize, &ww, &wh);
    const int r1x = tx - 1, r1y = kTimeY - 1, r1w = tw + 2, r1h = th + 2;
    const bool has_date = (dw > 0 && dh > 0);
    const int r2x = kDateX - 1, r2y = kDateY - 1, r2w = dw + 2, r2h = dh + 2;
    int qx0 = kWx, qy0 = kWy, qx1 = kWx + ww, qy1 = kWy + wh;
    if (wbits != nullptr) {
        qx0 = std::min(qx0, kIx); qy0 = std::min(qy0, kIy);
        qx1 = std::max(qx1, kIx + kWeatherIconW);
        qy1 = std::max(qy1, kIy + kWeatherIconH);
    }
    const int r3x = qx0 - 1, r3y = qy0 - 1;
    const int r3w = (qx1 - qx0) + 2, r3h = (qy1 - qy0) + 2;
    int px = r1x, py = r1y, pr = r1x + r1w, pb = r1y + r1h;
    auto grow = [&](int x, int y, int w, int h) {
        if (w <= 0 || h <= 0) return;
        px = std::min(px, x); py = std::min(py, y);
        pr = std::max(pr, x + w); pb = std::max(pb, y + h);
    };
    if (has_date) grow(r2x, r2y, r2w, r2h);
    grow(r3x, r3y, r3w, r3h);
    const int pw = pr - px, ph = pb - py;
    auto frost_rows = [&]() {
        m_display.draw_sprite_crop(r1x, r1y, PassBlurTop.w, r1x, r1y, r1w, r1h,
                                   PassBlurTop.data);
        if (has_date) {
            m_display.draw_sprite_crop(r2x, r2y, PassBlurTop.w, r2x, r2y, r2w, r2h,
                                       PassBlurTop.data);
        }
        m_display.draw_sprite_crop(r3x, r3y, PassBlurTop.w, r3x, r3y, r3w, r3h,
                                   PassBlurTop.data);
    };
    auto draw_texts = [&]() {
        m_display.draw_gfx_text(tx, kTimeY, buf, &FreeSansBold9pt7b, scale, kClock);
        m_display.draw_gfx_text(kDateX, kDateY, dbuf, &FreeSansBold9pt7b, kDateSize, kClock);
        m_display.draw_gfx_text(kWx, kWy, wbuf, &FreeSansBold9pt7b, kWSize, kClock);
        if (wbits != nullptr) {
            m_display.draw_sprite_transparent(kIx, kIy, kWeatherIconW, kWeatherIconH,
                                              wbits, kWeatherTransparent);
        }
    };

    if (!m_home_chrome) {
        // Frosted band comes from a pre-blurred asset (PassBlurTop covers
        // y 0..130) — deterministic on every boot, no heap or pixel math here.
        ESP_LOGI(TAG, "HOME chrome: band=(%d,%d %dx%d) free_blk=%u",
                 px, py, pw, ph,
                 (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL));
        m_display.draw_sprite(0, 0, PassDesign.w, PassDesign.h, PassDesign.data);
        frost_rows();
        draw_texts();
        draw_home_yeti(m_home_yeti.current_frame());
        m_display.flush();
        m_home_chrome = true;
        m_home_last_frame = m_home_yeti.current_frame();
        home_yeti_rect(m_home_last_frame, m_home_yx, m_home_yy, m_home_yw, m_home_yh);
        m_home_last_minute = minute;
        m_home_tx = px; m_home_ty = py; m_home_tw = pw; m_home_th = ph;
        snprintf(m_home_wbuf, sizeof(m_home_wbuf), "%s", wbuf);
        m_home_wcode = wcode;
        snprintf(m_home_dbuf, sizeof(m_home_dbuf), "%s", dbuf);
        return;
    }

    if (minute != m_home_last_minute || strcmp(dbuf, m_home_dbuf) != 0 ||
        strcmp(wbuf, m_home_wbuf) != 0 || wcode != m_home_wcode) {
        // Union old + new frosted bands, sharp-restore it, then frost the
        // new band — shrunken strings leave no blurred remnants.
        const int rx = std::min(m_home_tx, px);
        const int ry = std::min(m_home_ty, py);
        const int rr = std::max(m_home_tx + m_home_tw, px + pw);
        const int rb = std::max(m_home_ty + m_home_th, py + ph);
        const int rw = rr - rx, rh = rb - ry;
        m_display.draw_sprite_crop(rx, ry, PassDesign.w, rx, ry, rw, rh, PassDesign.data);
        frost_rows();
        draw_texts();
        m_display.flush_window(rx, ry, rw, rh);
        m_home_last_minute = minute;
        m_home_tx = px; m_home_ty = py; m_home_tw = pw; m_home_th = ph;
        snprintf(m_home_wbuf, sizeof(m_home_wbuf), "%s", wbuf);
        m_home_wcode = wcode;
        snprintf(m_home_dbuf, sizeof(m_home_dbuf), "%s", dbuf);
    }

    if (!m_home_yeti.tick(now)) return; // frame unchanged → zero SPI
    const uint8_t fr = m_home_yeti.current_frame();
    if (fr == m_home_last_frame) return;
    m_home_last_frame = fr;

    // Restore the photo under last frame's Yeti + items and this frame's,
    // then redraw. Items can reach past the Yeti box (hats, held items), so
    // if that box touches the frosted text rows, those are redrawn too.
    int nx, ny, nw, nh;
    home_yeti_rect(fr, nx, ny, nw, nh);
    const int rx = std::max(0, std::min(nx, m_home_yx));
    const int ry = std::max(0, std::min(ny, m_home_yy));
    const int rr = std::min(Display::WIDTH, std::max(nx + nw, m_home_yx + m_home_yw));
    const int rb = std::min(Display::HEIGHT, std::max(ny + nh, m_home_yy + m_home_yh));
    if (rr <= rx || rb <= ry) return;
    m_display.draw_sprite_crop(rx, ry, PassDesign.w, rx, ry, rr - rx, rb - ry, PassDesign.data);
    const bool touches_text = rx < m_home_tx + m_home_tw && m_home_tx < rr &&
                              ry < m_home_ty + m_home_th && m_home_ty < rb;
    if (touches_text) {
        frost_rows();
        draw_texts();
    }
    draw_home_yeti(fr);
    m_display.flush_window(rx, ry, rr - rx, rb - ry);
    m_home_yx = nx; m_home_yy = ny; m_home_yw = nw; m_home_yh = nh;
}

// ─── Home Yeti + worn items ────────────────────────────────
// Idle mood: the original 96×96 frames (same grid as the website's
// yeti.png) drawn at 1.25× into the old 120×120 box, with every worn
// item's back layer behind and front layer on top. The idle animation
// bobs the upper body; kYetiIdleDy moves the items with it.
// DND keeps its own 120×120 art and Happy its own 96×96 frames (drawn at
// 1.25× like idle). Their body poses differ, so only head items (hat,
// headwear) are worn there, shifted by the clip's measured head offset
// (HeadAnchors.hpp, from scripts/head_anchors.py).
namespace {
constexpr int kHomeYetiX = 133, kHomeYetiY = 111;      // same box as before
constexpr int kHomeScaleNum = 5, kHomeScaleDen = 4;    // 96 → 120
constexpr Color kHomeTransparent = 0xF81F;
// Upper-body offset (grid px) of each idle frame vs yeti.png, measured
// from the frames: 0 = same pose as the website's art.
constexpr int8_t kYetiIdleDy[12] = {0, 1, 2, 0, 1, 1, 1, 1, 1, 1, 1, 0};
constexpr int    kYetiLegsY = 70;     // rows from here down (legs, feet) never move

CharacterPose home_pose(uint8_t frame) {
    CharacterPose p;
    p.origin_x  = kHomeYetiX;
    p.origin_y  = kHomeYetiY;
    p.scale_num = kHomeScaleNum;
    p.scale_den = kHomeScaleDen;
    p.dy        = frame < sizeof(kYetiIdleDy) ? kYetiIdleDy[frame] : 0;
    p.still_from_y = kYetiLegsY;
    return p;
}
} // namespace

// A marketplace character other than the Yeti: its pack (FCP1) is drawn
// 1:1 into the same 120×120 box, which is the item grid at 1.25×, and
// every frame carries its head offset. Idle moves every item with that
// offset (legs and below stay put); happy / DND wear head items only,
// like the Yeti.
bool UIManager::refresh_character() {
    const std::string want = wardrobe().character();
    const uint32_t gen = item_store().pack_generation();
    if (want == m_home_char && gen == m_home_pack_gen) return false;
    const bool was_pack = m_pack != nullptr;
    m_home_char = want;
    m_home_pack_gen = gen;
    m_pack.reset();
    if (!ItemStore::is_builtin(want.c_str())) {
        auto pack = std::make_unique<CharacterPack>();
        if (item_store().load_pack(want.c_str(), *pack)) {
            for (uint8_t m = 0; m < CharacterPack::MOOD_COUNT; ++m) {
                const auto& c = pack->clip(static_cast<CharacterPack::Mood>(m));
                m_pack_anims[m] = {nullptr, c.w, c.h, static_cast<uint8_t>(c.frames.size()), c.fps, true};
            }
            m_pack = std::move(pack);
            ESP_LOGI(TAG, "Home character: %s", want.c_str());
        } else {
            ESP_LOGW(TAG, "Home character %s has no usable pack: showing the Yeti", want.c_str());
        }
    }
    return was_pack || m_pack != nullptr;
}

const CharacterPack::Clip& UIManager::pack_clip() const {
    const auto m = m_home_mood == Mood::Dnd   ? CharacterPack::DND
                 : m_home_mood == Mood::Happy ? CharacterPack::HAPPY
                                              : CharacterPack::IDLE;
    return m_pack->clip(m);
}

CharacterPose UIManager::home_item_pose(uint8_t frame) const {
    if (m_pack) {
        const auto& clip = pack_clip();
        CharacterPose p = home_pose(0);
        p.dx = frame < clip.frames.size() ? clip.frames[frame].dx : 0;
        p.dy = frame < clip.frames.size() ? clip.frames[frame].dy : 0;
        const bool idle = m_home_mood == Mood::Idle;
        p.still_from_y = idle ? m_pack->legs_y() : 1 << 20;
        p.head_only = !idle;
        return p;
    }
    if (m_home_mood == Mood::Idle) return home_pose(frame);
    const HeadAnchors& a = m_home_mood == Mood::Dnd ? DndAnimHead : HappyAnimHead;
    CharacterPose p = home_pose(0);
    p.dx = frame < a.frames ? a.dx[frame] : 0;
    p.dy = frame < a.frames ? a.dy[frame] : 0;
    p.still_from_y = 1 << 20;   // head items: move with the head
    p.head_only = true;
    return p;
}

void UIManager::home_yeti_rect(uint8_t frame, int& x, int& y, int& w, int& h) const {
    x = kHomeYetiX; y = kHomeYetiY; w = 120; h = 120;
    int ix, iy, iw, ih;
    if (m_wear.bounds(home_item_pose(frame), ix, iy, iw, ih)) {
        const int r = std::max(x + w, ix + iw), b = std::max(y + h, iy + ih);
        x = std::min(x, ix);
        y = std::min(y, iy);
        w = r - x;
        h = b - y;
    }
}

void UIManager::draw_home_yeti(uint8_t frame) {
    if (m_pack) {
        const CharacterPose pose = home_item_pose(frame);
        m_wear.draw_back(m_display, pose);
        m_pack->draw(m_display, pack_clip(), frame, kHomeYetiX, kHomeYetiY);
        m_wear.draw_front(m_display, pose);
        return;
    }
    const SpritePixel* f = m_home_yeti.frame_data(frame);
    if (f == nullptr) return;
    const CharacterPose pose = home_item_pose(frame);
    m_wear.draw_back(m_display, pose);
    if (m_home_mood == Mood::Dnd) {
        m_display.draw_sprite_transparent(kHomeYetiX, kHomeYetiY, DndAnim.w, DndAnim.h,
                                          f, kHomeTransparent);
        m_wear.draw_front(m_display, pose);
        return;
    }
    if (m_home_mood == Mood::Happy) {
        // 96 grid like idle, drawn at the same 1.25x.
        m_display.draw_sprite_scaled_transparent(kHomeYetiX, kHomeYetiY, HappyAnim.w, HappyAnim.h,
                                                 f, kHomeTransparent, kHomeScaleNum, kHomeScaleDen);
        m_wear.draw_front(m_display, pose);
        return;
    }
    m_display.draw_sprite_scaled_transparent(kHomeYetiX, kHomeYetiY, YetiIdle96.w, YetiIdle96.h,
                                             f, kHomeTransparent, kHomeScaleNum, kHomeScaleDen);
    m_wear.draw_front(m_display, pose);
}

// ─── Setup wizard renderer (Poppins mix, all FreeSans-free) ───
void UIManager::render_setup() {
    switch (m_setup_stage) {

        case SetupStage::WIFI_PROMPT:
            // Step 1: Ask for WiFi
            setup_header(m_display);
            gfx_centered(m_display, 46, "Step 1", &PoppinsBold9pt7b, TFT_ORANGE);
            gfx_centered(m_display, 72, "Connect to WiFi", &PoppinsBold9pt7b, Colors::WHITE);
            gfx_centered(m_display, 104, "Fuchey app: Device setup", &PoppinsRegular9pt7b, TFT_SILVER);
            gfx_centered(m_display, 134, "or serial @ 115200:", &PoppinsRegular9pt7b, TFT_GRAY);
            command_pill(m_display, 164, "w <SSID> <Password>", &PoppinsRegular9pt7b, TFT_CYAN);
            gfx_centered(m_display, 222, "Step 1 of 3", &PoppinsRegular9pt7b, TFT_GRAY);
            break;

        case SetupStage::WIFI_CONNECTING: {
            // Static screen: full-screen redraws are slow on SPI, so no
            // animated dots here — repaint happens on stage change only.
            setup_header(m_display);
            gfx_centered(m_display, 52, "Connecting...", &PoppinsBold9pt7b, Colors::WHITE);

            // SSID is user data: trim with "..." so wide names can't overflow.
            command_pill(m_display, 84,
                         fit_gfx(m_display, m_connecting_ssid, &PoppinsRegular9pt7b,
                                 Display::WIDTH - 32),
                         &PoppinsRegular9pt7b, Colors::WHITE);

            gfx_centered(m_display, 124, "Waiting for IP...", &PoppinsRegular9pt7b, TFT_GRAY);

            // Static empty progress bar (frame only)
            m_display.draw_progress_bar(20, 180, 200, 16, 0, TFT_CYAN);
            gfx_centered(m_display, 222, "Step 1 of 3", &PoppinsRegular9pt7b, TFT_GRAY);
            break;
        }

        case SetupStage::WALLET_PROMPT:
            setup_header(m_display);
            gfx_centered(m_display, 44, "WiFi: OK", &PoppinsBold9pt7b, Colors::GREEN);
            gfx_centered(m_display, 72, "Step 2", &PoppinsBold9pt7b, TFT_ORANGE);
            gfx_centered(m_display, 96, "Create Your Wallet", &PoppinsBold9pt7b, Colors::WHITE);
            gfx_centered(m_display, 124, "Fuchey app: Create", &PoppinsRegular9pt7b, TFT_SILVER);
            gfx_centered(m_display, 144, "or Restore wallet", &PoppinsRegular9pt7b, TFT_SILVER);
            gfx_centered(m_display, 170, "or serial:", &PoppinsRegular9pt7b, TFT_GRAY);
            command_pill(m_display, 194, "wallet_create", &PoppinsRegular9pt7b, TFT_CYAN);
            gfx_centered(m_display, 222, "Step 2 of 3", &PoppinsRegular9pt7b, TFT_GRAY);
            break;

        case SetupStage::LOCATION_PROMPT:
            setup_header(m_display);
            gfx_centered(m_display, 44, "Wallet: OK", &PoppinsBold9pt7b, Colors::GREEN);
            gfx_centered(m_display, 72, "Step 3", &PoppinsBold9pt7b, TFT_ORANGE);
            gfx_centered(m_display, 96, "Set Your Location", &PoppinsBold9pt7b, Colors::WHITE);
            gfx_centered(m_display, 122, "Fuchey app: Device setup", &PoppinsRegular9pt7b, TFT_SILVER);
            gfx_centered(m_display, 150, "or serial @ 115200:", &PoppinsRegular9pt7b, TFT_GRAY);
            command_pill(m_display, 178, "setloc City lat lon", &PoppinsRegular9pt7b, TFT_CYAN);
            gfx_centered(m_display, 222, "Step 3 of 3", &PoppinsRegular9pt7b, TFT_GRAY);
            break;

        case SetupStage::DONE:
        default:
            // size-2 hero: measure then draw centered manually
            {
                int w = 0, h = 0;
                m_display.gfx_text_bounds("Done!", &PoppinsBold9pt7b, 2, &w, &h);
                m_display.draw_gfx_text((Display::WIDTH - w) / 2, 96,
                                        "Done!", &PoppinsBold9pt7b, 2, Colors::GREEN);
            }
            gfx_centered(m_display, 140, "Opening home...", &PoppinsRegular9pt7b, TFT_GRAY);
            break;
    }
}

// ─── FreeRTOS task ────────────────────────────────────────
void UIManager::task_entry(void* arg) {
    static_cast<UIManager*>(arg)->run();
}

// One-shot worker: blocking HTTP stays off the UI task. Posts
// BALANCE_UPDATED when done (even if the user already backed out —
// the handler then only warms the cache).
void UIManager::balance_fetch_entry(void* arg) {
    auto* self = static_cast<UIManager*>(arg);
    double sol = 0.0, usdc = 0.0;
    bool ok = false;
    if (self->m_balance_monitor) {
        ok = self->m_balance_monitor->fetch_balances(sol, usdc);
    }
    Events::Event evt{};
    evt.type = Events::EventType::BALANCE_UPDATED;
    evt.data.balance.sol = sol;
    evt.data.balance.usdc = usdc;
    evt.data.balance.ok = ok;
    Events::post(Events::g_ui_queue, evt);
    vTaskDelete(nullptr);
}

void UIManager::start_balance_fetch() {
    if (m_bal_fetching || m_balance_monitor == nullptr) return;
    m_bal_fetching = true;
    m_bal_anim_last_ms = static_cast<uint32_t>(esp_timer_get_time() / 1000);
    xTaskCreate(balance_fetch_entry, "bal_fetch", 8192, this,
                tskIDLE_PRIORITY + 1, nullptr);
}

void UIManager::run() {
    ESP_LOGI(TAG, "UIManager task running on Core %d", xPortGetCoreID());
    Events::Event evt{};

    while (true) {
        // Process UI queue events (weather, price, TX, WiFi)
        if (Events::g_ui_queue &&
            xQueueReceive(Events::g_ui_queue, &evt, pdMS_TO_TICKS(10)) == pdTRUE) {
            process_event(evt);
        }

        // Process button queue
        ButtonState btn{};
        if (Events::g_button_queue &&
            xQueueReceive(Events::g_button_queue, &btn, pdMS_TO_TICKS(10)) == pdTRUE) {

            ESP_LOGI(TAG, "[BTN] id=%s event=%s",
                     btn.id == ButtonId::B1_TX_BACK ? "B1_TX_BACK" :
                     btn.id == ButtonId::B2_MENU_SELECT ? "B2_MENU_SELECT" :
                     btn.id == ButtonId::B3_PREV ? "B3_PREV" : "B4_NEXT",
                     btn.event == ButtonEvent::PRESS        ? "PRESS" :
                     btn.event == ButtonEvent::DOUBLE_PRESS ? "DOUBLE_PRESS" :
                     btn.event == ButtonEvent::LONG_PRESS   ? "LONG_PRESS" : "RELEASE");

            // Reset idle cycle timer on any button activity
            m_last_idle_cycle_ms = static_cast<uint32_t>(esp_timer_get_time() / 1000);

            // ── TX_CONFIRM: B1 exclusive ───────────────────────
            // B1 single tap = accept (deferred until no double/long follows),
            // B1 double/long = reject. B2/B3/B4 ignored here.
            // Console-injected buttons may reject but can NEVER approve:
            // only the physical GPIO driver produces an accepted tap.
            if (m_current_screen == UIScreen::TX_CONFIRM && confirm_is_erase()) {
                // Erase: only a physical B1 held for 3 s erases; double
                // press cancels. Console input can cancel, never erase.
                if (btn.id == ButtonId::B1_TX_BACK) {
                    if (btn.event == ButtonEvent::DOUBLE_PRESS) {
                        m_erase_hold_start_ms = 0;
                        reject_transaction();
                    } else if (btn.from_console) {
                        if (btn.event == ButtonEvent::LONG_PRESS) {
                            m_erase_hold_start_ms = 0;
                            reject_transaction();
                        }
                    } else if (btn.event == ButtonEvent::PRESS) {
                        m_erase_hold_start_ms = static_cast<uint32_t>(esp_timer_get_time() / 1000);
                        if (m_erase_hold_start_ms == 0) m_erase_hold_start_ms = 1;
                        request_redraw();
                    } else if (btn.event == ButtonEvent::RELEASE) {
                        m_erase_hold_start_ms = 0;   // let go too early: start again
                        request_redraw();
                    }
                }
            } else if (m_current_screen == UIScreen::TX_CONFIRM) {
                if (btn.id == ButtonId::B1_TX_BACK && btn.from_console) {
                    if (btn.event == ButtonEvent::DOUBLE_PRESS ||
                        btn.event == ButtonEvent::LONG_PRESS) {
                        reject_transaction();
                    } else {
                        ESP_LOGW(TAG, "[TX] Console input cannot approve — press B1 on the device");
                    }
                } else if (btn.id == ButtonId::B1_TX_BACK) {
                    if (btn.event == ButtonEvent::PRESS) {
                        m_tx_press_start_ms = btn.timestamp_ms;
                        m_tx_pending_accept = false;
                    } else if (btn.event == ButtonEvent::RELEASE && m_tx_press_start_ms != 0) {
                        // Clean single tap candidate — defer accept to rule out
                        // a fast second press (double press) or a held long press.
                        // Requires the PRESS to have happened on this screen, so a
                        // button already held when the request arrived can't approve.
                        m_tx_pending_accept = true;
                        m_tx_accept_deadline_ms = m_tx_press_start_ms + 500;
                    } else if (btn.event == ButtonEvent::DOUBLE_PRESS ||
                               btn.event == ButtonEvent::LONG_PRESS) {
                        reject_transaction();
                    }
                }
            } else if (m_current_screen == UIScreen::POMODORO_VIEW) {
                // Pomodoro owns all four buttons while open.
                handle_pomodoro_button(btn);
            } else if (m_current_screen == UIScreen::HID_REMOTE) {
                // HID remote owns all four buttons while open.
                handle_hid_button(btn);
            } else if (m_current_screen == UIScreen::BLE_LINK) {
                // Bluetooth screen owns all four buttons while open.
                handle_ble_button(btn);
            } else if (m_current_screen == UIScreen::WALLET_CREATE && m_create) {
                // B4 next page, B3 back, B1 cancel (nothing is stored yet).
                if (btn.event == ButtonEvent::PRESS) {
                    using St = WalletCreateSession::Stage;
                    const St st = m_create->stage();
                    const bool live = st == St::INTRO || st == St::WORDS || st == St::VERIFY;
                    if (btn.id == ButtonId::B4_NEXT && live) {
                        m_create->next();
                    } else if (btn.id == ButtonId::B3_PREV && live) {
                        m_create->prev();
                    } else if (btn.id == ButtonId::B1_TX_BACK) {
                        if (live) {
                            ESP_LOGI(TAG, "[Create] cancelled on device");
                            m_create->cancel();
                        }
                        set_screen(UIScreen::HOME);
                    }
                    request_redraw();
                }
            } else if (m_current_screen == UIScreen::RECOVERY) {
                // B1: cancel an entry in progress, or close the result/review.
                if (btn.id == ButtonId::B1_TX_BACK && btn.event == ButtonEvent::PRESS && m_rc) {
                    if (m_rc->active()) {
                        ESP_LOGI(TAG, "[Recovery] cancelled on device");
                        m_rc->cancel();
                    }
                    m_rc->dismiss();
                    set_screen(UIScreen::HOME);
                }
            } else if (btn.id == ButtonId::B1_TX_BACK) {
                // ── B1 = hierarchical Back everywhere else ─────
                if (btn.event == ButtonEvent::PRESS) go_back();
            } else if (btn.id == ButtonId::B2_MENU_SELECT) {
                // ── B2 = open menu / select ────────────────────
                if (btn.event != ButtonEvent::PRESS) {
                    // ignore RELEASE/DOUBLE/LONG on B2
                } else if (m_current_screen == UIScreen::MENU_MAIN) {
                    open_menu_index(m_menu_index);
                } else if (m_current_screen == UIScreen::WALLET_INFO) {
                    // Hub: B2 opens the focused sub-tab (Balance / QR).
                    open_wallet_tab(m_wallet_tab);
                } else if (m_current_screen == UIScreen::WALLET_QR ||
                           m_current_screen == UIScreen::IDLE_PRICE ||
                           m_current_screen == UIScreen::BALANCE_VIEW ||
                           m_current_screen == UIScreen::BADGE_VIEW ||
                           m_current_screen == UIScreen::FAIR_PASS) {
                    // In a sub-screen B2 re-opens the menu (no-op if already there)
                    ESP_LOGI(TAG, "[Menu] B2 -> opening main menu");
                    set_screen(UIScreen::MENU_MAIN);
                } else if (m_current_screen == UIScreen::TX_SUCCESS ||
                           m_current_screen == UIScreen::TX_FAIL) {
                    ESP_LOGI(TAG, "Screen: TX result -> returning to idle");
                    set_screen(UIScreen::HOME);
                } else {
                    ESP_LOGI(TAG, "[Menu] Opening main menu");
                    set_screen(UIScreen::MENU_MAIN);
                }
            } else if (btn.id == ButtonId::B3_PREV) {
                // ── B3 = previous ──────────────────────────────
                // Only MENU_MAIN (icon carousel) and the WALLET_INFO hub
                // (Balance/QR focus) respond. Content screens ignore B3 —
                // press B1 to go back first.
                if (btn.event == ButtonEvent::PRESS) {
                    if (m_current_screen == UIScreen::MENU_MAIN) {
                        step_menu(-1);
                    } else if (m_current_screen == UIScreen::WALLET_INFO) {
                        step_wallet_tab(-1);
                    } else if (m_current_screen == UIScreen::TX_SUCCESS ||
                               m_current_screen == UIScreen::TX_FAIL) {
                        ESP_LOGI(TAG, "Screen: TX result -> returning to idle");
                        set_screen(UIScreen::HOME);
                    }
                }
            } else if (btn.id == ButtonId::B4_NEXT) {
                // ── B4 = next ──────────────────────────────────
                // Only MENU_MAIN (icon carousel) and the WALLET_INFO hub
                // (Balance/QR focus) respond. Content screens ignore B4 —
                // press B1 to go back first.
                if (btn.event == ButtonEvent::PRESS) {
                    if (m_current_screen == UIScreen::MENU_MAIN) {
                        step_menu(+1);
                    } else if (m_current_screen == UIScreen::WALLET_INFO) {
                        step_wallet_tab(+1);
                    } else if (m_current_screen == UIScreen::TX_SUCCESS ||
                               m_current_screen == UIScreen::TX_FAIL) {
                        ESP_LOGI(TAG, "Screen: TX result -> returning to idle");
                        set_screen(UIScreen::HOME);
                    }
                }
            }
        }

        // Any button activity can change what's on screen next tick
        request_redraw();

        // Pomodoro countdown + hold-repeat while the view is open.
        if (m_current_screen == UIScreen::POMODORO_VIEW) {
            pomo_tick(static_cast<uint32_t>(esp_timer_get_time() / 1000));
        }
        // HID connection poll: badge used a callback to flip menus; Fuchey
        // polls (no cross-task lifetime issues) and redraws on change.
        // Hold-to-repeat pump runs on the same tick.
        if (m_current_screen == UIScreen::HID_REMOTE) {
            const bool connected = blehid_is_connected();
            if (connected != m_hid_connected) {
                m_hid_connected = connected;
                ESP_LOGI(TAG, "[HID] %s", connected ? "connected" : "disconnected");
                request_redraw();
            }
            hid_tick(static_cast<uint32_t>(esp_timer_get_time() / 1000));
        }
        if (m_current_screen == UIScreen::BLE_LINK) {
            ble_tick(static_cast<uint32_t>(esp_timer_get_time() / 1000));
        }
        // Buzzer pattern keeps sounding even if the user leaves the view.
        if (m_buzzer && m_buzz.is_active()) {
            m_buzz.tick(static_cast<uint32_t>(esp_timer_get_time() / 1000), *m_buzzer);
        }

        // Erase hold: approve once B1 has been held for 3 s; redraw the bar.
        if (m_current_screen == UIScreen::TX_CONFIRM && confirm_is_erase() && m_erase_hold_start_ms) {
            const uint32_t now = static_cast<uint32_t>(esp_timer_get_time() / 1000);
            if (now - m_erase_hold_start_ms >= ERASE_HOLD_MS) {
                m_erase_hold_start_ms = 0;
                approve_transaction();
            } else if (now - m_erase_last_draw_ms >= 200) {
                m_erase_last_draw_ms = now;
                request_redraw();
            }
        }

        // Deferred TX accept — a clean single tap was confirmed (no double/long press)
        // Only once every queued button event has been consumed, so a
        // double/long press that is still in the queue always wins.
        if (m_current_screen == UIScreen::TX_CONFIRM && m_tx_pending_accept &&
            uxQueueMessagesWaiting(Events::g_button_queue) == 0) {
            uint32_t now = static_cast<uint32_t>(esp_timer_get_time() / 1000);
            if (now >= m_tx_accept_deadline_ms) {
                approve_transaction();
            }
        }

        // Auto-timeout
        if (m_current_screen == UIScreen::TX_SUCCESS ||
            m_current_screen == UIScreen::TX_FAIL) {
            uint32_t now = static_cast<uint32_t>(esp_timer_get_time() / 1000);
            if (now - m_tx_result_start_ms >= 4000) {
                set_screen(UIScreen::HOME);
            }
        } else if (m_current_screen == UIScreen::MENU_MAIN ||
            m_current_screen == UIScreen::WALLET_INFO ||
            m_current_screen == UIScreen::WALLET_QR) {
            uint32_t now = static_cast<uint32_t>(esp_timer_get_time() / 1000);
            if (now - m_last_idle_cycle_ms >= 15000) {
                ESP_LOGI(TAG, "[Menu] Timeout after 15s inactivity -> Returning to Idle Cycle");
                set_screen(UIScreen::HOME);
            }
        } else if (m_current_screen == UIScreen::BALANCE_VIEW) {
            uint32_t now = static_cast<uint32_t>(esp_timer_get_time() / 1000);
            if (now - m_bal_fetch_start_ms >= 15000) {
                ESP_LOGI(TAG, "Screen: BALANCE_VIEW timeout -> WALLET_INFO hub");
                set_screen(UIScreen::WALLET_INFO);
            }
        } else if (m_current_screen == UIScreen::WALLET_CREATE && m_create) {
            // Result screen 5 s; an abandoned session ends after 5 min idle.
            using St = WalletCreateSession::Stage;
            const St st = m_create->stage();
            const uint32_t now = static_cast<uint32_t>(esp_timer_get_time() / 1000);
            if (st == St::DONE || st == St::FAILED || st == St::CANCELLED || st == St::IDLE) {
                if (now - m_create_result_ms >= 5000) set_screen(UIScreen::HOME);
            } else if (now - m_create->last_activity_ms() >= 300000) {
                m_create->cancel();
                set_screen(UIScreen::HOME);
            }
        } else if (m_current_screen == UIScreen::RECOVERY && m_rc) {
            // Result 5 s (a bad-phrase review 60 s, or until B1); an abandoned
            // entry (page closed) ends after 3 min without a tap.
            const uint32_t now = static_cast<uint32_t>(esp_timer_get_time() / 1000);
            const auto v = m_rc->view(false);
            if (v.result != RecoveryController::Result::NONE) {
                const uint32_t keep = v.result == RecoveryController::Result::BAD_CHECKSUM ? 60000u : 5000u;
                if (now - m_recovery_ms >= keep) {
                    m_rc->dismiss();
                    set_screen(UIScreen::HOME);
                }
            } else if (!v.active || now - m_rc->last_activity_ms() >= 180000u) {
                m_rc->cancel();
                m_rc->dismiss();
                set_screen(UIScreen::HOME);
            }
        } else if (m_current_screen == UIScreen::IDLE_PRICE) {
            // SOL Price now lives under the Wallet hub (not the idle cycle).
            // 30s window (room to read price/high/low/change after a fetch
            // lands); re-armed by fresh PRICE_UPDATED events above.
            uint32_t now = static_cast<uint32_t>(esp_timer_get_time() / 1000);
            if (now - m_last_idle_cycle_ms >= 30000) {
                ESP_LOGI(TAG, "Screen: IDLE_PRICE timeout -> WALLET_INFO hub");
                set_screen(UIScreen::WALLET_INFO);
            }
        } else if (m_current_screen == UIScreen::POMODORO_VIEW) {
            // Setup screens idle back to the menu; a running/paused timer
            // never times out.
            if (m_pomo.is_setup() ||
                m_pomo.phase() == PomodoroTimer::Phase::Done) {
                uint32_t now = static_cast<uint32_t>(esp_timer_get_time() / 1000);
                if (now - m_last_idle_cycle_ms >= Pomodoro::SETUP_TIMEOUT_MS) {
                    ESP_LOGI(TAG, "Screen: POMODORO setup timeout -> MENU_MAIN");
                    set_screen(UIScreen::MENU_MAIN);
                }
            }
        } else if (m_current_screen == UIScreen::BLE_LINK) {
            // 60 s idle -> menu, but never while pair mode is open or a
            // phone is waiting for the code to be confirmed.
            uint32_t now = static_cast<uint32_t>(esp_timer_get_time() / 1000);
            if (blelink_pairing_seconds_left() == 0 && !blelink_pairing_request(nullptr) &&
                now - m_last_idle_cycle_ms >= 60000) {
                ESP_LOGI(TAG, "Screen: BLE_LINK timeout -> MENU_MAIN");
                set_screen(UIScreen::MENU_MAIN);
            }
        } else if (m_current_screen == UIScreen::HID_REMOTE) {
            // 60s idle stops BLE (set_screen deinit) and returns to menu.
            // Generous window so phone/laptop pairing can complete.
            uint32_t now = static_cast<uint32_t>(esp_timer_get_time() / 1000);
            if (now - m_last_idle_cycle_ms >= 60000) {
                ESP_LOGI(TAG, "Screen: HID_REMOTE timeout -> MENU_MAIN");
                set_screen(UIScreen::MENU_MAIN);
            }
        } else if (!m_setup_needed) {
            // Cycle ambient idle screens (Home <-> Weather)
            cycle_idle_screen();
        }

        // On-demand balance fetch (async worker; the UI keeps painting
        // the loading screen while HTTP runs elsewhere).
        if (m_current_screen == UIScreen::BALANCE_VIEW && !m_bal_fetched) {
            start_balance_fetch();
        }

        // Redraw only when state actually changed (screen/data/button).
        // HOME is polled every tick but no-ops (zero SPI) unless the
        // frame/minute advanced.
        bool need_render = m_redraw_epoch.load(std::memory_order_relaxed) != m_last_rendered_epoch;

        if (!m_setup_needed && m_current_screen == UIScreen::HOME) {
            need_render = true;
        } else if (m_current_screen == UIScreen::RECOVERY && m_rc &&
                   m_rc->view(false).layout != m_recovery_drawn) {
            // Self-heal: never leave an outdated grid on screen (taps on it
            // would be rejected as stale), even if a notification was lost.
            need_render = true;
        } else if (!m_setup_needed && m_current_screen == UIScreen::BALANCE_VIEW &&
                   !m_bal_fetched) {
            // Loading marquee: full flush costs ~115ms @8MHz SPI, cap at ~4fps.
            uint32_t now_ms = static_cast<uint32_t>(esp_timer_get_time() / 1000);
            if (now_ms - m_bal_anim_last_ms >= 250) {
                m_bal_anim_last_ms = now_ms;
                need_render = true;
            }
        }

        if (need_render) {
            render();
            m_last_rendered_epoch = m_redraw_epoch.load(std::memory_order_relaxed);
        }

        vTaskDelay(pdMS_TO_TICKS(Timing::DISPLAY_UPDATE_MS));
    }
}

// ─── Bluetooth: companion-app link (BLE_LINK) ──────────────
// Rows: Bluetooth on/off, Pair phone (2-minute pair mode), Forget phones.
// B3/B4 move, B2 selects, B1 back. While a phone waits for pairing the
// screen shows its 6-digit code: physical B1 pairs, B2 cancels. Console-
// injected buttons can cancel but never pair.
namespace {
constexpr uint32_t BLE_PAIR_WINDOW_S = 120;
constexpr uint32_t BLE_MSG_MS        = 3000;
} // namespace

void UIManager::ble_message(const char* msg) {
    snprintf(m_ble_msg, sizeof(m_ble_msg), "%s", msg);
    m_ble_msg_until_ms = static_cast<uint32_t>(esp_timer_get_time() / 1000) + BLE_MSG_MS;
    request_redraw();
}

void UIManager::ble_tick(uint32_t now_ms) {
    const int result = blelink_take_pair_result();
    if (result == 1) {
        ESP_LOGI(TAG, "[BLE] phone paired");
        m_ble_bonds = blelink_bond_count();
        ble_message("Phone paired!");
    } else if (result == 2) {
        ble_message("Pairing cancelled");
    }
    uint32_t code = 0;
    const bool pending = blelink_pairing_request(&code);
    const uint32_t secs = blelink_pairing_seconds_left();
    const bool msg = static_cast<int32_t>(m_ble_msg_until_ms - now_ms) > 0;
    const bool armed = static_cast<int32_t>(m_ble_forget_armed_until_ms - now_ms) > 0;
    const uint32_t sig = static_cast<uint32_t>(blelink_state()) |
                         (pending ? 1u << 3 : 0u) | (msg ? 1u << 4 : 0u) |
                         (armed ? 1u << 5 : 0u) | (secs << 8);
    if (sig != m_ble_sig) {
        m_ble_sig = sig;
        if (pending) m_last_idle_cycle_ms = now_ms;   // keep the screen awake
        request_redraw();
    }
}

void UIManager::handle_ble_button(const ButtonState& btn) {
    if (btn.event != ButtonEvent::PRESS) return;
    const uint32_t now = static_cast<uint32_t>(esp_timer_get_time() / 1000);

    // A phone is waiting: only this choice is possible.
    if (blelink_pairing_request(nullptr)) {
        if (btn.id == ButtonId::B1_TX_BACK) {
            if (btn.from_console) {
                ESP_LOGW(TAG, "[BLE] console cannot approve pairing — press B1 on Fuchey");
                return;
            }
            blelink_pairing_reply(true);
        } else if (btn.id == ButtonId::B2_MENU_SELECT) {
            blelink_pairing_reply(false);
        }
        request_redraw();
        return;
    }

    if (btn.id == ButtonId::B1_TX_BACK) {
        go_back();   // set_screen() closes pair mode
        return;
    }
    if (btn.id == ButtonId::B3_PREV || btn.id == ButtonId::B4_NEXT) {
        const int dir = btn.id == ButtonId::B4_NEXT ? 1 : 2;
        m_ble_index = static_cast<uint8_t>((m_ble_index + dir) % 3);
        m_ble_forget_armed_until_ms = 0;
        request_redraw();
        return;
    }
    if (btn.id != ButtonId::B2_MENU_SELECT) return;

    if (m_ble_index == 0) {
        if (blelink_is_started()) {
            blelink_end();
            blelink_set_enabled(false);
            ble_message("Bluetooth off");
        } else {
            blelink_set_enabled(true);
            ble_message(blelink_begin() ? "Bluetooth on" : "Bluetooth failed");
        }
        m_ble_bonds = blelink_bond_count();
    } else if (m_ble_index == 1) {
        if (!blelink_is_started()) {
            blelink_set_enabled(true);
            if (!blelink_begin()) {
                ble_message("Bluetooth failed");
                return;
            }
            m_ble_bonds = blelink_bond_count();
        }
        blelink_open_pairing(BLE_PAIR_WINDOW_S);
        ble_message("Connect from the app");
    } else {
        if (!blelink_is_started()) {
            ble_message("Turn Bluetooth on first");
        } else if (static_cast<int32_t>(m_ble_forget_armed_until_ms - now) > 0) {
            m_ble_forget_armed_until_ms = 0;
            blelink_forget_all();
            m_ble_bonds = blelink_bond_count();
            ble_message("All phones forgotten");
        } else {
            m_ble_forget_armed_until_ms = now + BLE_MSG_MS;
        }
    }
    request_redraw();
}

void UIManager::render_ble() {
    static constexpr int kBoxX = 16, kBoxW = Display::WIDTH - 32, kBoxH = 30;
    const uint32_t now = static_cast<uint32_t>(esp_timer_get_time() / 1000);

    uint32_t code = 0;
    if (blelink_pairing_request(&code)) {
        m_display.draw_text_centered(8, "PAIR PHONE?", Display::FontSize::MEDIUM);
        m_display.draw_hline(0, 30, Display::WIDTH, TFT_GRAY);
        m_display.draw_text_centered(50, "Does your phone show", Display::FontSize::SMALL, TFT_SILVER);
        m_display.draw_text_centered(64, "this code?", Display::FontSize::SMALL, TFT_SILVER);
        char digits[8];
        snprintf(digits, sizeof(digits), "%06lu", static_cast<unsigned long>(code % 1000000u));
        m_display.draw_text_scaled((Display::WIDTH - 6 * 24) / 2, 96, digits, 4, TFT_CYAN);
        m_display.draw_text_centered(150, "Pair only if it matches", Display::FontSize::SMALL, TFT_ORANGE);
        m_display.draw_hline(0, 214, Display::WIDTH, TFT_GRAY);
        m_display.draw_text_centered(222, "B1: pair   B2: cancel", Display::FontSize::SMALL, TFT_GRAY);
        return;
    }

    char name[24]{};
    blelink_get_name(name, sizeof(name));
    m_display.draw_text_centered(8, "BLUETOOTH", Display::FontSize::MEDIUM);
    m_display.draw_hline(0, 30, Display::WIDTH, TFT_GRAY);
    m_display.draw_text_centered(40, name, Display::FontSize::MEDIUM, TFT_CYAN);

    const uint32_t secs = blelink_pairing_seconds_left();
    const blelink_state_t st = blelink_state();
    char status[40];
    Color st_color = TFT_ORANGE;
    if (st == BLELINK_OFF) {
        snprintf(status, sizeof(status), "Off");
        st_color = TFT_GRAY;
    } else if (st == BLELINK_READY) {
        snprintf(status, sizeof(status), "Phone connected");
        st_color = Colors::GREEN;
    } else if (st == BLELINK_SECURING) {
        snprintf(status, sizeof(status), "Phone connecting...");
    } else if (secs > 0) {
        snprintf(status, sizeof(status), "Pair mode: connect from app");
    } else {
        snprintf(status, sizeof(status), "On - waiting for phone");
    }
    const int st_w = 7 + 4 + static_cast<int>(strlen(status)) * 6;
    const int st_x = (Display::WIDTH - st_w) / 2;
    m_display.draw_bitmap(st_x, 62, 7, 7, HidIconDot, st_color);
    m_display.draw_text(st_x + 11, 62, status, Display::FontSize::SMALL, st_color);

    // Second line: a short message, else how many phones are paired.
    char sub[40];
    Color sub_color = TFT_SILVER;
    if (static_cast<int32_t>(m_ble_msg_until_ms - now) > 0) {
        snprintf(sub, sizeof(sub), "%s", m_ble_msg);
        sub_color = Colors::WHITE;
    } else if (m_ble_bonds >= 0) {
        snprintf(sub, sizeof(sub), "%d paired %s", m_ble_bonds, m_ble_bonds == 1 ? "device" : "devices");
    } else {
        sub[0] = '\0';
    }
    if (sub[0]) m_display.draw_text_centered(78, sub, Display::FontSize::SMALL, sub_color);

    char rows[3][32];
    snprintf(rows[0], sizeof(rows[0]), "Bluetooth: %s", blelink_is_started() ? "ON" : "OFF");
    if (secs > 0) {
        snprintf(rows[1], sizeof(rows[1]), "Pair mode %lu:%02lu",
                 static_cast<unsigned long>(secs / 60), static_cast<unsigned long>(secs % 60));
    } else {
        snprintf(rows[1], sizeof(rows[1]), "Pair phone");
    }
    if (static_cast<int32_t>(m_ble_forget_armed_until_ms - now) > 0) {
        snprintf(rows[2], sizeof(rows[2]), "Press B2 again");
    } else {
        snprintf(rows[2], sizeof(rows[2]), "Forget phones");
    }
    for (int i = 0; i < 3; ++i) {
        const int y = 104 + i * 34;
        if (m_ble_index == i) m_display.fill_rect(kBoxX, y - 8, kBoxW, kBoxH, HID_FOCUS_BLUE);
        const Color c = (i == 2 && static_cast<int32_t>(m_ble_forget_armed_until_ms - now) > 0)
                        ? TFT_ORANGE : Colors::WHITE;
        m_display.draw_text(kBoxX + 10, y, rows[i], Display::FontSize::MEDIUM, c);
    }

    m_display.draw_hline(0, 214, Display::WIDTH, TFT_GRAY);
    m_display.draw_text_centered(222, "B2:ok B3:^ B4:v B1:back", Display::FontSize::SMALL, TFT_GRAY);
}

} // namespace Fuchey
