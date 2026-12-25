#pragma once

#include "hal/capability_firewall.hpp"
#include "hal/hal_types.hpp"
#include <atomic>
#include <cstdint>
#include <cstddef>
#include <string>

// Forward declarations for Wasm3 internal types
typedef struct M3Runtime*  IM3Runtime;
typedef struct M3Module*   IM3Module;

namespace kube32::runtime {

struct CallContext;

// Per-container context attached to M3Runtime::userdata for O(1) lock-free
// host-call dispatch (pod_id, active request CallContext, last HTTP status,
// restored clock offset, and cached CapabilityFirewall record handle).
struct HostRuntimeContext {
    std::string pod_id;
    CallContext* active_ctx{nullptr};
    int32_t last_http_status{0};
    std::atomic<int64_t> clock_offset_ms{0};
    hal::CapabilityFirewall::FastPodHandle fw_handle;

    void reset_transient() {
        active_ctx = nullptr;
        last_http_status = 0;
        clock_offset_ms.store(0, std::memory_order_relaxed);
        fw_handle = {};
    }
};

// Registers all standard Kube32 ESP32 host function imports into a Wasm3 module
// Module import namespace: "env"
bool link_host_functions(IM3Module module, const std::string& pod_id);
// Releases any fallback registry entries recorded for an external runtime/module.
void unlink_host_functions(IM3Runtime runtime, IM3Module module = nullptr);

// ABI-Stable C Host Function Declarations
extern "C" {
    int32_t esp32_gpio_set_mode(uint32_t pin, uint32_t mode);
    int32_t esp32_gpio_write(uint32_t pin, uint32_t value);
    int32_t esp32_gpio_read(uint32_t pin);
    int32_t esp32_adc_read(uint32_t channel);
    int32_t esp32_i2c_write(uint32_t bus, uint8_t addr, const uint8_t* data, uint32_t len);
    int32_t esp32_i2c_read(uint32_t bus, uint8_t addr, uint8_t* buf, uint32_t len);
    int32_t esp32_uart_write(uint32_t port, const uint8_t* data, uint32_t len);
    int32_t esp32_uart_read(uint32_t port, uint8_t* buf, uint32_t max_len);
    int64_t esp32_get_time_us();
    void    esp32_delay_ms(uint32_t ms);
}

} // namespace kube32::runtime
