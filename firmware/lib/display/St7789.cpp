// ============================================================
// Fuchey — St7789.cpp
// ST7789 driver over the ESP-IDF SPI master driver.
// Bus + device setup is identical to the boot-time raw probe
// that produced visible RED/GREEN/WHITE fills on this panel.
// ============================================================

#include "St7789.hpp"
#include "../config/Config.hpp"
#include "esp_log.h"
#include "esp_heap_caps.h"
#include "esp_memory_utils.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include <driver/gpio.h>
#include <driver/spi_master.h>
#include <cstring>

namespace Fuchey {

namespace {
constexpr const char* TAG = "St7789";

// ─── Classic 5x7 ASCII font (Adafruit glcdfont, BSD) ──────
// 95 glyphs, chars 0x20..0x7E, 5 bytes each. Each byte is one
// glyph row; bit 7 = leftmost pixel. Drawn in a 6x8 cell.
constexpr uint8_t kFont5x7[95 * 5] = {
    0x00, 0x00, 0x00, 0x00, 0x00, // ' '
    0x00, 0x00, 0x5F, 0x00, 0x00, // '!'
    0x00, 0x07, 0x00, 0x07, 0x00, // '"'
    0x14, 0x7F, 0x14, 0x7F, 0x14, // '#'
    0x24, 0x2A, 0x7F, 0x2A, 0x12, // '$'
    0x23, 0x13, 0x08, 0x64, 0x62, // '%'
    0x36, 0x49, 0x56, 0x20, 0x50, // '&'
    0x00, 0x08, 0x07, 0x03, 0x00, // '\''
    0x00, 0x1C, 0x22, 0x41, 0x00, // '('
    0x00, 0x41, 0x22, 0x1C, 0x00, // ')'
    0x2A, 0x1C, 0x7F, 0x1C, 0x2A, // '*'
    0x08, 0x08, 0x3E, 0x08, 0x08, // '+'
    0x00, 0x80, 0x70, 0x30, 0x00, // ','
    0x08, 0x08, 0x08, 0x08, 0x08, // '-'
    0x00, 0x00, 0x60, 0x60, 0x00, // '.'
    0x20, 0x10, 0x08, 0x04, 0x02, // '/'
    0x3E, 0x51, 0x49, 0x45, 0x3E, // '0'
    0x00, 0x42, 0x7F, 0x40, 0x00, // '1'
    0x72, 0x49, 0x49, 0x49, 0x46, // '2'
    0x21, 0x41, 0x49, 0x4D, 0x33, // '3'
    0x18, 0x14, 0x12, 0x7F, 0x10, // '4'
    0x27, 0x45, 0x45, 0x45, 0x39, // '5'
    0x3C, 0x4A, 0x49, 0x49, 0x31, // '6'
    0x41, 0x21, 0x11, 0x09, 0x07, // '7'
    0x36, 0x49, 0x49, 0x49, 0x36, // '8'
    0x46, 0x49, 0x49, 0x29, 0x1E, // '9'
    0x00, 0x00, 0x14, 0x00, 0x00, // ':'
    0x00, 0x40, 0x34, 0x00, 0x00, // ';'
    0x00, 0x08, 0x14, 0x22, 0x41, // '<'
    0x14, 0x14, 0x14, 0x14, 0x14, // '='
    0x00, 0x41, 0x22, 0x14, 0x08, // '>'
    0x02, 0x01, 0x59, 0x09, 0x06, // '?'
    0x3E, 0x41, 0x5D, 0x59, 0x4E, // '@'
    0x7C, 0x12, 0x11, 0x12, 0x7C, // 'A'
    0x7F, 0x49, 0x49, 0x49, 0x36, // 'B'
    0x3E, 0x41, 0x41, 0x41, 0x22, // 'C'
    0x7F, 0x41, 0x41, 0x41, 0x3E, // 'D'
    0x7F, 0x49, 0x49, 0x49, 0x41, // 'E'
    0x7F, 0x09, 0x09, 0x09, 0x01, // 'F'
    0x3E, 0x41, 0x41, 0x51, 0x73, // 'G'
    0x7F, 0x08, 0x08, 0x08, 0x7F, // 'H'
    0x00, 0x41, 0x7F, 0x41, 0x00, // 'I'
    0x20, 0x40, 0x41, 0x3F, 0x01, // 'J'
    0x7F, 0x08, 0x14, 0x22, 0x41, // 'K'
    0x7F, 0x40, 0x40, 0x40, 0x40, // 'L'
    0x7F, 0x02, 0x1C, 0x02, 0x7F, // 'M'
    0x7F, 0x04, 0x08, 0x10, 0x7F, // 'N'
    0x3E, 0x41, 0x41, 0x41, 0x3E, // 'O'
    0x7F, 0x09, 0x09, 0x09, 0x06, // 'P'
    0x3E, 0x41, 0x51, 0x21, 0x5E, // 'Q'
    0x7F, 0x09, 0x19, 0x29, 0x46, // 'R'
    0x26, 0x49, 0x49, 0x49, 0x32, // 'S'
    0x03, 0x01, 0x7F, 0x01, 0x03, // 'T'
    0x3F, 0x40, 0x40, 0x40, 0x3F, // 'U'
    0x1F, 0x20, 0x40, 0x20, 0x1F, // 'V'
    0x3F, 0x40, 0x38, 0x40, 0x3F, // 'W'
    0x63, 0x14, 0x08, 0x14, 0x63, // 'X'
    0x03, 0x04, 0x78, 0x04, 0x03, // 'Y'
    0x61, 0x59, 0x49, 0x4D, 0x43, // 'Z'
    0x00, 0x7F, 0x41, 0x41, 0x41, // '['
    0x02, 0x04, 0x08, 0x10, 0x20, // '\'
    0x00, 0x41, 0x41, 0x41, 0x7F, // ']'
    0x04, 0x02, 0x01, 0x02, 0x04, // '^'
    0x40, 0x40, 0x40, 0x40, 0x40, // '_'
    0x00, 0x03, 0x07, 0x08, 0x00, // '`'
    0x20, 0x54, 0x54, 0x78, 0x40, // 'a'
    0x7F, 0x28, 0x44, 0x44, 0x38, // 'b'
    0x38, 0x44, 0x44, 0x44, 0x28, // 'c'
    0x38, 0x44, 0x44, 0x28, 0x7F, // 'd'
    0x38, 0x54, 0x54, 0x54, 0x18, // 'e'
    0x00, 0x08, 0x7E, 0x09, 0x02, // 'f'
    0x18, 0xA4, 0xA4, 0x9C, 0x78, // 'g'
    0x7F, 0x08, 0x04, 0x04, 0x78, // 'h'
    0x00, 0x44, 0x7D, 0x40, 0x00, // 'i'
    0x20, 0x40, 0x40, 0x3D, 0x00, // 'j'
    0x7F, 0x10, 0x28, 0x44, 0x00, // 'k'
    0x00, 0x41, 0x7F, 0x40, 0x00, // 'l'
    0x7C, 0x04, 0x78, 0x04, 0x78, // 'm'
    0x7C, 0x08, 0x04, 0x04, 0x78, // 'n'
    0x38, 0x44, 0x44, 0x44, 0x38, // 'o'
    0xFC, 0x18, 0x24, 0x24, 0x18, // 'p'
    0x18, 0x24, 0x24, 0x18, 0xFC, // 'q'
    0x7C, 0x08, 0x04, 0x04, 0x08, // 'r'
    0x48, 0x54, 0x54, 0x54, 0x24, // 's'
    0x04, 0x04, 0x3F, 0x44, 0x24, // 't'
    0x3C, 0x40, 0x40, 0x20, 0x7C, // 'u'
    0x1C, 0x20, 0x40, 0x20, 0x1C, // 'v'
    0x3C, 0x40, 0x30, 0x40, 0x3C, // 'w'
    0x44, 0x28, 0x10, 0x28, 0x44, // 'x'
    0x4C, 0x90, 0x90, 0x90, 0x7C, // 'y'
    0x44, 0x64, 0x54, 0x4C, 0x44, // 'z'
    0x00, 0x08, 0x36, 0x41, 0x00, // '{'
    0x00, 0x00, 0x77, 0x00, 0x00, // '|'
    0x00, 0x41, 0x36, 0x08, 0x00, // '}'
    0x02, 0x01, 0x02, 0x04, 0x02, // '~'
};

inline void set_dc(int pin, bool high) {
    gpio_set_level(static_cast<gpio_num_t>(pin), high ? 1 : 0);
}
} // namespace

// ─── Low-level SPI ─────────────────────────────────────────
bool St7789::init() {
    constexpr int PIN_SCLK = DisplayConfig::PIN_SCLK;
    constexpr int PIN_MOSI = DisplayConfig::PIN_MOSI;
    constexpr int PIN_CS   = DisplayConfig::PIN_CS;
    constexpr int PIN_DC   = DisplayConfig::PIN_DC;
    constexpr int PIN_RST  = DisplayConfig::PIN_RST;

    gpio_config_t io{};
    io.mode            = GPIO_MODE_OUTPUT;
    io.pull_up_en      = GPIO_PULLUP_DISABLE;
    io.pull_down_en    = GPIO_PULLDOWN_DISABLE;
    io.pin_bit_mask    = (1ULL << PIN_DC) | (1ULL << PIN_RST);
    gpio_config(&io);
    set_dc(PIN_DC, false);
    gpio_set_level(static_cast<gpio_num_t>(PIN_RST), 1);
    m_dc = PIN_DC;

    spi_bus_config_t bus{};
    bus.mosi_io_num    = PIN_MOSI;
    bus.miso_io_num    = -1;
    bus.sclk_io_num    = PIN_SCLK;
    bus.quadwp_io_num  = -1;
    bus.quadhd_io_num  = -1;
    // Must fit one push_frame() band (60 rows * WIDTH * 2 bytes = 28,800).
    // NOTE: the S3 SPI DMA engine caps a single transaction at 32 KiB
    // (SPI_LL_DMA_MAX_BIT_LEN), so a full 115,200-byte frame cannot be
    // sent at once — push_frame() sends it in bands (see above).
    bus.max_transfer_sz = 60 * DisplayConfig::WIDTH * 2;

    esp_err_t err = spi_bus_initialize(DisplayConfig::SPI_HOST, &bus, SPI_DMA_CH_AUTO);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "spi_bus_initialize failed (%s)", esp_err_to_name(err));
        return false;
    }

    spi_device_interface_config_t dev{};
    dev.clock_speed_hz = DisplayConfig::SPI_FREQ_HZ;
    dev.mode           = 0;
    dev.spics_io_num   = PIN_CS;
    dev.queue_size     = 8;
    err = spi_bus_add_device(DisplayConfig::SPI_HOST, &dev, reinterpret_cast<spi_device_handle_t*>(&m_spi));
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "spi_bus_add_device failed (%s)", esp_err_to_name(err));
        spi_bus_free(DisplayConfig::SPI_HOST);
        return false;
    }

    hw_reset();

    cmd(0x01); vTaskDelay(pdMS_TO_TICKS(150)); // SWRESET
    cmd(0x11); vTaskDelay(pdMS_TO_TICKS(200)); // SLPOUT
    cmd(0x36); data8(0x00);                    // MADCTL
    cmd(0x3A); data8(0x55);                    // COLMOD 16bpp
    cmd(0x21);                                 // INVON
    cmd(0x13);                                 // NORON
    cmd(0x29);                                 // DISPON
    vTaskDelay(pdMS_TO_TICKS(80));

    // 64-byte aligned so SPI DMA can read the PSRAM framebuffer directly
    // (SPI_TRANS_DMA_USE_PSRAM in push_pixels) with no internal-RAM copy.
    m_fb = static_cast<uint16_t*>(heap_caps_aligned_alloc(64,
        static_cast<size_t>(DisplayConfig::WIDTH) * DisplayConfig::HEIGHT * sizeof(uint16_t),
        MALLOC_CAP_SPIRAM | MALLOC_CAP_DMA));
    if (!m_fb) {
        ESP_LOGE(TAG, "framebuffer alloc failed (%d bytes)",
                 DisplayConfig::WIDTH * DisplayConfig::HEIGHT * 2);
        return false;
    }
    memset(m_fb, 0, static_cast<size_t>(DisplayConfig::WIDTH) * DisplayConfig::HEIGHT * sizeof(uint16_t));

    m_ready = true;
    ESP_LOGI(TAG, "ST7789 ready (%dMHz, SCLK=%d MOSI=%d CS=%d DC=%d RST=%d), fb=%p",
             DisplayConfig::SPI_FREQ_HZ / 1000000, PIN_SCLK, PIN_MOSI, PIN_CS, PIN_DC, PIN_RST, (void*)m_fb);
    return true;
}

void St7789::hw_reset() {
    gpio_set_level(static_cast<gpio_num_t>(DisplayConfig::PIN_RST), 0);
    vTaskDelay(pdMS_TO_TICKS(40));
    gpio_set_level(static_cast<gpio_num_t>(DisplayConfig::PIN_RST), 1);
    vTaskDelay(pdMS_TO_TICKS(150));
}

void St7789::cmd(uint8_t v) {
    set_dc(m_dc, false);
    spi_transaction_t t{};
    t.length    = 8;
    t.tx_buffer = &v;
    spi_device_transmit(static_cast<spi_device_handle_t>(m_spi), &t);
}

void St7789::data8(uint8_t v) {
    set_dc(m_dc, true);
    spi_transaction_t t{};
    t.length    = 8;
    t.tx_buffer = &v;
    spi_device_transmit(static_cast<spi_device_handle_t>(m_spi), &t);
}

void St7789::data16(uint16_t v) {
    set_dc(m_dc, true);
    uint8_t buf[2] = { static_cast<uint8_t>(v >> 8), static_cast<uint8_t>(v & 0xFF) };
    spi_transaction_t t{};
    t.length    = 16;
    t.tx_buffer = buf;
    spi_device_transmit(static_cast<spi_device_handle_t>(m_spi), &t);
}

void St7789::set_window(int x0, int y0, int x1, int y1) {
    if (x0 < 0) x0 = 0;
    if (y0 < 0) y0 = 0;
    if (x1 > DisplayConfig::WIDTH - 1)  x1 = DisplayConfig::WIDTH - 1;
    if (y1 > DisplayConfig::HEIGHT - 1) y1 = DisplayConfig::HEIGHT - 1;
    cmd(0x2A); // CASET
    data16(static_cast<uint16_t>(x0)); data16(static_cast<uint16_t>(x1));
    cmd(0x2B); // PASET
    data16(static_cast<uint16_t>(y0)); data16(static_cast<uint16_t>(y1));
    cmd(0x2C); // RAMWR
}

void St7789::push_pixels(const uint8_t* data, size_t bytes) {
    set_dc(m_dc, true);
    spi_transaction_t t{};
    t.length    = static_cast<int>(bytes * 8);
    t.tx_buffer = data;
    // Framebuffer lives in PSRAM. Without this flag the SPI driver copies
    // every band into a temporary *internal* DMA buffer (up to 28.8 KB);
    // with Bluetooth on there isn't that much internal RAM left ("Failed to
    // allocate priv TX buffer"). With it, DMA reads PSRAM directly (any
    // unaligned remainder is staged in PSRAM, not internal RAM).
    if (esp_ptr_external_ram(data)) t.flags |= SPI_TRANS_DMA_USE_PSRAM;
    spi_device_transmit(static_cast<spi_device_handle_t>(m_spi), &t);
}

void St7789::push_fill(size_t pixel_count, uint16_t c) {
    uint8_t buf[1024];
    const uint8_t hi = static_cast<uint8_t>(c >> 8);
    const uint8_t lo = static_cast<uint8_t>(c & 0xFF);
    for (size_t i = 0; i + 1 < sizeof(buf); i += 2) {
        buf[i] = hi;
        buf[i + 1] = lo;
    }
    set_dc(m_dc, true);
    while (pixel_count > 0) {
        size_t chunk = (pixel_count * 2 > sizeof(buf)) ? (sizeof(buf) / 2) : pixel_count;
        spi_transaction_t t{};
        t.length    = static_cast<int>(chunk * 16);
        t.tx_buffer = buf;
        spi_device_transmit(static_cast<spi_device_handle_t>(m_spi), &t);
        pixel_count -= chunk;
    }
}

// ─── Power ─────────────────────────────────────────────────
void St7789::power_on()  { cmd(0x11); vTaskDelay(pdMS_TO_TICKS(20)); }
void St7789::power_off() { cmd(0x10); } // SLEEPIN

// ─── Framebuffer ───────────────────────────────────────────
// ST7789 expects big-endian RGB565 over the wire; store it that way
// in RAM so push_frame() can send the buffer as-is with no per-pixel
// byte-swap on the hot path.
inline void St7789::put_px(int x, int y, uint16_t c) {
    if (!m_fb) return;
    if ((unsigned)x >= (unsigned)DisplayConfig::WIDTH ||
        (unsigned)y >= (unsigned)DisplayConfig::HEIGHT) return;
    m_fb[y * DisplayConfig::WIDTH + x] = static_cast<uint16_t>((c >> 8) | (c << 8));
}

void St7789::push_frame() {
    if (!m_fb) return;
    // ESP32-S3 SPI DMA caps a single transaction at SPI_LL_DMA_MAX_BIT_LEN
    // (256 Kib = 32 KiB), so push the frame in 60-row bands (28,800 bytes
    // each) instead of one 115,200-byte transfer (rejected as
    // "txdata transfer > hardware max supported len").
    constexpr int BAND_ROWS = 60;
    for (int y0 = 0; y0 < DisplayConfig::HEIGHT; y0 += BAND_ROWS) {
        int y1 = y0 + BAND_ROWS - 1;
        if (y1 > DisplayConfig::HEIGHT - 1) y1 = DisplayConfig::HEIGHT - 1;
        set_window(0, y0, DisplayConfig::WIDTH - 1, y1);
        push_pixels(reinterpret_cast<const uint8_t*>(
                        m_fb + static_cast<size_t>(y0) * DisplayConfig::WIDTH),
                    static_cast<size_t>(y1 - y0 + 1) * DisplayConfig::WIDTH * sizeof(uint16_t));
    }
}

// ─── Shapes (now RAM-only; nothing hits SPI until push_frame()) ─
void St7789::fill_screen(uint16_t c) {
    if (!m_fb) return;
    const uint16_t swapped = static_cast<uint16_t>((c >> 8) | (c << 8));
    const size_t n = static_cast<size_t>(DisplayConfig::WIDTH) * DisplayConfig::HEIGHT;
    for (size_t i = 0; i < n; ++i) m_fb[i] = swapped;
}

void St7789::fill_rect(int x, int y, int w, int h, uint16_t c) {
    if (w <= 0 || h <= 0) return;
    if (x >= DisplayConfig::WIDTH || y >= DisplayConfig::HEIGHT) return;
    if (x + w <= 0 || y + h <= 0) return;
    if (x < 0) { w += x; x = 0; }
    if (y < 0) { h += y; y = 0; }
    if (w > DisplayConfig::WIDTH - x)  w = DisplayConfig::WIDTH - x;
    if (h > DisplayConfig::HEIGHT - y) h = DisplayConfig::HEIGHT - y;
    for (int row = y; row < y + h; ++row)
        for (int col = x; col < x + w; ++col)
            put_px(col, row, c);
}

void St7789::draw_rect(int x, int y, int w, int h, uint16_t c) {
    if (w < 0 || h < 0) return;
    if (w == 0 || h == 0) return;
    draw_hline(x, y, w, c);
    draw_hline(x, y + h - 1, w, c);
    draw_vline(x, y, h, c);
    draw_vline(x + w - 1, y, h, c);
}

void St7789::draw_hline(int x, int y, int len, uint16_t c) { fill_rect(x, y, len, 1, c); }
void St7789::draw_vline(int x, int y, int len, uint16_t c) { fill_rect(x, y, 1, len, c); }

void St7789::fill_triangle(int x0, int y0, int x1, int y1, int x2, int y2, uint16_t c) {
    // Sort vertices by y (ascending).
    if (y0 > y1) { int t = y0; y0 = y1; y1 = t; t = x0; x0 = x1; x1 = t; }
    if (y1 > y2) { int t = y1; y1 = y2; y2 = t; t = x1; x1 = x2; x2 = t; }
    if (y0 > y1) { int t = y0; y0 = y1; y1 = t; t = x0; x0 = x1; x1 = t; }
    if (y0 == y2) return; // degenerate
    auto edge_x = [](int xa, int ya, int xb, int yb, int y) -> int {
        if (yb == ya) return xa;
        return xa + (xb - xa) * (y - ya) / (yb - ya);
    };
    for (int y = y0; y <= y2; ++y) {
        int xa, xb;
        if (y <= y1) {
            xa = edge_x(x0, y0, x1, y1, y);
            xb = edge_x(x0, y0, x2, y2, y);
        } else {
            xa = edge_x(x1, y1, x2, y2, y);
            xb = edge_x(x0, y0, x2, y2, y);
        }
        if (xa > xb) { int t = xa; xa = xb; xb = t; }
        draw_hline(xa, y, xb - xa + 1, c);
    }
}

// ─── Text ──────────────────────────────────────────────────
void St7789::draw_text(int x, int y, std::string_view text, FontSize size, uint16_t color) {
    draw_text_scaled(x, y, text, static_cast<int>(size), color);
}

void St7789::draw_text_scaled(int x, int y, std::string_view text, int scale, uint16_t color) {
    if (scale <= 0) return;

    // glcdfont is column-major: each of the 5 bytes is one glyph
    // column, and bit k of that byte is the pixel at row k (bit0 =
    // top row). Reproduces Adafruit_GFX's classic drawChar exactly.
    int xpos = x;
    int ypos = y;
    for (char ch : text) {
        if (ch == '\n') {
            xpos = x;
            ypos += 8 * scale;
            continue;
        }
        uint8_t c = static_cast<uint8_t>(ch);
        if (c < 0x20 || c > 0x7E) c = ' ';
        const uint8_t* g = &kFont5x7[(c - 0x20) * 5];
        for (int col = 0; col < 5; ++col) {
            uint8_t b = g[col];
            int run_start = -1;
            for (int row = 0; row <= 7; ++row) {
                bool on = (b & (1u << row)) != 0;
                if (on && run_start < 0) run_start = row;
                if (!on && run_start >= 0) {
                    fill_rect(xpos + col * scale, ypos + run_start * scale,
                              scale, (row - run_start) * scale, color);
                    run_start = -1;
                }
            }
            if (run_start >= 0) {
                fill_rect(xpos + col * scale, ypos + run_start * scale,
                          scale, (8 - run_start) * scale, color);
            }
        }
        xpos += 6 * scale;
    }
}

int St7789::text_width(std::string_view text, FontSize size) const {
    return static_cast<int>(text.size()) * 6 * static_cast<int>(size);
}

// ─── GFX bitmap-font text (Adafruit drawChar logic, transparent bg) ──
const GFXglyph* gfx_glyph_for(const GFXfont* font, char ch) {
    uint8_t c = static_cast<uint8_t>(ch);
    if (c < font->first || c > font->last) c = '?';
    return &font->glyph[c - font->first];
}

void St7789::gfx_text_bounds(std::string_view text, const GFXfont* font, int size,
                             int* w_out, int* h_out) const {
    int w = 0, top = 0, bottom = 0;
    bool any = false;
    if (font && size > 0) {
        for (char ch : text) {
            const GFXglyph* g = gfx_glyph_for(font, ch);
            w += static_cast<int>(g->xAdvance) * size;
            if (g->height == 0) continue;
            if (!any || g->yOffset < top) top = g->yOffset;
            const int bot = static_cast<int>(g->yOffset) + static_cast<int>(g->height);
            if (!any || bot > bottom) bottom = bot;
            any = true;
        }
    }
    if (w_out) *w_out = w;
    if (h_out) *h_out = any ? (bottom - top) * size : 0;
}

void St7789::draw_gfx_text(int x, int y, std::string_view text,
                           const GFXfont* font, int size, uint16_t color) {
    if (!m_fb || !font || size <= 0) return;
    int tw = 0, th = 0;
    gfx_text_bounds(text, font, size, &tw, &th);
    if (tw <= 0 || th <= 0) return;
    // Top-align: baseline sits -minTop below y.
    int8_t top = 0;
    bool any = false;
    for (char ch : text) {
        const GFXglyph* g = gfx_glyph_for(font, ch);
        if (g->height == 0) continue;
        if (!any || g->yOffset < top) top = g->yOffset;
        any = true;
    }
    const int baseline = y - static_cast<int>(top) * size;
    int xpos = x;
    for (char ch : text) {
        const GFXglyph* g = gfx_glyph_for(font, ch);
        const uint8_t w = g->width, h = g->height;
        const int xo = g->xOffset, yo = g->yOffset;
        uint16_t bo = g->bitmapOffset;
        uint8_t bits = 0, bit = 0;
        for (int yy = 0; yy < h; ++yy) {
            for (int xx = 0; xx < w; ++xx) {
                if ((bit++ & 7) == 0) bits = font->bitmap[bo++];
                if (bits & 0x80) {
                    if (size == 1) {
                        put_px(xpos + xo + xx, baseline + yo + yy, color);
                    } else {
                        fill_rect(xpos + (xo + xx) * size, baseline + (yo + yy) * size,
                                  size, size, color);
                    }
                }
                bits <<= 1;
            }
        }
        xpos += static_cast<int>(g->xAdvance) * size;
    }
}

// ─── Bitmap ────────────────────────────────────────────────
void St7789::draw_bitmap(int x, int y, int w, int h, const uint8_t* mask, uint16_t fg) {
    const int bytes_per_row = (w + 7) / 8;
    for (int row = 0; row < h; ++row) {
        const uint8_t* src = mask + row * bytes_per_row;
        int run_start = -1;
        for (int col = 0; col <= w; ++col) {
            bool on = (col < w) && (src[col / 8] & (0x80u >> (col % 8))) != 0;
            if (on && run_start < 0) run_start = col;
            if (!on && run_start >= 0) {
                fill_rect(x + run_start, y + row, col - run_start, 1, fg);
                run_start = -1;
            }
        }
    }
}

// ─── RGB565 sprite blit (RAM-only; call push_window/push_frame after) ─
// data is CPU-order RGB565; byte-swapped once on write (see put_px).
void St7789::draw_rgb565_image(int x, int y, int w, int h, const uint16_t* data) {
    if (!m_fb || !data || w <= 0 || h <= 0) return;
    if (x >= DisplayConfig::WIDTH || y >= DisplayConfig::HEIGHT) return;
    if (x + w <= 0 || y + h <= 0) return;
    const int w0 = w;
    int sx0 = 0, sy0 = 0;
    if (x < 0) { sx0 = -x; w += x; x = 0; }
    if (y < 0) { sy0 = -y; h += y; y = 0; }
    if (w > DisplayConfig::WIDTH - x)  w = DisplayConfig::WIDTH - x;
    if (h > DisplayConfig::HEIGHT - y) h = DisplayConfig::HEIGHT - y;
    for (int row = 0; row < h; ++row) {
        const uint16_t* src = data + static_cast<size_t>(sy0 + row) * static_cast<size_t>(w0) + static_cast<size_t>(sx0);
        uint16_t* dst = m_fb + static_cast<size_t>(y + row) * static_cast<size_t>(DisplayConfig::WIDTH) + static_cast<size_t>(x);
        for (int col = 0; col < w; ++col) {
            uint16_t c = src[col];
            dst[col] = static_cast<uint16_t>((c >> 8) | (c << 8));
        }
    }
}

void St7789::draw_rgb565_image_scaled_transparent(int x, int y, int w, int h,
                                                  const uint16_t* data, uint16_t transparent,
                                                  int num, int den) {
    if (!m_fb || !data || w <= 0 || h <= 0 || num <= 0 || den <= 0) return;
    for (int r = 0; r < h; ++r) {
        const int y0 = y + r * num / den, y1 = y + (r + 1) * num / den;
        if (y1 <= 0 || y0 >= DisplayConfig::HEIGHT) continue;
        const uint16_t* src = data + static_cast<size_t>(r) * static_cast<size_t>(w);
        for (int c = 0; c < w; ++c) {
            const uint16_t px = src[c];
            if (px == transparent) continue;
            const int x0 = x + c * num / den, x1 = x + (c + 1) * num / den;
            for (int yy = y0; yy < y1; ++yy)
                for (int xx = x0; xx < x1; ++xx) put_px(xx, yy, px);
        }
    }
}

void St7789::draw_rgb565_image_transparent(int x, int y, int w, int h,
                                           const uint16_t* data, uint16_t transparent) {
    if (!m_fb || !data || w <= 0 || h <= 0) return;
    if (x >= DisplayConfig::WIDTH || y >= DisplayConfig::HEIGHT) return;
    if (x + w <= 0 || y + h <= 0) return;
    const int w0 = w;
    int sx0 = 0, sy0 = 0;
    if (x < 0) { sx0 = -x; w += x; x = 0; }
    if (y < 0) { sy0 = -y; h += y; y = 0; }
    if (w > DisplayConfig::WIDTH - x)  w = DisplayConfig::WIDTH - x;
    if (h > DisplayConfig::HEIGHT - y) h = DisplayConfig::HEIGHT - y;
    for (int row = 0; row < h; ++row) {
        const uint16_t* src = data + static_cast<size_t>(sy0 + row) * static_cast<size_t>(w0) + static_cast<size_t>(sx0);
        uint16_t* dst = m_fb + static_cast<size_t>(y + row) * static_cast<size_t>(DisplayConfig::WIDTH) + static_cast<size_t>(x);
        for (int col = 0; col < w; ++col) {
            uint16_t c = src[col];
            if (c == transparent) continue;
            dst[col] = static_cast<uint16_t>((c >> 8) | (c << 8));
        }
    }
}

void St7789::draw_rgb565_subimage(int x, int y, int srcW, int sx, int sy,
                                   int w, int h, const uint16_t* data) {
    if (!m_fb || !data || w <= 0 || h <= 0 || srcW <= 0) return;
    if (x >= DisplayConfig::WIDTH || y >= DisplayConfig::HEIGHT) return;
    if (x + w <= 0 || y + h <= 0) return;
    if (sx < 0) { w += sx; x -= sx; sx = 0; }
    if (sy < 0) { h += sy; y -= sy; sy = 0; }
    if (x < 0) { w += x; sx -= x; x = 0; }
    if (y < 0) { h += y; sy -= y; y = 0; }
    if (w > DisplayConfig::WIDTH - x)  w = DisplayConfig::WIDTH - x;
    if (h > DisplayConfig::HEIGHT - y) h = DisplayConfig::HEIGHT - y;
    if (w > srcW - sx) w = srcW - sx;
    if (w <= 0 || h <= 0) return;
    for (int row = 0; row < h; ++row) {
        const uint16_t* src = data + static_cast<size_t>(sy + row) * static_cast<size_t>(srcW) + static_cast<size_t>(sx);
        uint16_t* dst = m_fb + static_cast<size_t>(y + row) * static_cast<size_t>(DisplayConfig::WIDTH) + static_cast<size_t>(x);
        for (int col = 0; col < w; ++col) {
            uint16_t c = src[col];
            dst[col] = static_cast<uint16_t>((c >> 8) | (c << 8));
        }
    }
}

void St7789::blit_blurred_subimage(int x, int y, int srcW, int sx, int sy,
                                   int w, int h, const uint16_t* data,
                                   int radius, uint8_t keep) {
    if (!m_fb || !data || w <= 0 || h <= 0 || srcW <= 0) return;
    if (radius < 0) radius = 0;
    if (radius > 8) radius = 8;
    if (x < 0) { w += x; sx -= x; x = 0; }
    if (y < 0) { h += y; sy -= y; y = 0; }
    if (w > DisplayConfig::WIDTH - x)  w = DisplayConfig::WIDTH - x;
    if (h > DisplayConfig::HEIGHT - y) h = DisplayConfig::HEIGHT - y;
    if (sx < 0) { w += sx; x -= sx; sx = 0; }
    if (sy < 0) { h += sy; y -= sy; sy = 0; }
    if (w > srcW - sx) w = srcW - sx;
    if (w <= 0 || h <= 0) return;

    const size_t n = static_cast<size_t>(w) * static_cast<size_t>(h);
    uint16_t* tmp = static_cast<uint16_t*>(
        heap_caps_malloc(n * sizeof(uint16_t), MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT));
    if (!tmp) {
        draw_rgb565_subimage(x, y, srcW, sx, sy, w, h, data); // sharp fallback
        return;
    }
    for (int row = 0; row < h; ++row) {
        memcpy(tmp + static_cast<size_t>(row) * static_cast<size_t>(w),
               data + static_cast<size_t>(sy + row) * static_cast<size_t>(srcW) + static_cast<size_t>(sx),
               static_cast<size_t>(w) * sizeof(uint16_t));
    }

    // Single-pass 2D box blur from the snapshot; edge samples clamp.
    // data/tmp are CPU-order RGB565; fb wants byte-swapped (see put_px).
    const int d = 2 * radius + 1;
    const int div = d * d;
    for (int row = 0; row < h; ++row) {
        uint16_t* dst = m_fb + static_cast<size_t>(y + row) * static_cast<size_t>(DisplayConfig::WIDTH) + static_cast<size_t>(x);
        for (int col = 0; col < w; ++col) {
            int rs = 0, gs = 0, bs = 0;
            for (int ky = -radius; ky <= radius; ++ky) {
                int sr = row + ky;
                if (sr < 0) sr = 0;
                if (sr > h - 1) sr = h - 1;
                const uint16_t* srow = tmp + static_cast<size_t>(sr) * static_cast<size_t>(w);
                for (int kx = -radius; kx <= radius; ++kx) {
                    int sc = col + kx;
                    if (sc < 0) sc = 0;
                    if (sc > w - 1) sc = w - 1;
                    const uint16_t c = srow[sc];
                    rs += (c >> 11) & 0x1F;
                    gs += (c >> 5) & 0x3F;
                    bs += c & 0x1F;
                }
            }
            const uint16_t c = static_cast<uint16_t>(
                ((((rs / div) * keep / 256) & 0x1F) << 11) |
                ((((gs / div) * keep / 256) & 0x3F) << 5) |
                 (((bs / div) * keep / 256) & 0x1F));
            dst[col] = static_cast<uint16_t>((c >> 8) | (c << 8));
        }
    }
    heap_caps_free(tmp);
}

void St7789::push_window(int x, int y, int w, int h) {
    if (!m_fb || w <= 0 || h <= 0) return;
    if (x >= DisplayConfig::WIDTH || y >= DisplayConfig::HEIGHT) return;
    if (x < 0) { w += x; x = 0; }
    if (y < 0) { h += y; y = 0; }
    if (w > DisplayConfig::WIDTH - x)  w = DisplayConfig::WIDTH - x;
    if (h > DisplayConfig::HEIGHT - y) h = DisplayConfig::HEIGHT - y;
    constexpr int BAND_ROWS = 60;
    // Staging buffer sized for the largest real window (Yeti sprite: 96px
    // wide → 60*96*2 = 11,520 B .bss) instead of a full-width band
    // (60*240*2 = 28,800 B). Static DRAM is DMA-capable on S3, so this is
    // safe for spi_device_transmit. Wider-than-sprite windows fall back to
    // row-by-row transfers below (more transactions, zero extra RAM).
    constexpr int kStagingMaxW = 96;
    for (int y0 = y; y0 < y + h; y0 += BAND_ROWS) {
        int y1 = y0 + BAND_ROWS - 1;
        if (y1 > y + h - 1) y1 = y + h - 1;
        if (w == DisplayConfig::WIDTH) {
            set_window(x, y0, x + w - 1, y1);
            push_pixels(reinterpret_cast<const uint8_t*>(
                            m_fb + static_cast<size_t>(y0) * DisplayConfig::WIDTH + static_cast<size_t>(x)),
                        static_cast<size_t>(y1 - y0 + 1) * static_cast<size_t>(w) * sizeof(uint16_t));
        } else if (w <= kStagingMaxW) {
            set_window(x, y0, x + w - 1, y1);
            static uint8_t s_line[60 * 96 * 2];
            uint8_t* q = s_line;
            for (int r = y0; r <= y1; ++r) {
                const uint8_t* src = reinterpret_cast<const uint8_t*>(
                    m_fb + static_cast<size_t>(r) * DisplayConfig::WIDTH + static_cast<size_t>(x));
                memcpy(q, src, static_cast<size_t>(w) * sizeof(uint16_t));
                q += static_cast<size_t>(w) * sizeof(uint16_t);
            }
            push_pixels(s_line, static_cast<size_t>(y1 - y0 + 1) * static_cast<size_t>(w) * sizeof(uint16_t));
        } else {
            // Wide partial window: each row slice is contiguous in the
            // framebuffer, so send it directly with no staging copy.
            for (int r = y0; r <= y1; ++r) {
                set_window(x, r, x + w - 1, r);
                push_pixels(reinterpret_cast<const uint8_t*>(
                                m_fb + static_cast<size_t>(r) * DisplayConfig::WIDTH + static_cast<size_t>(x)),
                            static_cast<size_t>(w) * sizeof(uint16_t));
            }
        }
    }
}

void St7789::draw_progress_bar(int x, int y, int w, int h, uint8_t percent, uint16_t c) {
    if (percent > 100) percent = 100;
    draw_rect(x, y, w, h, c);
    int fill = (w - 2) * percent / 100;
    if (fill > 0) fill_rect(x + 1, y + 1, fill, h - 2, c);
}

} // namespace Fuchey