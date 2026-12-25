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
    if (x < 0) { w += x; x = 0; }
    if (y < 0) { h += y; y = 0; }
    if (x + w > cfg_.width) w = cfg_.width - x;
    if (y + h > cfg_.height) h = cfg_.height - y;
    return w > 0 && h > 0;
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
    if (y >= cfg_.height || y + 8 <= 0 || x >= cfg_.width) return HAL_OK;
    xSemaphoreTake(mutex_, portMAX_DELAY);
    const uint16_t fg16 = swap16(fg);
    const uint16_t bg16 = swap16(bg);
    const size_t max_chars = static_cast<size_t>(cfg_.width / 6 > 0 ? cfg_.width / 6 : 1);
    size_t pos = 0;
    int cx = x;
    while (pos < len && cx < cfg_.width) {
        size_t n = len - pos;
        if (n > max_chars) n = max_chars;
        int w = static_cast<int>(n) * 6;
        if (cx + w > cfg_.width) w = cfg_.width - cx;
        if (w <= 0) break;
        for (int row = 0; row < 8; ++row) {
            uint16_t* line = linebuf_ + row * w;
            for (int col = 0; col < w; ++col) {
                const int ci = col / 6;
                const int cc = col % 6;
                line[col] = font_pixel(static_cast<unsigned char>(str[pos + ci]), cc, row) ? fg16 : bg16;
            }
        }
        int rows = 8;
        const int yy = y < 0 ? 0 : y;
        if (yy + rows > cfg_.height) rows = cfg_.height - yy;
        flush_rows(cx, yy, w, rows);
        cx += w;
        pos += n;
    }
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
