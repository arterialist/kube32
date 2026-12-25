#include "hal/board.hpp"

#if defined(KUBE32_TARGET_ESP32)

#include "hal/addressable_led.hpp"
#include "hal/atoms3r_cam_qr.hpp"
#include "hal/es8311_audio.hpp"
#include "hal/sd_card.hpp"
#include "hal/spi_st7789.hpp"
#include "hal/tft_keyboard_hardware.hpp"

#include "driver/gpio.h"

namespace kube32::hal {

namespace {

// Reusable board for devkits that expose an onboard WS2812 RGB LED.
class Ws2812DevkitBoard final : public Board {
public:
    Ws2812DevkitBoard(const char* board_name, int led_gpio, HardwareMaturity mat)
        : name_(board_name), led_gpio_(led_gpio), maturity_(mat), led_(led_gpio, 1) {}

    const char* name() const override { return name_; }
    HardwareMaturity maturity() const override { return maturity_; }

    bool init() override {
        led_ok_ = led_.init();
        return true;
    }

    void describe(BoardProfile& profile) const override {
        profile.name = name_;
        profile.maturity = effective_maturity(KUBE32_CHIP_MATURITY, maturity_);
        if (led_gpio_ >= 0 && led_gpio_ < 64) profile.reserved_gpio_mask |= (1ULL << led_gpio_);
        profile.rmt_tx_board_channels = led_ok_ ? 1 : 0;
        profile.onboard_devices = led_ok_ ? KUBE32_CAP_LED : 0;
    }

    int32_t led_set(uint32_t index, uint32_t rgb) override {
        return led_ok_ ? led_.set(index, rgb) : HAL_ERR_NODEV;
    }

private:
    const char* name_;
    int led_gpio_;
    HardwareMaturity maturity_;
    AddressableLed led_;
    bool led_ok_{false};
};

// Reusable board for minimal devkits without special peripherals (distinct
// board name / pin defaults / maturity from "generic").
class SimpleDevkitBoard final : public Board {
public:
    SimpleDevkitBoard(const char* board_name, HardwareMaturity mat,
                      uint64_t reachable_mask = 0,
                      BusPins i2c0 = {KUBE32_DEFAULT_I2C0_SDA, KUBE32_DEFAULT_I2C0_SCL},
                      BusPins uart1 = {KUBE32_DEFAULT_UART1_TX, KUBE32_DEFAULT_UART1_RX},
                      int led_gpio = -1)
        : name_(board_name), maturity_(mat), reachable_mask_(reachable_mask),
          i2c0_(i2c0), uart1_(uart1), led_gpio_(led_gpio) {}

    const char* name() const override { return name_; }
    HardwareMaturity maturity() const override { return maturity_; }

    bool init() override {
        if (led_gpio_ >= 0) {
            gpio_reset_pin(static_cast<gpio_num_t>(led_gpio_));
            gpio_set_direction(static_cast<gpio_num_t>(led_gpio_), GPIO_MODE_OUTPUT);
            gpio_set_level(static_cast<gpio_num_t>(led_gpio_), 1);  // active-low off
        }
        return true;
    }

    void describe(BoardProfile& profile) const override {
        profile.name = name_;
        profile.maturity = effective_maturity(KUBE32_CHIP_MATURITY, maturity_);
        if (reachable_mask_ != 0) profile.reserved_gpio_mask = KUBE32_CHIP_GPIO_MASK & ~reachable_mask_;
        if (led_gpio_ >= 0 && led_gpio_ < 64) profile.reserved_gpio_mask |= (1ULL << led_gpio_);
        profile.i2c_bus_mask = 0x1;
        profile.i2c_pins[0] = i2c0_;
        profile.i2c_pins[1] = {};
        profile.uart_port_mask = 0x2;
        profile.uart_pins[1] = uart1_;
    }

private:
    const char* name_;
    HardwareMaturity maturity_;
    uint64_t reachable_mask_;
    BusPins i2c0_;
    BusPins uart1_;
    int led_gpio_;
};

// ============================================================================
// ESP32-S3 boards
// ============================================================================
#if defined(CONFIG_IDF_TARGET_ESP32S3)

// The M5Stack Cardputer: ST7789 panel, matrix keyboard, I2S speaker and PDM
// microphone (hal/tft_keyboard_hardware.hpp) — Verified on physical hardware.
class CardputerBoard final : public Board {
public:
    const char* name() const override { return "cardputer"; }
    HardwareMaturity maturity() const override { return HardwareMaturity::Verified; }
    bool has_sd_card_slot() const override { return true; }
    bool usb_only_console() const override { return true; }

    bool init() override {
        sd_set_pins({14, 39, 40, 12, 2});
        const bool has_display = init_display_and_backlight();
        init_speaker();
        init_keyboard_scanner();
        return has_display;
    }

    void describe(BoardProfile& profile) const override {
        profile.name = name();
        profile.maturity = HardwareMaturity::Verified;
        profile.reserved_gpio_mask = peripheral_gpio_mask() | sd_gpio_mask();
        profile.i2c_bus_mask = 0x1;
        profile.i2c_pins[0] = {2, 1};     // Grove SDA, SCL
        profile.i2c_pins[1] = {};
        profile.uart_port_mask = 0x2;
        profile.uart_pins[1] = {2, 1};    // Grove TX, RX
        profile.rmt_tx_pin_mask = 1ULL << 44;
        profile.rmt_tx_default_pin = 44;  // IR LED
        profile.onboard_devices = KUBE32_CAP_DISPLAY | KUBE32_CAP_KEYBOARD | KUBE32_CAP_SPEAKER | KUBE32_CAP_MICROPHONE;
    }

    DisplayInfo display_info() const override { return {LCD_WIDTH, LCD_HEIGHT, KUBE32_DISPLAY_RGB565}; }

    int32_t display_text(int32_t x, int32_t y, const char* text, size_t len, uint16_t fg, uint16_t bg) override {
        display_draw_string_n(x, y, text, len, fg, bg);
        return HAL_OK;
    }
    int32_t display_rect(int32_t x, int32_t y, int32_t w, int32_t h, uint16_t color) override {
        display_fill_rect(x, y, w, h, color);
        return HAL_OK;
    }
    int32_t display_bar(int32_t x, int32_t y, int32_t w, int32_t h, uint32_t pct, uint16_t fg, uint16_t bg) override {
        display_draw_bar(x, y, w, h, pct, fg, bg);
        return HAL_OK;
    }
    int32_t display_blit(int32_t x, int32_t y, int32_t w, int32_t h, const uint16_t* pixels) override {
        hal::display_blit(x, y, w, h, pixels);
        return HAL_OK;
    }

    int32_t key_read() override {
        const int k = keyboard_pop();
        return k < 0 ? HAL_ERR_AGAIN : k;
    }
    void key_inject(char c) override { keyboard_inject(c); }

    int32_t tone(uint32_t freq_hz, uint32_t duration_ms, uint32_t volume_pct) override {
        play_tone(freq_hz, duration_ms, static_cast<uint8_t>(volume_pct));
        return HAL_OK;
    }
    int32_t audio_play(const int16_t* samples, uint32_t count, uint32_t sample_rate, uint32_t volume_pct) override {
        return hal::audio_play(samples, count, sample_rate, volume_pct);
    }
    int32_t mic_read(int16_t* out, uint32_t max_samples, uint32_t timeout_ms) override {
        return hal::mic_read(out, max_samples, timeout_ms);
    }
    void mic_set_gain(uint32_t gain) override { hal::mic_set_gain(gain); }
};

// The M5Stack AtomS3 Lite — Verified on physical hardware.
class AtomS3LiteBoard final : public Board {
public:
    const char* name() const override { return "atoms3-lite"; }
    HardwareMaturity maturity() const override { return HardwareMaturity::Verified; }

    bool init() override {
        led_ok_ = led_.init();
        return true;
    }

    void describe(BoardProfile& profile) const override {
        constexpr uint64_t reachable = (1ULL << 1) | (1ULL << 2) | (1ULL << 5) | (1ULL << 6) | (1ULL << 7) |
                                       (1ULL << 8) | (1ULL << 38) | (1ULL << 39) | (1ULL << 41);
        profile.name = name();
        profile.maturity = HardwareMaturity::Verified;
        profile.reserved_gpio_mask = KUBE32_CHIP_GPIO_MASK & ~reachable;
        profile.i2c_bus_mask = 0x1;
        profile.i2c_pins[0] = {2, 1};     // Grove SDA, SCL
        profile.i2c_pins[1] = {};
        profile.uart_port_mask = 0x2;
        profile.uart_pins[1] = {2, 1};    // Grove TX, RX
        profile.rmt_tx_pin_mask = 1ULL << 4;
        profile.rmt_tx_default_pin = 4;   // IR LED
        profile.rmt_tx_board_channels = led_ok_ ? 1 : 0;
        profile.onboard_devices = led_ok_ ? KUBE32_CAP_LED : 0;
    }

    int32_t led_set(uint32_t index, uint32_t rgb) override { return led_ok_ ? led_.set(index, rgb) : HAL_ERR_NODEV; }

private:
    AddressableLed led_{35, 1};
    bool led_ok_{false};
};

// M5Stack ATOMS3R-CAM (GC0308 camera + quirc QR decoder) — Experimental.
class AtomS3RCamBoard final : public Board {
public:
    const char* name() const override { return "atoms3r-cam"; }
    HardwareMaturity maturity() const override { return HardwareMaturity::Experimental; }

    bool init() override {
        qr_ok_ = qr_.init();
        return true;
    }

    void shutdown() override { qr_.shutdown(); }

    void describe(BoardProfile& profile) const override {
        constexpr uint64_t reachable = (1ULL << 1) | (1ULL << 2) | (1ULL << 5) | (1ULL << 6) | (1ULL << 7) |
                                       (1ULL << 8) | (1ULL << 38) | (1ULL << 39) | (1ULL << 41);
        profile.name = name();
        profile.maturity = HardwareMaturity::Experimental;
        profile.reserved_gpio_mask = KUBE32_CHIP_GPIO_MASK & ~reachable;
        profile.i2c_bus_mask = 0x1;
        profile.i2c_pins[0] = {2, 1};     // Grove SDA, SCL
        profile.i2c_pins[1] = {};
        profile.uart_port_mask = 0x2;
        profile.uart_pins[1] = {2, 1};    // Grove TX, RX
        profile.onboard_devices = qr_ok_ ? KUBE32_CAP_QR_SCANNER : 0;
    }

    int32_t qr_scan(char* out, uint32_t out_cap, uint32_t timeout_ms) override {
        return qr_ok_ ? qr_.scan(out, out_cap, timeout_ms) : HAL_ERR_NODEV;
    }

    int32_t camera_snapshot_jpeg(std::vector<uint8_t>& out, uint8_t quality = 75) override {
        return qr_ok_ ? qr_.snapshot_jpeg(out, quality) : HAL_ERR_NODEV;
    }

private:
    AtomS3RCamQr qr_;
    bool qr_ok_{false};
};

// Adafruit ESP32-S3 Reverse TFT Feather (ST7789 240x135, NeoPixel GPIO 33,
// TFT/I2C rail enable GPIO 7, STEMMA QT I2C GPIO 3/4, NeoPixel power GPIO 2).
class FeatherS3TftBoard final : public Board {
public:
    const char* name() const override { return "feather-s3-tft"; }
    HardwareMaturity maturity() const override { return HardwareMaturity::Experimental; }

    bool init() override {
        // Power NeoPixel rail (GPIO 2)
        gpio_reset_pin(GPIO_NUM_2);
        gpio_set_direction(GPIO_NUM_2, GPIO_MODE_OUTPUT);
        gpio_set_level(GPIO_NUM_2, 1);
        display_ok_ = display_.init();  // also enables TFT_I2C_POWER on GPIO 7
        led_ok_ = led_.init();
        return display_ok_ || led_ok_;
    }

    void shutdown() override { display_.shutdown(); }

    void describe(BoardProfile& profile) const override {
        profile.name = name();
        profile.maturity = HardwareMaturity::Experimental;
        profile.reserved_gpio_mask = display_.gpio_mask() | (1ULL << 2) | (1ULL << 33);
        profile.input_only_gpio_mask = (1ULL << 1) | (1ULL << 14);  // D1, D2 front buttons (D0 is GPIO 0)
        profile.i2c_bus_mask = 0x1;
        profile.i2c_pins[0] = {3, 4};  // STEMMA QT SDA/SCL
        profile.i2c_pins[1] = {};
        profile.uart_port_mask = 0x2;
        profile.uart_pins[1] = {39, 38};
        profile.rmt_tx_board_channels = led_ok_ ? 1 : 0;
        profile.onboard_devices = (display_ok_ ? KUBE32_CAP_DISPLAY : 0) | (led_ok_ ? KUBE32_CAP_LED : 0);
    }

    DisplayInfo display_info() const override { return display_ok_ ? display_.info() : DisplayInfo{}; }
    int32_t display_text(int32_t x, int32_t y, const char* s, size_t len, uint16_t fg, uint16_t bg) override {
        return display_ok_ ? display_.text(x, y, s, len, fg, bg) : HAL_ERR_NODEV;
    }
    int32_t display_rect(int32_t x, int32_t y, int32_t w, int32_t h, uint16_t color) override {
        return display_ok_ ? display_.rect(x, y, w, h, color) : HAL_ERR_NODEV;
    }
    int32_t display_bar(int32_t x, int32_t y, int32_t w, int32_t h, uint32_t pct, uint16_t fg, uint16_t bg) override {
        return display_ok_ ? display_.bar(x, y, w, h, pct, fg, bg) : HAL_ERR_NODEV;
    }
    int32_t display_blit(int32_t x, int32_t y, int32_t w, int32_t h, const uint16_t* pixels) override {
        return display_ok_ ? display_.blit(x, y, w, h, pixels) : HAL_ERR_NODEV;
    }
    int32_t led_set(uint32_t index, uint32_t rgb) override { return led_ok_ ? led_.set(index, rgb) : HAL_ERR_NODEV; }

private:
    SpiSt7789Display display_{{
        .width = 240, .height = 135,
        .mosi = 35, .miso = 37, .sclk = 36, .cs = 42, .dc = 40, .rst = 41,
        .backlight = 45, .power_enable = 7,
        .gap_x = 40, .gap_y = 53,
        .swap_xy = true, .mirror_x = true, .mirror_y = false, .invert_color = true,
        .spi_host = 1,
    }};
    AddressableLed led_{33, 1};
    bool display_ok_{false};
    bool led_ok_{false};
};

// Espressif ESP32-S3-BOX-3 (official esp-bsp pinout): ST7789 320x240 SPI LCD,
// ES8311 codec + NS4150B PA on GPIO 46, I2C0 on GPIO 8/18.
class Esp32S3Box3Board final : public Board {
public:
    const char* name() const override { return "esp32-s3-box-3"; }
    HardwareMaturity maturity() const override { return HardwareMaturity::Experimental; }

    bool init() override {
        display_ok_ = display_.init();
        audio_ok_ = audio_.init();
        return display_ok_ || audio_ok_;
    }

    void shutdown() override { display_.shutdown(); }

    void describe(BoardProfile& profile) const override {
        profile.name = name();
        profile.maturity = HardwareMaturity::Experimental;
        const uint64_t audio_pins = (1ULL << 2) | (1ULL << 15) | (1ULL << 16) | (1ULL << 17) |
                                    (1ULL << 45) | (1ULL << 46) | (1ULL << 1);
        profile.reserved_gpio_mask = display_.gpio_mask() | audio_pins | (1ULL << 3);  // touch INT GPIO 3
        profile.i2c_bus_mask = 0x1;
        profile.i2c_pins[0] = {8, 18};  // BSP_I2C_SDA=8, BSP_I2C_SCL=18
        profile.i2c_pins[1] = {};
        profile.i2c_reserved[0].set(0x18);  // ES8311
        profile.uart_port_mask = 0x2;
        profile.uart_pins[1] = {};  // Pmod/expansion pins chosen by pod annotations
        profile.onboard_devices = (display_ok_ ? KUBE32_CAP_DISPLAY : 0) |
                                  (audio_ok_ ? (KUBE32_CAP_SPEAKER | KUBE32_CAP_MICROPHONE) : 0);
    }

    DisplayInfo display_info() const override { return display_ok_ ? display_.info() : DisplayInfo{}; }
    int32_t display_text(int32_t x, int32_t y, const char* s, size_t len, uint16_t fg, uint16_t bg) override {
        return display_ok_ ? display_.text(x, y, s, len, fg, bg) : HAL_ERR_NODEV;
    }
    int32_t display_rect(int32_t x, int32_t y, int32_t w, int32_t h, uint16_t color) override {
        return display_ok_ ? display_.rect(x, y, w, h, color) : HAL_ERR_NODEV;
    }
    int32_t display_bar(int32_t x, int32_t y, int32_t w, int32_t h, uint32_t pct, uint16_t fg, uint16_t bg) override {
        return display_ok_ ? display_.bar(x, y, w, h, pct, fg, bg) : HAL_ERR_NODEV;
    }
    int32_t display_blit(int32_t x, int32_t y, int32_t w, int32_t h, const uint16_t* pixels) override {
        return display_ok_ ? display_.blit(x, y, w, h, pixels) : HAL_ERR_NODEV;
    }
    int32_t tone(uint32_t freq_hz, uint32_t duration_ms, uint32_t volume_pct) override {
        return audio_ok_ ? audio_.tone(freq_hz, duration_ms, volume_pct) : HAL_ERR_NODEV;
    }
    int32_t audio_play(const int16_t* samples, uint32_t count, uint32_t sample_rate, uint32_t volume_pct) override {
        return audio_ok_ ? audio_.play(samples, count, sample_rate, volume_pct) : HAL_ERR_NODEV;
    }
    int32_t mic_read(int16_t* out, uint32_t max_samples, uint32_t timeout_ms) override {
        return audio_ok_ ? audio_.mic_read(out, max_samples, timeout_ms) : HAL_ERR_NODEV;
    }
    void mic_set_gain(uint32_t gain) override { audio_.mic_set_gain(gain); }

private:
    SpiSt7789Display display_{{
        .width = 320, .height = 240,
        .mosi = 6, .miso = -1, .sclk = 7, .cs = 5, .dc = 4, .rst = 48,
        .backlight = 47, .power_enable = -1,
        .gap_x = 0, .gap_y = 0,
        .swap_xy = false, .mirror_x = true, .mirror_y = true, .invert_color = false,
        .bgr_order = true,
        .spi_host = 1,
    }};
    Es8311Audio audio_{{8, 18, 0x18, 2, 17, 45, 15, 16, 46}};
    bool display_ok_{false};
    bool audio_ok_{false};
};

#endif  // CONFIG_IDF_TARGET_ESP32S3

// ============================================================================
// Classic ESP32 boards
// ============================================================================
#if defined(CONFIG_IDF_TARGET_ESP32)

// Classic ESP32 RMII Ethernet boards (WT32-ETH01, Olimex ESP32-POE).
class Esp32EthBoard final : public Board {
public:
    Esp32EthBoard(const char* board_name, const BoardProfile::EthConfig& eth_cfg, uint64_t reserved_mask, BusPins i2c0)
        : name_(board_name), eth_cfg_(eth_cfg), reserved_mask_(reserved_mask), i2c0_(i2c0) {}

    const char* name() const override { return name_; }
    HardwareMaturity maturity() const override { return HardwareMaturity::Experimental; }
    bool init() override { return true; }

    void describe(BoardProfile& profile) const override {
        profile.name = name_;
        profile.maturity = HardwareMaturity::Experimental;
        profile.reserved_gpio_mask = reserved_mask_;
        profile.i2c_bus_mask = 0x1;
        profile.i2c_pins[0] = i2c0_;
        profile.i2c_pins[1] = {};
        profile.uart_port_mask = 0x2;
        profile.uart_pins[1] = {};  // default ESP32 UART1 {25,26} collides with RMII RXD0/RXD1
        profile.eth = eth_cfg_;
    }

private:
    const char* name_;
    BoardProfile::EthConfig eth_cfg_;
    uint64_t reserved_mask_;
    BusPins i2c0_;
};

// M5Stack M5StickC Plus2 (ESP32-PICO-V3-02, ST7789V2 135x240 SPI, GPIO 4
// power-hold, I2C 21/22, IR TX GPIO 19, buttons 37/39/35).
class M5StickCPlus2Board final : public Board {
public:
    const char* name() const override { return "m5stickc-plus2"; }
    HardwareMaturity maturity() const override { return HardwareMaturity::Experimental; }

    bool init() override {
        // Hold battery power rail HIGH immediately on boot
        gpio_reset_pin(GPIO_NUM_4);
        gpio_set_direction(GPIO_NUM_4, GPIO_MODE_OUTPUT);
        gpio_set_level(GPIO_NUM_4, 1);
        display_ok_ = display_.init();
        return display_ok_;
    }

    void shutdown() override { display_.shutdown(); }

    void describe(BoardProfile& profile) const override {
        profile.name = name();
        profile.maturity = HardwareMaturity::Experimental;
        profile.reserved_gpio_mask = display_.gpio_mask() | (1ULL << 4) | (1ULL << 2);  // HOLD=4, buzzer=2
        profile.i2c_bus_mask = 0x1;
        profile.i2c_pins[0] = {21, 22};  // internal IMU/RTC + Grove
        profile.i2c_pins[1] = {};
        profile.uart_port_mask = 0x2;
        profile.uart_pins[1] = {32, 33};
        profile.rmt_tx_pin_mask = 1ULL << 19;
        profile.rmt_tx_default_pin = 19;  // IR LED
        profile.onboard_devices = display_ok_ ? KUBE32_CAP_DISPLAY : 0;
    }

    DisplayInfo display_info() const override { return display_ok_ ? display_.info() : DisplayInfo{}; }
    int32_t display_text(int32_t x, int32_t y, const char* s, size_t len, uint16_t fg, uint16_t bg) override {
        return display_ok_ ? display_.text(x, y, s, len, fg, bg) : HAL_ERR_NODEV;
    }
    int32_t display_rect(int32_t x, int32_t y, int32_t w, int32_t h, uint16_t color) override {
        return display_ok_ ? display_.rect(x, y, w, h, color) : HAL_ERR_NODEV;
    }
    int32_t display_bar(int32_t x, int32_t y, int32_t w, int32_t h, uint32_t pct, uint16_t fg, uint16_t bg) override {
        return display_ok_ ? display_.bar(x, y, w, h, pct, fg, bg) : HAL_ERR_NODEV;
    }
    int32_t display_blit(int32_t x, int32_t y, int32_t w, int32_t h, const uint16_t* pixels) override {
        return display_ok_ ? display_.blit(x, y, w, h, pixels) : HAL_ERR_NODEV;
    }

private:
    SpiSt7789Display display_{{
        .width = 240, .height = 135,
        .mosi = 15, .miso = -1, .sclk = 13, .cs = 5, .dc = 14, .rst = 12,
        .backlight = 27, .power_enable = -1,
        .gap_x = 40, .gap_y = 52,
        .swap_xy = true, .mirror_x = true, .mirror_y = false, .invert_color = true,
        .spi_host = 1,
    }};
    bool display_ok_{false};
};

#endif  // CONFIG_IDF_TARGET_ESP32

// ============================================================================
// ESP32-S2 boards
// ============================================================================
#if defined(CONFIG_IDF_TARGET_ESP32S2)

// Adafruit Feather ESP32-S2 (NeoPixel GPIO 33 + power GPIO 21, I2C power GPIO 7, SDA 3, SCL 4).
class FeatherS2Board final : public Board {
public:
    const char* name() const override { return "feather-s2"; }
    HardwareMaturity maturity() const override { return HardwareMaturity::Experimental; }

    bool init() override {
        gpio_reset_pin(GPIO_NUM_21);
        gpio_set_direction(GPIO_NUM_21, GPIO_MODE_OUTPUT);
        gpio_set_level(GPIO_NUM_21, 1);
        gpio_reset_pin(GPIO_NUM_7);
        gpio_set_direction(GPIO_NUM_7, GPIO_MODE_OUTPUT);
        gpio_set_level(GPIO_NUM_7, 1);
        led_ok_ = led_.init();
        return true;
    }

    void describe(BoardProfile& profile) const override {
        profile.name = name();
        profile.maturity = HardwareMaturity::Experimental;
        profile.reserved_gpio_mask = (1ULL << 7) | (1ULL << 21) | (1ULL << 33);
        profile.i2c_bus_mask = 0x1;
        profile.i2c_pins[0] = {3, 4};  // STEMMA QT SDA/SCL
        profile.i2c_pins[1] = {};
        profile.uart_port_mask = 0x2;
        profile.uart_pins[1] = {39, 38};
        profile.rmt_tx_board_channels = led_ok_ ? 1 : 0;
        profile.onboard_devices = led_ok_ ? KUBE32_CAP_LED : 0;
    }

    int32_t led_set(uint32_t index, uint32_t rgb) override { return led_ok_ ? led_.set(index, rgb) : HAL_ERR_NODEV; }

private:
    AddressableLed led_{33, 1};
    bool led_ok_{false};
};

#endif  // CONFIG_IDF_TARGET_ESP32S2

// ============================================================================
// ESP32-C6 boards
// ============================================================================
#if defined(CONFIG_IDF_TARGET_ESP32C6)

// Waveshare ESP32-C6-LCD-1.47: ST7789 172x320 SPI + WS2812 GPIO 8 + microSD (shared SPI2, CS GPIO 4).
class WaveshareC6LcdBoard final : public Board {
public:
    const char* name() const override { return "waveshare-c6-lcd-1.47"; }
    HardwareMaturity maturity() const override { return HardwareMaturity::Experimental; }
    bool has_sd_card_slot() const override { return true; }

    bool init() override {
        sd_set_pins({6, 5, 7, 4, 1});  // Shared SPI2 bus: MOSI 6, MISO 5, SCK 7, SD_CS 4
        display_ok_ = display_.init();
        led_ok_ = led_.init();
        return display_ok_ || led_ok_;
    }

    void shutdown() override { display_.shutdown(); }

    void describe(BoardProfile& profile) const override {
        profile.name = name();
        profile.maturity = HardwareMaturity::Experimental;
        profile.reserved_gpio_mask = display_.gpio_mask() | (1ULL << 4) | (1ULL << 8);
        profile.i2c_bus_mask = 0x1;
        profile.i2c_pins[0] = {2, 3};
        profile.i2c_pins[1] = {};
        profile.uart_port_mask = 0x2;
        profile.uart_pins[1] = {10, 11};
        profile.rmt_tx_board_channels = led_ok_ ? 1 : 0;
        profile.onboard_devices = (display_ok_ ? KUBE32_CAP_DISPLAY : 0) | (led_ok_ ? KUBE32_CAP_LED : 0);
    }

    DisplayInfo display_info() const override { return display_ok_ ? display_.info() : DisplayInfo{}; }
    int32_t display_text(int32_t x, int32_t y, const char* s, size_t len, uint16_t fg, uint16_t bg) override {
        return display_ok_ ? display_.text(x, y, s, len, fg, bg) : HAL_ERR_NODEV;
    }
    int32_t display_rect(int32_t x, int32_t y, int32_t w, int32_t h, uint16_t color) override {
        return display_ok_ ? display_.rect(x, y, w, h, color) : HAL_ERR_NODEV;
    }
    int32_t display_bar(int32_t x, int32_t y, int32_t w, int32_t h, uint32_t pct, uint16_t fg, uint16_t bg) override {
        return display_ok_ ? display_.bar(x, y, w, h, pct, fg, bg) : HAL_ERR_NODEV;
    }
    int32_t display_blit(int32_t x, int32_t y, int32_t w, int32_t h, const uint16_t* pixels) override {
        return display_ok_ ? display_.blit(x, y, w, h, pixels) : HAL_ERR_NODEV;
    }
    int32_t led_set(uint32_t index, uint32_t rgb) override { return led_ok_ ? led_.set(index, rgb) : HAL_ERR_NODEV; }

private:
    SpiSt7789Display display_{{
        .width = 172, .height = 320,
        .mosi = 6, .miso = 5, .sclk = 7, .cs = 14, .dc = 15, .rst = 21,
        .backlight = 22, .power_enable = -1,
        .gap_x = 34, .gap_y = 0,
        .swap_xy = false, .mirror_x = false, .mirror_y = false, .invert_color = true,
        .spi_host = 1,
    }};
    AddressableLed led_{8, 1};
    bool display_ok_{false};
    bool led_ok_{false};
};

#endif  // CONFIG_IDF_TARGET_ESP32C6

// ============================================================================
// ESP32-P4 boards
// ============================================================================
#if defined(CONFIG_IDF_TARGET_ESP32P4)

// Espressif ESP32-P4-Function-EV-Board: IP101GRI RMII EMAC (MDC 31, MDIO 52,
// RST 51, REF_CLK 50, TX_EN 49, TXD0 34, TXD1 35, CRS_DV 28, RXD0 29, RXD1 30)
// and ES8311 codec (I2C0 7/8 @ 0x18, I2S MCLK 13/BCLK 12/WS 10/DOUT 9/DIN 11, PA 53).
class Esp32P4FunctionEvBoard final : public Board {
public:
    const char* name() const override { return "esp32p4-function-ev"; }
    HardwareMaturity maturity() const override { return HardwareMaturity::Experimental; }

    bool init() override {
        audio_ok_ = audio_.init();
        return true;
    }

    void describe(BoardProfile& profile) const override {
        profile.name = name();
        profile.maturity = HardwareMaturity::Experimental;
        const uint64_t eth_pins = (1ULL << 28) | (1ULL << 29) | (1ULL << 30) | (1ULL << 31) |
                                  (1ULL << 34) | (1ULL << 35) | (1ULL << 49) | (1ULL << 50) |
                                  (1ULL << 51) | (1ULL << 52);
        const uint64_t audio_pins = (1ULL << 9) | (1ULL << 10) | (1ULL << 11) |
                                    (1ULL << 12) | (1ULL << 13) | (1ULL << 53);
        profile.reserved_gpio_mask = eth_pins | audio_pins;
        profile.i2c_bus_mask = 0x1;
        profile.i2c_pins[0] = {7, 8};
        profile.i2c_pins[1] = {};
        profile.i2c_reserved[0].set(0x18);  // ES8311
        profile.uart_port_mask = 0x2;
        profile.uart_pins[1] = {};  // default P4 UART1 {10,11} collides with ES8311 I2S WS/DIN
        profile.eth.phy = BoardProfile::EthPhyType::Ip101;
        profile.eth.mdc_gpio = 31;
        profile.eth.mdio_gpio = 52;
        profile.eth.phy_rst_gpio = 51;
        profile.eth.phy_addr = 1;
        profile.eth.rmii_clk_out = false;
        profile.eth.rmii_clk_gpio = 50;
        profile.eth.tx_en_gpio = 49;
        profile.eth.txd0_gpio = 34;
        profile.eth.txd1_gpio = 35;
        profile.eth.crs_dv_gpio = 28;
        profile.eth.rxd0_gpio = 29;
        profile.eth.rxd1_gpio = 30;
        profile.onboard_devices = audio_ok_ ? (KUBE32_CAP_SPEAKER | KUBE32_CAP_MICROPHONE) : 0;
    }

    int32_t tone(uint32_t freq_hz, uint32_t duration_ms, uint32_t volume_pct) override {
        return audio_ok_ ? audio_.tone(freq_hz, duration_ms, volume_pct) : HAL_ERR_NODEV;
    }
    int32_t audio_play(const int16_t* samples, uint32_t count, uint32_t sample_rate, uint32_t volume_pct) override {
        return audio_ok_ ? audio_.play(samples, count, sample_rate, volume_pct) : HAL_ERR_NODEV;
    }
    int32_t mic_read(int16_t* out, uint32_t max_samples, uint32_t timeout_ms) override {
        return audio_ok_ ? audio_.mic_read(out, max_samples, timeout_ms) : HAL_ERR_NODEV;
    }
    void mic_set_gain(uint32_t gain) override { audio_.mic_set_gain(gain); }

private:
    Es8311Audio audio_{{7, 8, 0x18, 13, 12, 10, 9, 11, 53}};
    bool audio_ok_{false};
};

// Generic ESP32-P4 board with IP101GRI RMII EMAC defaults so bare P4 / esp-emu
// nodes bring up native Ethernet without requiring NVS board configuration.
class Esp32P4GenericEthBoard final : public Board {
public:
    const char* name() const override { return "generic"; }
    HardwareMaturity maturity() const override { return KUBE32_CHIP_MATURITY; }
    bool init() override { return true; }

    void describe(BoardProfile& profile) const override {
        profile.name = name();
        profile.maturity = KUBE32_CHIP_MATURITY;
        const uint64_t eth_pins = (1ULL << 28) | (1ULL << 29) | (1ULL << 30) | (1ULL << 31) |
                                  (1ULL << 34) | (1ULL << 35) | (1ULL << 49) | (1ULL << 50) |
                                  (1ULL << 51) | (1ULL << 52);
        profile.reserved_gpio_mask = eth_pins;
        profile.eth.phy = BoardProfile::EthPhyType::Ip101;
        profile.eth.mdc_gpio = 31;
        profile.eth.mdio_gpio = 52;
        profile.eth.phy_rst_gpio = 51;
        profile.eth.phy_addr = 1;
        profile.eth.rmii_clk_out = false;
        profile.eth.rmii_clk_gpio = 50;
        profile.eth.tx_en_gpio = 49;
        profile.eth.txd0_gpio = 34;
        profile.eth.txd1_gpio = 35;
        profile.eth.crs_dv_gpio = 28;
        profile.eth.rxd0_gpio = 29;
        profile.eth.rxd1_gpio = 30;
    }
};

#endif  // CONFIG_IDF_TARGET_ESP32P4

// ============================================================================
// ESP32-S31 boards
// ============================================================================
#if defined(CONFIG_IDF_TARGET_ESP32S31)

// The Espressif ESP32-S31-Function-CoreBoard-1 — Verified on physical hardware.
class S31CoreBoard final : public Board {
public:
    const char* name() const override { return "s31-coreboard"; }
    HardwareMaturity maturity() const override { return HardwareMaturity::Verified; }

    bool init() override {
        audio_ok_ = audio_.init();
        led_ok_ = led_.init();
        return true;
    }

    void describe(BoardProfile& profile) const override {
        constexpr uint64_t header = 0xFULL | (0x3FULL << 20) | (0x3FULL << 35) | (0xFFULL << 42) | (1ULL << 61);
        profile.name = name();
        profile.maturity = HardwareMaturity::Verified;
        profile.reserved_gpio_mask = KUBE32_CHIP_GPIO_MASK & ~header;
        profile.i2c_bus_mask = 0x3;
        profile.i2c_pins[0] = {2, 3};     // J2 pins 7 and 10
        profile.i2c_pins[1] = {};
        profile.uart_port_mask = 0x6;
        profile.uart_pins[1] = {38, 39};  // J2 pins 22 and 21
        profile.uart_pins[2] = {};
        profile.rmt_tx_board_channels = led_ok_ ? 1 : 0;
        profile.onboard_devices = (audio_ok_ ? KUBE32_CAP_SPEAKER | KUBE32_CAP_MICROPHONE : 0) | (led_ok_ ? KUBE32_CAP_LED : 0);
    }

    int32_t tone(uint32_t freq_hz, uint32_t duration_ms, uint32_t volume_pct) override {
        return audio_ok_ ? audio_.tone(freq_hz, duration_ms, volume_pct) : HAL_ERR_NODEV;
    }
    int32_t audio_play(const int16_t* samples, uint32_t count, uint32_t sample_rate, uint32_t volume_pct) override {
        return audio_ok_ ? audio_.play(samples, count, sample_rate, volume_pct) : HAL_ERR_NODEV;
    }
    int32_t mic_read(int16_t* out, uint32_t max_samples, uint32_t timeout_ms) override {
        return audio_ok_ ? audio_.mic_read(out, max_samples, timeout_ms) : HAL_ERR_NODEV;
    }
    void mic_set_gain(uint32_t gain) override { audio_.mic_set_gain(gain); }
    int32_t led_set(uint32_t index, uint32_t rgb) override { return led_ok_ ? led_.set(index, rgb) : HAL_ERR_NODEV; }

private:
    Es8311Audio audio_{{51, 50, 0x18, 52, 53, 55, 56, 54, 57}};
    AddressableLed led_{60, 1};
    bool audio_ok_{false};
    bool led_ok_{false};
};

#endif  // CONFIG_IDF_TARGET_ESP32S31

}  // namespace

#if defined(CONFIG_IDF_TARGET_ESP32S31)
Board* kit_board();
Board* kit_board_detect();
#endif

std::vector<std::string_view> boards_for_target() {
#if defined(CONFIG_IDF_TARGET_ESP32S3)
    return {"generic", "cardputer", "atoms3-lite", "atoms3r-cam", "esp32s3-devkitc",
            "xiao-esp32s3", "feather-s3-tft", "esp32-s3-box-3"};
#elif defined(CONFIG_IDF_TARGET_ESP32)
    return {"generic", "esp32-devkitc", "wt32-eth01", "olimex-esp32-poe", "m5stickc-plus2"};
#elif defined(CONFIG_IDF_TARGET_ESP32S2)
    return {"generic", "esp32s2-devkitm", "feather-s2"};
#elif defined(CONFIG_IDF_TARGET_ESP32C3)
    return {"generic", "esp32c3-devkitm", "xiao-esp32c3"};
#elif defined(CONFIG_IDF_TARGET_ESP32C5)
    return {"generic", "esp32c5-devkitc"};
#elif defined(CONFIG_IDF_TARGET_ESP32C6)
    return {"generic", "esp32c6-devkitc", "xiao-esp32c6", "waveshare-c6-lcd-1.47"};
#elif defined(CONFIG_IDF_TARGET_ESP32C61)
    return {"generic", "esp32c61-devkitc"};
#elif defined(CONFIG_IDF_TARGET_ESP32H2)
    return {"generic"};
#elif defined(CONFIG_IDF_TARGET_ESP32P4)
    return {"generic", "esp32p4-function-ev"};
#elif defined(CONFIG_IDF_TARGET_ESP32S31)
    return {"generic", "esp-mosaico", "s31-coreboard"};
#else
    return {"generic"};
#endif
}

Board* board_for(std::string_view name) {
#if defined(CONFIG_IDF_TARGET_ESP32S3)
    static CardputerBoard cardputer;
    static AtomS3LiteBoard atoms3_lite;
    static AtomS3RCamBoard atoms3r_cam;
    static Ws2812DevkitBoard s3_devkitc("esp32s3-devkitc", 38, HardwareMaturity::Experimental);
    static SimpleDevkitBoard xiao_s3(
        "xiao-esp32s3", HardwareMaturity::Experimental,
        (1ULL << 1) | (1ULL << 2) | (1ULL << 3) | (1ULL << 4) | (1ULL << 5) | (1ULL << 6) |
        (1ULL << 7) | (1ULL << 8) | (1ULL << 9),
        {5, 6}, {}, 21);
    static FeatherS3TftBoard feather_s3_tft;
    static Esp32S3Box3Board s3_box_3;
    if (name == "cardputer" || name == "display") return &cardputer;
    if (name == "atoms3-lite") return &atoms3_lite;
    if (name == "atoms3r-cam") return &atoms3r_cam;
    if (name == "esp32s3-devkitc") return &s3_devkitc;
    if (name == "xiao-esp32s3") return &xiao_s3;
    if (name == "feather-s3-tft") return &feather_s3_tft;
    if (name == "esp32-s3-box-3") return &s3_box_3;
#elif defined(CONFIG_IDF_TARGET_ESP32)
    static SimpleDevkitBoard esp32_devkitc("esp32-devkitc", HardwareMaturity::Experimental);
    // WT32-ETH01: LAN8720A addr 1, MDC 23, MDIO 18, PHY PWR 16, RMII EXT_IN GPIO 0
    static Esp32EthBoard wt32_eth01(
        "wt32-eth01",
        BoardProfile::EthConfig{
            .phy = BoardProfile::EthPhyType::Lan87xx,
            .mdc_gpio = 23, .mdio_gpio = 18, .phy_rst_gpio = -1, .phy_power_gpio = 16,
            .phy_addr = 1, .rmii_clk_out = false, .rmii_clk_gpio = 0,
        },
        (1ULL << 0) | (1ULL << 16) | (1ULL << 18) | (1ULL << 19) | (1ULL << 21) |
        (1ULL << 22) | (1ULL << 23) | (1ULL << 25) | (1ULL << 26) | (1ULL << 27),
        {32, 33});
    // Olimex ESP32-POE: LAN8720A addr 0, MDC 23, MDIO 18, PHY PWR 12, RMII OUT GPIO 17
    static Esp32EthBoard olimex_poe(
        "olimex-esp32-poe",
        BoardProfile::EthConfig{
            .phy = BoardProfile::EthPhyType::Lan87xx,
            .mdc_gpio = 23, .mdio_gpio = 18, .phy_rst_gpio = -1, .phy_power_gpio = 12,
            .phy_addr = 0, .rmii_clk_out = true, .rmii_clk_gpio = 17,
        },
        (1ULL << 12) | (1ULL << 17) | (1ULL << 18) | (1ULL << 19) | (1ULL << 21) |
        (1ULL << 22) | (1ULL << 23) | (1ULL << 25) | (1ULL << 26) | (1ULL << 27),
        {13, 16});
    static M5StickCPlus2Board m5stickc_plus2;
    if (name == "esp32-devkitc") return &esp32_devkitc;
    if (name == "wt32-eth01") return &wt32_eth01;
    if (name == "olimex-esp32-poe") return &olimex_poe;
    if (name == "m5stickc-plus2") return &m5stickc_plus2;
#elif defined(CONFIG_IDF_TARGET_ESP32S2)
    static Ws2812DevkitBoard s2_devkitm("esp32s2-devkitm", 18, HardwareMaturity::Experimental);
    static FeatherS2Board feather_s2;
    if (name == "esp32s2-devkitm") return &s2_devkitm;
    if (name == "feather-s2") return &feather_s2;
#elif defined(CONFIG_IDF_TARGET_ESP32C3)
    static Ws2812DevkitBoard c3_devkitm("esp32c3-devkitm", 2, HardwareMaturity::Experimental);
    // Seeed XIAO ESP32C3: D0-D10 -> GPIO 2,3,4,5,6,7,21,20,8,9,10; I2C 6/7 (D6/D7 are UART0 console)
    static SimpleDevkitBoard xiao_c3(
        "xiao-esp32c3", HardwareMaturity::Experimental,
        (1ULL << 2) | (1ULL << 3) | (1ULL << 4) | (1ULL << 5) | (1ULL << 6) |
        (1ULL << 7) | (1ULL << 8) | (1ULL << 9) | (1ULL << 10),
        {6, 7}, {});
    if (name == "esp32c3-devkitm") return &c3_devkitm;
    if (name == "xiao-esp32c3") return &xiao_c3;
#elif defined(CONFIG_IDF_TARGET_ESP32C5)
    static Ws2812DevkitBoard c5_devkitc("esp32c5-devkitc", 27, HardwareMaturity::Experimental);
    if (name == "esp32c5-devkitc") return &c5_devkitc;
#elif defined(CONFIG_IDF_TARGET_ESP32C6)
    static Ws2812DevkitBoard c6_devkitc("esp32c6-devkitc", 8, HardwareMaturity::Experimental);
    // Seeed XIAO ESP32C6: I2C 22/23, LED 15 (GPIO 16/17 are UART0 console)
    static SimpleDevkitBoard xiao_c6(
        "xiao-esp32c6", HardwareMaturity::Experimental,
        (1ULL << 0) | (1ULL << 1) | (1ULL << 2) |
        (1ULL << 18) | (1ULL << 19) | (1ULL << 20) | (1ULL << 21) | (1ULL << 22) | (1ULL << 23),
        {22, 23}, {}, 15);
    static WaveshareC6LcdBoard waveshare_c6_lcd;
    if (name == "esp32c6-devkitc") return &c6_devkitc;
    if (name == "xiao-esp32c6") return &xiao_c6;
    if (name == "waveshare-c6-lcd-1.47") return &waveshare_c6_lcd;
#elif defined(CONFIG_IDF_TARGET_ESP32C61)
    static SimpleDevkitBoard c61_devkitc("esp32c61-devkitc", HardwareMaturity::Experimental);
    if (name == "esp32c61-devkitc") return &c61_devkitc;
#elif defined(CONFIG_IDF_TARGET_ESP32P4)
    static Esp32P4GenericEthBoard p4_generic;
    static Esp32P4FunctionEvBoard p4_ev;
    if (name == "generic") return &p4_generic;
    if (name == "esp32p4-function-ev") return &p4_ev;
#elif defined(CONFIG_IDF_TARGET_ESP32S31)
    if (name == "esp-mosaico" || name == "kit") return kit_board();
    static S31CoreBoard s31_coreboard;
    if (name == "s31-coreboard") return &s31_coreboard;
#endif
    (void)name;
    return nullptr;
}

Board* default_board() {
#if defined(CONFIG_IDF_TARGET_ESP32S31)
    return kit_board_detect();
#elif defined(CONFIG_IDF_TARGET_ESP32S3) && defined(CONFIG_KUBE32_BOARD_ATOMS3R_CAM)
    return board_for("atoms3r-cam");
#elif defined(CONFIG_IDF_TARGET_ESP32P4)
    return board_for("generic");
#else
    return nullptr;
#endif
}

}  // namespace kube32::hal

#endif  // KUBE32_TARGET_ESP32
