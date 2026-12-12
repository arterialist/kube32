#pragma once

#include <array>
#include <cstdint>
#include <map>
#include <string>
#include <string_view>

namespace kube32::models {

struct JsonValue;

enum class PeripheralKind : uint8_t { Other, Invalid, Gpio, Input, Adc, I2c, Uart, RmtTx, RmtRx };

struct PeripheralKey {
    PeripheralKind kind{PeripheralKind::Other};
    int index{-1};  // negative for a request by count

    bool operator==(const PeripheralKey& other) const { return kind == other.kind && index == other.index; }
    bool channel() const { return kind == PeripheralKind::RmtTx || kind == PeripheralKind::RmtRx; }
};

PeripheralKey peripheral_key(std::string_view name);
// Grants still require an explicit request when a requests map exists.
const JsonValue* grant_list(const JsonValue& container);
std::string validate_peripherals(const JsonValue& resources);

// Bus and RMT routing annotations are interpreted by both the control
// plane and the board that installs the driver.
bool parse_settings(const std::string& spec, std::map<std::string, std::string>& out);
bool parse_setting_uint(const std::string& value, uint32_t& out);
bool parse_bus_spec(const std::string& spec, std::map<std::string, uint32_t>& out);

// A board reports its own wiring. In particular the control plane's GPIO
// restrictions and ADC channel map say nothing about a different chip.
inline constexpr char kFreePeripherals[] = "kube32.io/free-peripherals";

struct PeripheralInventory {
    uint64_t gpio{0};        // free for digital input and output
    uint64_t input{0};       // additional pins for digital input only
    uint64_t rmt_tx{0};      // additional pins for the RMT transmitter
    uint16_t adc{0};
    uint8_t i2c{0};          // free for a whole bus or the first shared device
    uint8_t shared{0};       // already shared, permits a different address
    uint8_t uart{0};

    // 0..63 are GPIOs. Fixed board drivers do not reserve a GPIO per Pod.
    static constexpr uint8_t kFixed = 0xff;
    static constexpr uint8_t kAbsent = 0xfe;
    static constexpr size_t kAdc = 0;    // 16 ADC1 channels
    static constexpr size_t kI2c = 16;   // SDA, SCL of I2C0 and I2C1
    static constexpr size_t kUart = 20;  // TX, RX of UART1 and UART2
    static constexpr size_t kRmt = 24;   // TX, RX
    std::array<uint8_t, 26> pins;
    PeripheralInventory() { pins.fill(kAbsent); }

    // 7 hexadecimal masks, 26 bytes of wiring in hexadecimal and a
    // format version. Written on the stack for the kubelet heartbeat.
    static constexpr size_t kEncodedBytes = 128;
    size_t encode(char (&out)[kEncodedBytes]) const;
    bool decode(std::string_view input);
};

} // namespace kube32::models
