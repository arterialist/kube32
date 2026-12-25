#include "hal/spi_st7789.hpp"

#include "hal/display_font.hpp"

#include <cstring>

namespace kube32::hal {

uint64_t SpiSt7789Display::gpio_mask() const {
    uint64_t mask = 0;
    for (int pin : {cfg_.mosi, cfg_.miso, cfg_.sclk, cfg_.cs, cfg_.dc, cfg_.rst, cfg_.backlight, cfg_.power_enable}) {
        if (pin >= 0 && pin < 64) mask |= (1ULL << pin);
    }
    return mask;
}

bool SpiSt7789Display::clip_rect(int width, int height, int& x, int& y, int& w, int& h) {
    if (width <= 0 || height <= 0 || w <= 0 || h <= 0) return false;
    if (x < 0) {
        if (w <= -x) return false;
        w += x;
        x = 0;
    }
    if (y < 0) {
        if (h <= -y) return false;
        h += y;
        y = 0;
    }
    if (x >= width || y >= height) return false;
    if (w > width - x) w = width - x;
    if (h > height - y) h = height - y;
    return w > 0 && h > 0;
}

bool SpiSt7789Display::clip_text_span(int width, int height, int x, int y, size_t len,
                                      int& out_x, int& out_w, int& skip_px,
                                      int& out_y, int& out_rows, int& skip_row) {
    if (width <= 0 || height <= 0 || len == 0) return false;
    if (y >= height || y + 8 <= 0 || x >= width) return false;
    const size_t max_len = static_cast<size_t>((width + 6) / 6) + (x < 0 ? static_cast<size_t>((-x + 5) / 6) : 0);
    const size_t clamped_len = len > max_len ? max_len : len;
    const int64_t total_w = static_cast<int64_t>(clamped_len) * 6;
    const int64_t x0 = x < 0 ? 0 : x;
    const int64_t x1 = (static_cast<int64_t>(x) + total_w) > width ? width : (static_cast<int64_t>(x) + total_w);
    if (x1 <= x0) return false;
    out_x = static_cast<int>(x0);
    out_w = static_cast<int>(x1 - x0);
    skip_px = static_cast<int>(x0 - x);
    const int y0 = y < 0 ? 0 : y;
    const int y1 = (y + 8) > height ? height : (y + 8);
    if (y1 <= y0) return false;
    out_y = y0;
    out_rows = y1 - y0;
    skip_row = y0 - y;
    return true;
}

#if defined(KUBE32_TARGET_ESP32)

}  // namespace kube32::hal

#include "driver/gpio.h"
#include "driver/spi_master.h"
#include "esp_heap_caps.h"
#include "esp_lcd_io_spi.h"
#include "esp_lcd_panel_st7789.h"
#include "esp_lcd_panel_vendor.h"
#include "esp_log.h"
#include "freertos/task.h"

namespace kube32::hal {

namespace {
constexpr const char* TAG = "spi_st7789";
constexpr int kLinebufRows = 8;
inline uint16_t swap16(uint16_t v) { return static_cast<uint16_t>((v << 8) | (v >> 8)); }
}  // namespace

bool IRAM_ATTR SpiSt7789Display::on_flushed(esp_lcd_panel_io_handle_t, esp_lcd_panel_io_event_data_t*, void* user_ctx) {
    auto* self = static_cast<SpiSt7789Display*>(user_ctx);
    BaseType_t woken = pdFALSE;
    if (self && self->flushed_) xSemaphoreGiveFromISR(self->flushed_, &woken);
    return woken == pdTRUE;
}

void SpiSt7789Display::set_backlight(bool on) {
    if (cfg_.backlight < 0) return;
    const int level = cfg_.backlight_active_low ? (on ? 0 : 1) : (on ? 1 : 0);
    gpio_set_level(static_cast<gpio_num_t>(cfg_.backlight), level);
}

bool SpiSt7789Display::init() {
    if (ok_) return true;
    if (cfg_.width <= 0 || cfg_.height <= 0 || cfg_.mosi < 0 || cfg_.sclk < 0 || cfg_.cs < 0 || cfg_.dc < 0) {
        return false;
    }

    if (cfg_.power_enable >= 0) {
        gpio_reset_pin(static_cast<gpio_num_t>(cfg_.power_enable));
        gpio_set_direction(static_cast<gpio_num_t>(cfg_.power_enable), GPIO_MODE_OUTPUT);
        gpio_set_level(static_cast<gpio_num_t>(cfg_.power_enable), 1);
        vTaskDelay(pdMS_TO_TICKS(10));
    }

    if (cfg_.backlight >= 0) {
        gpio_reset_pin(static_cast<gpio_num_t>(cfg_.backlight));
        gpio_set_direction(static_cast<gpio_num_t>(cfg_.backlight), GPIO_MODE_OUTPUT);
        set_backlight(true);
    }

    if (!mutex_) mutex_ = xSemaphoreCreateMutex();
    if (!flushed_) flushed_ = xSemaphoreCreateBinary();
    if (!mutex_ || !flushed_) return false;

    const size_t linebuf_bytes = static_cast<size_t>(cfg_.width) * kLinebufRows * sizeof(uint16_t);
    if (!linebuf_) {
        linebuf_ = static_cast<uint16_t*>(heap_caps_malloc(linebuf_bytes, MALLOC_CAP_DMA | MALLOC_CAP_INTERNAL));
        if (!linebuf_) {
            ESP_LOGE(TAG, "line buffer allocation failed (%u bytes)", static_cast<unsigned>(linebuf_bytes));
            return false;
        }
    }

#if SOC_SPI_PERIPH_NUM > 2
    const spi_host_device_t host = cfg_.spi_host == 2 ? SPI3_HOST : SPI2_HOST;
#else
    const spi_host_device_t host = SPI2_HOST;
#endif

    spi_bus_config_t buscfg = {};
    buscfg.mosi_io_num = cfg_.mosi;
    buscfg.miso_io_num = cfg_.miso;
    buscfg.sclk_io_num = cfg_.sclk;
    buscfg.quadwp_io_num = -1;
    buscfg.quadhd_io_num = -1;
    buscfg.max_transfer_sz = static_cast<int>(linebuf_bytes > 4096 ? linebuf_bytes : 4096);
    esp_err_t ret = spi_bus_initialize(host, &buscfg, SPI_DMA_CH_AUTO);
    if (ret != ESP_OK && ret != ESP_ERR_INVALID_STATE) {
        ESP_LOGE(TAG, "spi_bus_initialize failed: %s", esp_err_to_name(ret));
        return false;
    }

    esp_lcd_panel_io_spi_config_t io_config = {};
    io_config.cs_gpio_num = static_cast<gpio_num_t>(cfg_.cs);
    io_config.dc_gpio_num = static_cast<gpio_num_t>(cfg_.dc);
    io_config.spi_mode = 0;
    io_config.pclk_hz = cfg_.pclk_hz;
    io_config.trans_queue_depth = 4;
    io_config.on_color_trans_done = on_flushed;
    io_config.user_ctx = this;
    io_config.lcd_cmd_bits = 8;
    io_config.lcd_param_bits = 8;
    ret = esp_lcd_new_panel_io_spi(static_cast<esp_lcd_spi_bus_handle_t>(host), &io_config, &io_);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "esp_lcd_new_panel_io_spi failed: %s", esp_err_to_name(ret));
        return false;
    }

    esp_lcd_panel_dev_config_t panel_config = {};
    panel_config.reset_gpio_num = static_cast<gpio_num_t>(cfg_.rst);
    panel_config.rgb_ele_order = cfg_.bgr_order ? LCD_RGB_ELEMENT_ORDER_BGR : LCD_RGB_ELEMENT_ORDER_RGB;
    panel_config.bits_per_pixel = 16;
    ret = esp_lcd_new_panel_st7789(io_, &panel_config, &panel_);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "esp_lcd_new_panel_st7789 failed: %s", esp_err_to_name(ret));
        return false;
    }

    esp_lcd_panel_reset(panel_);
    esp_lcd_panel_init(panel_);
    esp_lcd_panel_invert_color(panel_, cfg_.invert_color);
    esp_lcd_panel_swap_xy(panel_, cfg_.swap_xy);
    esp_lcd_panel_mirror(panel_, cfg_.mirror_x, cfg_.mirror_y);
    if (cfg_.gap_x || cfg_.gap_y) esp_lcd_panel_set_gap(panel_, cfg_.gap_x, cfg_.gap_y);
    esp_lcd_panel_disp_on_off(panel_, true);

    ok_ = true;
    rect(0, 0, cfg_.width, cfg_.height, 0x10A2);
    rect(0, 0, cfg_.width, 18, 0x194B);
    static constexpr const char kBanner[] = "KUBE32  booting";
    text(6, 5, kBanner, sizeof(kBanner) - 1, 0x07FF, 0x194B);
    ESP_LOGI(TAG, "ST7789 ready (%dx%d, SPI host %d)", cfg_.width, cfg_.height, static_cast<int>(host));
    return true;
}

void SpiSt7789Display::shutdown() {
    if (!ok_) return;
    if (mutex_) xSemaphoreTake(mutex_, portMAX_DELAY);
    ok_ = false;
    set_backlight(false);
    if (panel_) esp_lcd_panel_disp_on_off(panel_, false);
    if (mutex_) xSemaphoreGive(mutex_);
}

bool SpiSt7789Display::clip(int& x, int& y, int& w, int& h) const {
    return clip_rect(cfg_.width, cfg_.height, x, y, w, h);
}

void SpiSt7789Display::flush_rows(int x, int y, int w, int rows) {
    if (!panel_ || !ok_ || rows <= 0 || w <= 0) return;
    if (esp_lcd_panel_draw_bitmap(panel_, x, y, x + w, y + rows, linebuf_) != ESP_OK) return;
    if (xSemaphoreTake(flushed_, pdMS_TO_TICKS(200)) != pdTRUE) {
        ok_ = false;
        ESP_LOGE(TAG, "LCD transfer did not end within 200 ms: display off");
    }
}

int32_t SpiSt7789Display::rect(int32_t x, int32_t y, int32_t w, int32_t h, uint16_t color) {
    if (!ok_) return HAL_ERR_NODEV;
    int cx = x, cy = y, cw = w, ch = h;
    if (!clip(cx, cy, cw, ch)) return HAL_OK;
    xSemaphoreTake(mutex_, portMAX_DELAY);
    const uint16_t c = swap16(color);
    for (int i = 0; i < cw * kLinebufRows; ++i) linebuf_[i] = c;
    for (int row = 0; row < ch; row += kLinebufRows) {
        const int rows = (ch - row < kLinebufRows) ? (ch - row) : kLinebufRows;
        flush_rows(cx, cy + row, cw, rows);
    }
    xSemaphoreGive(mutex_);
    return HAL_OK;
}

int32_t SpiSt7789Display::bar(int32_t x, int32_t y, int32_t w, int32_t h, uint32_t pct, uint16_t fg, uint16_t bg) {
    if (!ok_) return HAL_ERR_NODEV;
    if (w <= 0 || h <= 0) return HAL_OK;
    if (pct > 100) pct = 100;
    const int32_t filled = static_cast<int32_t>((static_cast<uint32_t>(w) * pct) / 100);
    if (filled > 0) rect(x, y, filled, h, fg);
    if (filled < w) rect(x + filled, y, w - filled, h, bg);
    return HAL_OK;
}

int32_t SpiSt7789Display::blit(int32_t x, int32_t y, int32_t w, int32_t h, const uint16_t* pixels) {
    if (!ok_) return HAL_ERR_NODEV;
    if (!pixels || w <= 0 || h <= 0) return HAL_OK;
    const int src_stride = w;
    int cx = x, cy = y, cw = w, ch = h;
    if (!clip(cx, cy, cw, ch)) return HAL_OK;
    const int skip_x = cx - x, skip_y = cy - y;
    xSemaphoreTake(mutex_, portMAX_DELAY);
    for (int row = 0; row < ch; row += kLinebufRows) {
        const int rows = (ch - row < kLinebufRows) ? (ch - row) : kLinebufRows;
        for (int r = 0; r < rows; ++r) {
            const uint16_t* src = pixels + static_cast<size_t>(skip_y + row + r) * src_stride + skip_x;
            uint16_t* dst = linebuf_ + static_cast<size_t>(r) * cw;
            for (int i = 0; i < cw; ++i) {
                uint16_t v;
                std::memcpy(&v, src + i, sizeof(v));
                dst[i] = swap16(v);
            }
        }
        flush_rows(cx, cy + row, cw, rows);
    }
    xSemaphoreGive(mutex_);
    return HAL_OK;
}

int32_t SpiSt7789Display::text(int32_t x, int32_t y, const char* str, size_t len, uint16_t fg, uint16_t bg) {
    if (!ok_) return HAL_ERR_NODEV;
    if (!str || len == 0) return HAL_OK;
    int out_x = 0, out_w = 0, skip_px = 0, out_y = 0, out_rows = 0, skip_row = 0;
    if (!clip_text_span(cfg_.width, cfg_.height, x, y, len, out_x, out_w, skip_px, out_y, out_rows, skip_row)) {
        return HAL_OK;
    }
    xSemaphoreTake(mutex_, portMAX_DELAY);
    const uint16_t fg16 = swap16(fg);
    const uint16_t bg16 = swap16(bg);
    // out_w <= cfg_.width and out_rows <= 8, so out_w * out_rows <= cfg_.width * kLinebufRows
    for (int r = 0; r < out_rows; ++r) {
        uint16_t* line = linebuf_ + static_cast<size_t>(r) * out_w;
        const int font_row = skip_row + r;
        for (int col = 0; col < out_w; ++col) {
            const int src_px = skip_px + col;
            const size_t ci = static_cast<size_t>(src_px / 6);
            const int cc = src_px % 6;
            line[col] = font_pixel(static_cast<unsigned char>(str[ci]), cc, font_row) ? fg16 : bg16;
        }
    }
    flush_rows(out_x, out_y, out_w, out_rows);
    xSemaphoreGive(mutex_);
    return HAL_OK;
}

#else  // host stub

bool SpiSt7789Display::init() { return false; }
void SpiSt7789Display::shutdown() {}
int32_t SpiSt7789Display::text(int32_t, int32_t, const char*, size_t, uint16_t, uint16_t) { return HAL_ERR_NODEV; }
int32_t SpiSt7789Display::rect(int32_t, int32_t, int32_t, int32_t, uint16_t) { return HAL_ERR_NODEV; }
int32_t SpiSt7789Display::bar(int32_t, int32_t, int32_t, int32_t, uint32_t, uint16_t, uint16_t) { return HAL_ERR_NODEV; }
int32_t SpiSt7789Display::blit(int32_t, int32_t, int32_t, int32_t, const uint16_t*) { return HAL_ERR_NODEV; }

#endif  // KUBE32_TARGET_ESP32

}  // namespace kube32::hal
