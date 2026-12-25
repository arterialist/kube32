#pragma once

// Parameterized SPI ST7789 dirty-rect display driver using ESP-IDF esp_lcd.
// Streams dirty rectangles through an 8-row DMA line buffer (no full
// framebuffer), matching Cardputer's display API and 6x8 font rendering.

#include "hal/hal_types.hpp"

#include <cstddef>
#include <cstdint>

#if defined(KUBE32_TARGET_ESP32)
#include "driver/spi_common.h"
#include "esp_lcd_panel_io.h"
#include "esp_lcd_panel_ops.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#endif

namespace kube32::hal {

struct SpiSt7789Config {
    int width{240};
    int height{135};
    int mosi{-1};
    int miso{-1};     // optional (set when sharing SPI bus with microSD)
    int sclk{-1};
    int cs{-1};
    int dc{-1};
    int rst{-1};
    int backlight{-1};
    int power_enable{-1};      // optional rail enable GPIO (pulled HIGH before init)
    int gap_x{0};
    int gap_y{0};
    bool swap_xy{false};
    bool mirror_x{false};
    bool mirror_y{false};
    bool invert_color{true};
    bool bgr_order{false};
    bool backlight_active_low{false};
    uint32_t pclk_hz{40 * 1000 * 1000};
    int spi_host{1};           // 1 = SPI2_HOST, 2 = SPI3_HOST
};

class SpiSt7789Display {
public:
    explicit SpiSt7789Display(const SpiSt7789Config& cfg) : cfg_(cfg) {}

    bool init();
    void shutdown();
    bool available() const { return ok_; }
    DisplayInfo info() const { return {cfg_.width, cfg_.height, KUBE32_DISPLAY_RGB565}; }

    int32_t text(int32_t x, int32_t y, const char* s, size_t len, uint16_t fg, uint16_t bg);
    int32_t rect(int32_t x, int32_t y, int32_t w, int32_t h, uint16_t color);
    int32_t bar(int32_t x, int32_t y, int32_t w, int32_t h, uint32_t pct, uint16_t fg, uint16_t bg);
    int32_t blit(int32_t x, int32_t y, int32_t w, int32_t h, const uint16_t* pixels);

    // Mask of GPIOs owned by this display configuration (excluding -1 pins)
    uint64_t gpio_mask() const;

    // Clips a rectangle to [0, width) x [0, height); returns false when empty
    static bool clip_rect(int width, int height, int& x, int& y, int& w, int& h);
    // Clips a horizontal text span starting at (x, y) of `len` 6x8 glyphs to
    // the display bounds. Outputs the first visible glyph column offset
    // `skip_px`, visible screen x `out_x`, visible width `out_w`, and vertical
    // slice `out_y`, `out_rows`, `skip_row`. Returns false when fully clipped.
    static bool clip_text_span(int width, int height, int x, int y, size_t len,
                               int& out_x, int& out_w, int& skip_px,
                               int& out_y, int& out_rows, int& skip_row);

private:
    SpiSt7789Config cfg_;
    bool ok_{false};
#if defined(KUBE32_TARGET_ESP32)
    static bool IRAM_ATTR on_flushed(esp_lcd_panel_io_handle_t, esp_lcd_panel_io_event_data_t*, void* user_ctx);
    bool clip(int& x, int& y, int& w, int& h) const;
    void flush_rows(int x, int y, int w, int rows);
    void set_backlight(bool on);

    esp_lcd_panel_io_handle_t io_{nullptr};
    esp_lcd_panel_handle_t panel_{nullptr};
    SemaphoreHandle_t mutex_{nullptr};
    SemaphoreHandle_t flushed_{nullptr};
    uint16_t* linebuf_{nullptr};
#endif
};

}  // namespace kube32::hal
