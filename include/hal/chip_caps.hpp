#pragma once

// What the chip offers pods, from ESP-IDF's capability headers. The simulator
// models an ESP32-S3.

#include <cstdint>
#include <string>

#if defined(ESP_PLATFORM)
#include "esp_bit_defs.h"
#include "sdkconfig.h"
#include "soc/soc_caps.h"
#if SOC_RMT_SUPPORTED && !defined(SOC_RMT_TX_CANDIDATES_PER_GROUP) && __has_include("hal/rmt_ll.h")
#include "hal/rmt_ll.h"
#endif
#endif

namespace kube32::hal {

// Hardware verification status of a chip target or board profile.
// Effective node maturity is max(chip_maturity, board_maturity).
enum class HardwareMaturity : uint8_t {
    Verified = 0,      // tested on physical hardware
    Emulated = 1,      // boots & passes smoke tests in emulator, unverified on physical silicon
    Experimental = 2,  // compile-tested / schematic-only, unverified on physical hardware
};

constexpr const char* hardware_maturity_str(HardwareMaturity m) {
    switch (m) {
        case HardwareMaturity::Verified: return "verified";
        case HardwareMaturity::Emulated: return "emulated";
        case HardwareMaturity::Experimental: return "experimental";
    }
    return "experimental";
}

constexpr HardwareMaturity effective_maturity(HardwareMaturity a, HardwareMaturity b) {
    return static_cast<uint8_t>(a) >= static_cast<uint8_t>(b) ? a : b;
}

#if !defined(ESP_PLATFORM) || defined(CONFIG_IDF_TARGET_ESP32S3) || defined(CONFIG_IDF_TARGET_ESP32S31)
constexpr HardwareMaturity KUBE32_CHIP_MATURITY = HardwareMaturity::Verified;
#elif defined(CONFIG_IDF_TARGET_ESP32) || defined(CONFIG_IDF_TARGET_ESP32C3) || \
      defined(CONFIG_IDF_TARGET_ESP32C5) || defined(CONFIG_IDF_TARGET_ESP32C6) || \
      defined(CONFIG_IDF_TARGET_ESP32C61) || defined(CONFIG_IDF_TARGET_ESP32P4) || \
      defined(CONFIG_IDF_TARGET_ESP32H2)
constexpr HardwareMaturity KUBE32_CHIP_MATURITY = HardwareMaturity::Emulated;
#else
// ESP32-S2 (no offline emulator) and any future/unknown target
constexpr HardwareMaturity KUBE32_CHIP_MATURITY = HardwareMaturity::Experimental;
#endif

#if defined(ESP_PLATFORM)
// The chip's pads
constexpr uint64_t KUBE32_CHIP_GPIO_MASK = SOC_GPIO_VALID_GPIO_MASK;
constexpr uint64_t KUBE32_CHIP_INPUT_ONLY_MASK =
    static_cast<uint64_t>(SOC_GPIO_VALID_GPIO_MASK) & ~static_cast<uint64_t>(SOC_GPIO_VALID_OUTPUT_GPIO_MASK);
constexpr uint32_t KUBE32_ADC1_CHANNELS = SOC_ADC_CHANNEL_NUM(0);
// The HP I2C controllers pods may claim, and UART1/UART2 (UART0 is the console)
constexpr uint8_t KUBE32_CHIP_I2C_MASK = SOC_HP_I2C_NUM >= 2 ? 0x3 : 0x1;
constexpr uint8_t KUBE32_CHIP_UART_MASK = SOC_UART_HP_NUM >= 3 ? 0x6 : 0x2;
#if SOC_RMT_SUPPORTED
#if defined(SOC_RMT_TX_CANDIDATES_PER_GROUP)
constexpr uint32_t KUBE32_CHIP_RMT_TX_CHANNELS = SOC_RMT_TX_CANDIDATES_PER_GROUP;
constexpr uint32_t KUBE32_CHIP_RMT_RX_CHANNELS = SOC_RMT_RX_CANDIDATES_PER_GROUP;
#elif defined(RMT_LL_TX_CANDIDATES_PER_INST)
constexpr uint32_t KUBE32_CHIP_RMT_TX_CHANNELS = RMT_LL_TX_CANDIDATES_PER_INST;
constexpr uint32_t KUBE32_CHIP_RMT_RX_CHANNELS = RMT_LL_RX_CANDIDATES_PER_INST;
#else
constexpr uint32_t KUBE32_CHIP_RMT_TX_CHANNELS = 4;
constexpr uint32_t KUBE32_CHIP_RMT_RX_CHANNELS = 4;
#endif
#else
constexpr uint32_t KUBE32_CHIP_RMT_TX_CHANNELS = 0;
constexpr uint32_t KUBE32_CHIP_RMT_RX_CHANNELS = 0;
#endif
#if SOC_TEMP_SENSOR_SUPPORTED
constexpr bool KUBE32_CHIP_HAS_TEMP_SENSOR = true;
#else
constexpr bool KUBE32_CHIP_HAS_TEMP_SENSOR = false;
#endif
#else
// ESP32-S3 pads: GPIO 0-21 and 26-48 (the chip has no GPIO 22-25).
constexpr uint64_t KUBE32_CHIP_GPIO_MASK = ((1ULL << 22) - 1) | (((1ULL << 49) - 1) & ~((1ULL << 26) - 1));
constexpr uint64_t KUBE32_CHIP_INPUT_ONLY_MASK = 0;
constexpr uint32_t KUBE32_ADC1_CHANNELS = 10;
constexpr uint8_t KUBE32_CHIP_I2C_MASK = 0x3;
constexpr uint8_t KUBE32_CHIP_UART_MASK = 0x6;
constexpr uint32_t KUBE32_CHIP_RMT_TX_CHANNELS = 4;
constexpr uint32_t KUBE32_CHIP_RMT_RX_CHANNELS = 4;
constexpr bool KUBE32_CHIP_HAS_TEMP_SENSOR = true;
#endif

// Reserved pins no pod claims: boot strapping, native USB, SPI flash and
// in-package PSRAM, UART0 console, and chip input-only pads.
// KUBE32_INPUT_GPIO_MASK: reserved pins a pod may still claim as an input
// (esp32.io/gpio-input-<n>); reading a strapping or input-only pin never
// drives it or disturbs boot strapping.
#if !defined(ESP_PLATFORM) || defined(CONFIG_IDF_TARGET_ESP32S3)
// Strapping 0, native USB 19-20, SPI flash and quad PSRAM 26-32, UART0 43-44.
// GPIO 0 is the boot button of most boards.
constexpr uint64_t KUBE32_RESERVED_GPIO_MASK =
    (1ULL << 0) | (0x7FULL << 26) | (1ULL << 43) | (1ULL << 44) | (1ULL << 19) | (1ULL << 20);
constexpr uint64_t KUBE32_INPUT_GPIO_MASK = 1ULL << 0;
constexpr int8_t KUBE32_DEFAULT_I2C0_SDA = 8;
constexpr int8_t KUBE32_DEFAULT_I2C0_SCL = 9;
constexpr int8_t KUBE32_DEFAULT_UART1_TX = 17;
constexpr int8_t KUBE32_DEFAULT_UART1_RX = 18;
#elif defined(CONFIG_IDF_TARGET_ESP32)
// Classic ESP32: UART0 1/3, strapping 0/2/5/12/15, SPI flash 6-11,
// input-only pads 34-39 (also in KUBE32_CHIP_INPUT_ONLY_MASK).
// On PSRAM boards (WROVER), GPIO 16-17 are reserved for PSRAM clock/CS.
#if defined(CONFIG_SPIRAM)
constexpr uint64_t KUBE32_ESP32_PSRAM_MASK = (1ULL << 16) | (1ULL << 17);
#else
constexpr uint64_t KUBE32_ESP32_PSRAM_MASK = 0;
#endif
constexpr uint64_t KUBE32_RESERVED_GPIO_MASK =
    (1ULL << 0) | (1ULL << 1) | (1ULL << 2) | (1ULL << 3) | (1ULL << 5) |
    (0x3FULL << 6) | (1ULL << 12) | (1ULL << 15) | KUBE32_ESP32_PSRAM_MASK |
    KUBE32_CHIP_INPUT_ONLY_MASK;
constexpr uint64_t KUBE32_INPUT_GPIO_MASK = (1ULL << 0) | KUBE32_CHIP_INPUT_ONLY_MASK;
constexpr int8_t KUBE32_DEFAULT_I2C0_SDA = 21;
constexpr int8_t KUBE32_DEFAULT_I2C0_SCL = 22;
constexpr int8_t KUBE32_DEFAULT_UART1_TX = 25;
constexpr int8_t KUBE32_DEFAULT_UART1_RX = 26;
#elif defined(CONFIG_IDF_TARGET_ESP32S2)
// ESP32-S2: strapping 0/45/46, native USB OTG 19-20, SPI flash/PSRAM 26-32,
// UART0 43-44, input-only GPIO 46 (KUBE32_CHIP_INPUT_ONLY_MASK).
constexpr uint64_t KUBE32_RESERVED_GPIO_MASK =
    (1ULL << 0) | (0x3ULL << 19) | (0x7FULL << 26) | (0x3ULL << 43) |
    (1ULL << 45) | (1ULL << 46) | KUBE32_CHIP_INPUT_ONLY_MASK;
constexpr uint64_t KUBE32_INPUT_GPIO_MASK = (1ULL << 0) | KUBE32_CHIP_INPUT_ONLY_MASK;
constexpr int8_t KUBE32_DEFAULT_I2C0_SDA = 8;
constexpr int8_t KUBE32_DEFAULT_I2C0_SCL = 9;
constexpr int8_t KUBE32_DEFAULT_UART1_TX = 17;
constexpr int8_t KUBE32_DEFAULT_UART1_RX = 18;
#elif defined(CONFIG_IDF_TARGET_ESP32C3)
// Strapping 2, 8, 9, SPI flash 11-17, native USB 18-19, UART0 20-21.
// GPIO 9 is the boot button of most boards.
constexpr uint64_t KUBE32_RESERVED_GPIO_MASK =
    (1ULL << 2) | (1ULL << 8) | (1ULL << 9) | (0x7FULL << 11) | (0x3ULL << 18) | (0x3ULL << 20);
constexpr uint64_t KUBE32_INPUT_GPIO_MASK = 1ULL << 9;
constexpr int8_t KUBE32_DEFAULT_I2C0_SDA = 4;
constexpr int8_t KUBE32_DEFAULT_I2C0_SCL = 5;
constexpr int8_t KUBE32_DEFAULT_UART1_TX = 6;
constexpr int8_t KUBE32_DEFAULT_UART1_RX = 7;
#elif defined(CONFIG_IDF_TARGET_ESP32C5)
// ESP32-C5: strapping 2, 7, 27, 28 (boot), UART0 11-12, USB-Serial/JTAG 13-14,
// SPI flash & PSRAM 15-22.
constexpr uint64_t KUBE32_RESERVED_GPIO_MASK =
    (1ULL << 2) | (1ULL << 7) | (0x3ULL << 11) | (0x3ULL << 13) |
    (0xFFULL << 15) | (1ULL << 27) | (1ULL << 28);
constexpr uint64_t KUBE32_INPUT_GPIO_MASK = 1ULL << 28;
constexpr int8_t KUBE32_DEFAULT_I2C0_SDA = 4;
constexpr int8_t KUBE32_DEFAULT_I2C0_SCL = 5;
constexpr int8_t KUBE32_DEFAULT_UART1_TX = 8;
constexpr int8_t KUBE32_DEFAULT_UART1_RX = 9;
#elif defined(CONFIG_IDF_TARGET_ESP32C6)
// ESP32-C6: strapping 4, 5, 8, 9 (boot), 15; USB-Serial/JTAG 12-13;
// UART0 16-17; SPI flash 24-30.
constexpr uint64_t KUBE32_RESERVED_GPIO_MASK =
    (1ULL << 4) | (1ULL << 5) | (1ULL << 8) | (1ULL << 9) |
    (0x3ULL << 12) | (1ULL << 15) | (0x3ULL << 16) | (0x7FULL << 24);
constexpr uint64_t KUBE32_INPUT_GPIO_MASK = 1ULL << 9;
constexpr int8_t KUBE32_DEFAULT_I2C0_SDA = 6;
constexpr int8_t KUBE32_DEFAULT_I2C0_SCL = 7;
constexpr int8_t KUBE32_DEFAULT_UART1_TX = 10;
constexpr int8_t KUBE32_DEFAULT_UART1_RX = 11;
#elif defined(CONFIG_IDF_TARGET_ESP32C61)
// ESP32-C61: strapping 7, 8, 9 (boot); UART0 10-11; USB-Serial/JTAG 12-13;
// SPI flash & PSRAM 14-21.
constexpr uint64_t KUBE32_RESERVED_GPIO_MASK =
    (1ULL << 7) | (1ULL << 8) | (1ULL << 9) | (0x3ULL << 10) |
    (0x3ULL << 12) | (0xFFULL << 14);
constexpr uint64_t KUBE32_INPUT_GPIO_MASK = 1ULL << 9;
constexpr int8_t KUBE32_DEFAULT_I2C0_SDA = 4;
constexpr int8_t KUBE32_DEFAULT_I2C0_SCL = 5;
constexpr int8_t KUBE32_DEFAULT_UART1_TX = 2;
constexpr int8_t KUBE32_DEFAULT_UART1_RX = 3;
#elif defined(CONFIG_IDF_TARGET_ESP32H2)
// ESP32-H2: strapping 2, 8, 9 (boot), 25; SPI flash 15-21; UART0 23-24;
// USB-Serial/JTAG 26-27.
constexpr uint64_t KUBE32_RESERVED_GPIO_MASK =
    (1ULL << 2) | (1ULL << 8) | (1ULL << 9) | (0x7FULL << 15) |
    (0x3ULL << 23) | (1ULL << 25) | (0x3ULL << 26);
constexpr uint64_t KUBE32_INPUT_GPIO_MASK = 1ULL << 9;
constexpr int8_t KUBE32_DEFAULT_I2C0_SDA = 4;
constexpr int8_t KUBE32_DEFAULT_I2C0_SCL = 5;
constexpr int8_t KUBE32_DEFAULT_UART1_TX = 10;
constexpr int8_t KUBE32_DEFAULT_UART1_RX = 11;
#elif defined(CONFIG_IDF_TARGET_ESP32P4)
// Strapping and UART0 34-38, native USB 24-25. GPIO 35 is the boot button of most boards.
constexpr uint64_t KUBE32_RESERVED_GPIO_MASK = (0x1FULL << 34) | (0x3ULL << 24);
constexpr uint64_t KUBE32_INPUT_GPIO_MASK = 1ULL << 35;
constexpr int8_t KUBE32_DEFAULT_I2C0_SDA = 7;
constexpr int8_t KUBE32_DEFAULT_I2C0_SCL = 8;
constexpr int8_t KUBE32_DEFAULT_UART1_TX = 10;
constexpr int8_t KUBE32_DEFAULT_UART1_RX = 11;
#elif defined(CONFIG_IDF_TARGET_ESP32S31)
// SPI flash 26-28 and 30-32 (the chip has no GPIO 29; its PSRAM has pins of
// its own), native USB 33-34, strapping 36 (flash voltage), 37 (JTAG
// source), 60 and 61 (boot mode), UART0 58-59. GPIO 61 is the boot button of
// most boards.
constexpr uint64_t KUBE32_RESERVED_GPIO_MASK = (0x7ULL << 26) | (0x7ULL << 30) | (0x3ULL << 33) | (0x3ULL << 36) |
                                               (0x3ULL << 58) | (0x3ULL << 60);
constexpr uint64_t KUBE32_INPUT_GPIO_MASK = 1ULL << 61;
constexpr int8_t KUBE32_DEFAULT_I2C0_SDA = 2;
constexpr int8_t KUBE32_DEFAULT_I2C0_SCL = 3;
constexpr int8_t KUBE32_DEFAULT_UART1_TX = 38;
constexpr int8_t KUBE32_DEFAULT_UART1_RX = 39;
#else
// Unknown chip target: conservatively reserve all pads until explicit masks are defined.
constexpr uint64_t KUBE32_RESERVED_GPIO_MASK = KUBE32_CHIP_GPIO_MASK;
constexpr uint64_t KUBE32_INPUT_GPIO_MASK = 0;
constexpr int8_t KUBE32_DEFAULT_I2C0_SDA = -1;
constexpr int8_t KUBE32_DEFAULT_I2C0_SCL = -1;
constexpr int8_t KUBE32_DEFAULT_UART1_TX = -1;
constexpr int8_t KUBE32_DEFAULT_UART1_RX = -1;
#endif

constexpr uint64_t KUBE32_SAFE_GPIO_MASK = KUBE32_CHIP_GPIO_MASK & ~KUBE32_RESERVED_GPIO_MASK;

// The GPIO ADC1 channel `ch` samples, -1 when the channel has none
int adc1_channel_gpio(uint32_t ch);

// The chip's name for a person: "ESP32-S3" (the simulator's chip) for target
// esp32s3, from CONFIG_IDF_TARGET on the board
std::string chip_display_name();

}  // namespace kube32::hal
