#include "runtime/host_functions.hpp"
#include "runtime/container_lifecycle.hpp"
#include "runtime/app_pod.hpp"
#include "hal/capability_firewall.hpp"
#include "hal/mock_hal.hpp"
#include "osal/system.hpp"
#include "osal/thread.hpp"

#include "wasm3.h"
#include "m3_env.h"
#include "ipc/channel.hpp"

#include <mutex>
#include <map>
#include <cstdio>
#include <cstring>
#include <vector>

#include "hal/board.hpp"
#include "hal/chip_temp.hpp"
#include "hal/mosaico_modules.hpp"
#include "hal/pod_buses.hpp"
#include "hal/pod_rmt.hpp"
#include "runtime/pod_log.hpp"
#include "runtime/k32_app_abi.h"

#if defined(KUBE32_TARGET_ESP32)
#include "driver/gpio.h"
#include "esp_adc/adc_oneshot.h"
#include "soc/soc_caps.h"
#endif

namespace kube32::runtime {

static std::mutex s_pod_registry_mutex;
static std::map<const void*, std::string> s_module_to_pod;
static std::map<const void*, std::string> s_runtime_to_pod;
static std::atomic<size_t> s_fallback_registry_count{0};

static inline HostRuntimeContext* host_ctx_of(IM3Runtime runtime) {
    return runtime ? static_cast<HostRuntimeContext*>(runtime->userdata) : nullptr;
}

static_assert(K32_RMT_MAX_DURATIONS == hal::kRmtMaxDurations && K32_RMT_MAX_FRAME_US == hal::kRmtMaxFrameUs &&
                  K32_RMT_RX_QUEUE_FRAMES == hal::kRmtRxQueueFrames && K32_RMT_RX_QUEUE_DURATIONS == hal::kRmtRxQueueDurations,
              "k32_app_abi.h and hal/pod_rmt.hpp disagree on the RMT limits");

// The pod of a host call, by reference: O(1) lock-free through M3Runtime::userdata,
// falling back to s_runtime_to_pod only for externally created test runtimes.
static const std::string& get_pod_ref(IM3Runtime runtime) {
    if (HostRuntimeContext* hctx = host_ctx_of(runtime)) {
        return hctx->pod_id;
    }
    static const std::string kUnknown("default-pod");
    if (s_fallback_registry_count.load(std::memory_order_acquire) == 0) {
        return kUnknown;
    }
    std::lock_guard<std::mutex> lock(s_pod_registry_mutex);
    auto it = s_runtime_to_pod.find(runtime);
    return it != s_runtime_to_pod.end() ? it->second : kUnknown;
}

static inline bool check_host_perm(IM3Runtime runtime, const std::string& pod_id,
                                   hal::PeripheralType type, uint32_t pin_or_port, hal::AccessMode mode) {
    auto& fw = hal::CapabilityFirewall::instance();
    if (HostRuntimeContext* hctx = host_ctx_of(runtime)) {
        return fw.check_permission_fast(hctx->pod_id, hctx->fw_handle, type, pin_or_port, mode);
    }
    return fw.check_permission(pod_id, type, pin_or_port, mode);
}

static inline hal::I2cAccess check_host_i2c(IM3Runtime runtime, const std::string& pod_id,
                                            uint32_t bus, uint32_t addr, hal::AccessMode mode,
                                            models::I2cLocation& out_device) {
    auto& fw = hal::CapabilityFirewall::instance();
    if (HostRuntimeContext* hctx = host_ctx_of(runtime)) {
        return fw.check_i2c_fast(hctx->pod_id, hctx->fw_handle, bus, addr, mode, out_device);
    }
    return fw.check_i2c(pod_id, bus, addr, mode, out_device);
}

// -----------------------------------------------------------------------------
// Raw Wasm3 Host Callbacks
// -----------------------------------------------------------------------------

// esp32_gpio_set_mode: signature "i(ii)" -> returns int32_t, args: (pin, mode)
static const void* raw_esp32_gpio_set_mode(IM3Runtime runtime, IM3ImportContext _ctx, uint64_t* _sp, void* _mem) {
    (void)_ctx;
    (void)_mem;
    uint32_t pin  = static_cast<uint32_t>(_sp[1]);
    uint32_t mode = static_cast<uint32_t>(_sp[2]);
    const std::string& pod_id = get_pod_ref(runtime);

    // An input mode needs the pin's read grant (an input pin, esp32.io/gpio-input-N), output its write grant
    const bool input = mode == static_cast<uint32_t>(hal::PinMode::Input) || mode == static_cast<uint32_t>(hal::PinMode::InputPullup) ||
                       mode == static_cast<uint32_t>(hal::PinMode::InputPulldown);
    if (!check_host_perm(runtime, pod_id, hal::PeripheralType::GPIO, pin,
                         input ? hal::AccessMode::Read : hal::AccessMode::Config)) {
        *reinterpret_cast<int32_t*>(_sp) = hal::HAL_ERR_PERM;
        return m3Err_none;
    }

#if defined(KUBE32_TARGET_ESP32)
    gpio_config_t io_conf = {};
    io_conf.pin_bit_mask = (1ULL << pin);
    if (mode == static_cast<uint32_t>(hal::PinMode::Output)) {
        io_conf.mode = GPIO_MODE_OUTPUT;
    } else {
        io_conf.mode = GPIO_MODE_INPUT;
        if (mode == static_cast<uint32_t>(hal::PinMode::InputPullup)) io_conf.pull_up_en = GPIO_PULLUP_ENABLE;
        else if (mode == static_cast<uint32_t>(hal::PinMode::InputPulldown)) io_conf.pull_down_en = GPIO_PULLDOWN_ENABLE;
    }
    esp_err_t err = gpio_config(&io_conf);
    *reinterpret_cast<int32_t*>(_sp) = (err == ESP_OK) ? hal::HAL_OK : hal::HAL_ERR_IO;
#else
    int32_t res = hal::MockHal::instance().gpio_set_mode(pin, static_cast<hal::PinMode>(mode));
    *reinterpret_cast<int32_t*>(_sp) = res;
#endif

    return m3Err_none;
}

// esp32_gpio_write: signature "i(ii)" -> returns int32_t, args: (pin, value)
static const void* raw_esp32_gpio_write(IM3Runtime runtime, IM3ImportContext _ctx, uint64_t* _sp, void* _mem) {
    (void)_ctx;
    (void)_mem;
    uint32_t pin = static_cast<uint32_t>(_sp[1]);
    uint32_t val = static_cast<uint32_t>(_sp[2]);
    const std::string& pod_id = get_pod_ref(runtime);

    if (!check_host_perm(runtime, pod_id, hal::PeripheralType::GPIO, pin, hal::AccessMode::Write)) {
        *reinterpret_cast<int32_t*>(_sp) = hal::HAL_ERR_PERM;
        return m3Err_none;
    }

#if defined(KUBE32_TARGET_ESP32)
    esp_err_t err = gpio_set_level(static_cast<gpio_num_t>(pin), val ? 1 : 0);
    *reinterpret_cast<int32_t*>(_sp) = (err == ESP_OK) ? hal::HAL_OK : hal::HAL_ERR_IO;
#else
    int32_t res = hal::MockHal::instance().gpio_write(pin, val);
    *reinterpret_cast<int32_t*>(_sp) = res;
#endif

    return m3Err_none;
}

// esp32_gpio_read: signature "i(i)" -> returns int32_t, args: (pin)
static const void* raw_esp32_gpio_read(IM3Runtime runtime, IM3ImportContext _ctx, uint64_t* _sp, void* _mem) {
    (void)_ctx;
    (void)_mem;
    uint32_t pin = static_cast<uint32_t>(_sp[1]);
    const std::string& pod_id = get_pod_ref(runtime);

    if (!check_host_perm(runtime, pod_id, hal::PeripheralType::GPIO, pin, hal::AccessMode::Read)) {
        *reinterpret_cast<int32_t*>(_sp) = hal::HAL_ERR_PERM;
        return m3Err_none;
    }

#if defined(KUBE32_TARGET_ESP32)
    int level = gpio_get_level(static_cast<gpio_num_t>(pin));
    *reinterpret_cast<int32_t*>(_sp) = level;
#else
    int32_t res = hal::MockHal::instance().gpio_read(pin);
    *reinterpret_cast<int32_t*>(_sp) = res;
#endif

    return m3Err_none;
}

// esp32_adc_read: signature "i(i)" -> returns int32_t, args: (channel)
static const void* raw_esp32_adc_read(IM3Runtime runtime, IM3ImportContext _ctx, uint64_t* _sp, void* _mem) {
    (void)_ctx;
    (void)_mem;
    uint32_t channel = static_cast<uint32_t>(_sp[1]);
    const std::string& pod_id = get_pod_ref(runtime);

    if (!check_host_perm(runtime, pod_id, hal::PeripheralType::ADC1, channel, hal::AccessMode::Read)) {
        *reinterpret_cast<int32_t*>(_sp) = hal::HAL_ERR_PERM;
        return m3Err_none;
    }

#if defined(KUBE32_TARGET_ESP32)
    *reinterpret_cast<int32_t*>(_sp) = esp32_adc_read(channel);
#else
    int32_t res = hal::MockHal::instance().adc1_read(channel);
    *reinterpret_cast<int32_t*>(_sp) = res;
#endif

    return m3Err_none;
}

// esp32_chip_temp_read: signature "i(i)" -> returns int32_t, args: (out_offset)
// Stores the chip's temperature in milli-degrees Celsius (an int32 at
// out_offset) and returns 0, or a negative error.
static const void* raw_esp32_chip_temp_read(IM3Runtime runtime, IM3ImportContext _ctx, uint64_t* _sp, void* _mem) {
    (void)_ctx;
    uint32_t out_offset = static_cast<uint32_t>(_sp[1]);
    int32_t& ret = *reinterpret_cast<int32_t*>(_sp);
    const std::string& pod_id = get_pod_ref(runtime);

    if (!check_host_perm(runtime, pod_id, hal::PeripheralType::ChipTemp, 0, hal::AccessMode::Read)) {
        ret = hal::HAL_ERR_PERM;
        return m3Err_none;
    }
    if (static_cast<uint64_t>(out_offset) + sizeof(int32_t) > m3_GetMemorySizeAt(_mem)) {
        ret = hal::HAL_ERR_FAULT;
        return m3Err_none;
    }
    int32_t milli_c = 0;
    ret = hal::chip_temp_read(milli_c);
    if (ret == hal::HAL_OK) std::memcpy(static_cast<uint8_t*>(_mem) + out_offset, &milli_c, sizeof milli_c);
    return m3Err_none;
}

// esp32_i2c_write: signature "i(iiii)" -> returns int32_t, args: (bus, addr, data_offset, len)
// Bytes written, or a negative error. len 0 probes the address: 0 when a
// device acknowledges, -19 (ENODEV) when none does. A pod that claims the
// bus whole reaches every address; a device grant reaches its own address,
// through its multiplexer channel.
static const void* raw_esp32_i2c_write(IM3Runtime runtime, IM3ImportContext _ctx, uint64_t* _sp, void* _mem) {
    (void)_ctx;
    uint32_t bus         = static_cast<uint32_t>(_sp[1]);
    uint32_t addr        = static_cast<uint32_t>(_sp[2]);
    uint32_t data_offset = static_cast<uint32_t>(_sp[3]);
    uint32_t len         = static_cast<uint32_t>(_sp[4]);
    const std::string& pod_id = get_pod_ref(runtime);

    models::I2cLocation device;
    const hal::I2cAccess access = check_host_i2c(runtime, pod_id, bus, addr, hal::AccessMode::Write, device);
    if (access == hal::I2cAccess::Denied || access == hal::I2cAccess::Absent) {
        *reinterpret_cast<int32_t*>(_sp) = access == hal::I2cAccess::Denied ? hal::HAL_ERR_PERM : hal::HAL_ERR_NODEV;
        return m3Err_none;
    }

    size_t mem_size = m3_GetMemorySizeAt(_mem);
    if (static_cast<uint64_t>(data_offset) + len > mem_size) {
        *reinterpret_cast<int32_t*>(_sp) = hal::HAL_ERR_FAULT;
        return m3Err_none;
    }

    const uint8_t* host_data = static_cast<const uint8_t*>(_mem) + data_offset;
    *reinterpret_cast<int32_t*>(_sp) = addr > 0x7f ? hal::HAL_ERR_INVAL
                                     : access == hal::I2cAccess::Device ? hal::i2c_device_write(device, host_data, len)
                                                                        : hal::i2c_bus_write(bus, static_cast<uint8_t>(addr), host_data, len);
    return m3Err_none;
}

// esp32_i2c_read: signature "i(iiii)" -> returns int32_t, args: (bus, addr, buf_offset, len)
static const void* raw_esp32_i2c_read(IM3Runtime runtime, IM3ImportContext _ctx, uint64_t* _sp, void* _mem) {
    (void)_ctx;
    uint32_t bus        = static_cast<uint32_t>(_sp[1]);
    uint32_t addr       = static_cast<uint32_t>(_sp[2]);
    uint32_t buf_offset = static_cast<uint32_t>(_sp[3]);
    uint32_t len        = static_cast<uint32_t>(_sp[4]);
    const std::string& pod_id = get_pod_ref(runtime);

    models::I2cLocation device;
    const hal::I2cAccess access = check_host_i2c(runtime, pod_id, bus, addr, hal::AccessMode::Read, device);
    if (access == hal::I2cAccess::Denied || access == hal::I2cAccess::Absent) {
        *reinterpret_cast<int32_t*>(_sp) = access == hal::I2cAccess::Denied ? hal::HAL_ERR_PERM : hal::HAL_ERR_NODEV;
        return m3Err_none;
    }

    size_t mem_size = m3_GetMemorySizeAt(_mem);
    if (static_cast<uint64_t>(buf_offset) + len > mem_size) {
        *reinterpret_cast<int32_t*>(_sp) = hal::HAL_ERR_FAULT;
        return m3Err_none;
    }

    uint8_t* host_buf = static_cast<uint8_t*>(_mem) + buf_offset;
    *reinterpret_cast<int32_t*>(_sp) = addr > 0x7f ? hal::HAL_ERR_INVAL
                                     : access == hal::I2cAccess::Device ? hal::i2c_device_read(device, host_buf, len)
                                                                        : hal::i2c_bus_read(bus, static_cast<uint8_t>(addr), host_buf, len);
    return m3Err_none;
}

// esp32_uart_write: signature "i(iii)" -> returns int32_t, args: (port, data_offset, len)
static const void* raw_esp32_uart_write(IM3Runtime runtime, IM3ImportContext _ctx, uint64_t* _sp, void* _mem) {
    (void)_ctx;
    uint32_t port        = static_cast<uint32_t>(_sp[1]);
    uint32_t data_offset = static_cast<uint32_t>(_sp[2]);
    uint32_t len         = static_cast<uint32_t>(_sp[3]);
    const std::string& pod_id = get_pod_ref(runtime);

    if (!check_host_perm(runtime, pod_id, hal::PeripheralType::UART, port, hal::AccessMode::Write)) {
        *reinterpret_cast<int32_t*>(_sp) = hal::HAL_ERR_PERM;
        return m3Err_none;
    }

    size_t mem_size = m3_GetMemorySizeAt(_mem);
    if (static_cast<uint64_t>(data_offset) + len > mem_size) {
        *reinterpret_cast<int32_t*>(_sp) = hal::HAL_ERR_FAULT;
        return m3Err_none;
    }

    const uint8_t* host_data = static_cast<const uint8_t*>(_mem) + data_offset;
    *reinterpret_cast<int32_t*>(_sp) = hal::uart_port_write(port, host_data, len);
    return m3Err_none;
}

// esp32_uart_read: signature "i(iii)" -> returns int32_t, args: (port, buf_offset, max_len)
static const void* raw_esp32_uart_read(IM3Runtime runtime, IM3ImportContext _ctx, uint64_t* _sp, void* _mem) {
    (void)_ctx;
    uint32_t port       = static_cast<uint32_t>(_sp[1]);
    uint32_t buf_offset = static_cast<uint32_t>(_sp[2]);
    uint32_t max_len    = static_cast<uint32_t>(_sp[3]);
    const std::string& pod_id = get_pod_ref(runtime);

    if (!check_host_perm(runtime, pod_id, hal::PeripheralType::UART, port, hal::AccessMode::Read)) {
        *reinterpret_cast<int32_t*>(_sp) = hal::HAL_ERR_PERM;
        return m3Err_none;
    }

    size_t mem_size = m3_GetMemorySizeAt(_mem);
    if (static_cast<uint64_t>(buf_offset) + max_len > mem_size) {
        *reinterpret_cast<int32_t*>(_sp) = hal::HAL_ERR_FAULT;
        return m3Err_none;
    }

    uint8_t* host_buf = static_cast<uint8_t*>(_mem) + buf_offset;
    *reinterpret_cast<int32_t*>(_sp) = hal::uart_port_read(port, host_buf, max_len, 50);
    return m3Err_none;
}

// esp32_rmt_send: signature "i(ii)" -> returns int32_t, args: (durations_offset, count)
// Sends one IR frame on the pod's RMT TX channel: `count` uint16 durations
// in microseconds, mark first. Returns count once the frame is out, or a
// negative error.
static const void* raw_esp32_rmt_send(IM3Runtime runtime, IM3ImportContext _ctx, uint64_t* _sp, void* _mem) {
    (void)_ctx;
    uint32_t data_offset = static_cast<uint32_t>(_sp[1]);
    uint32_t count       = static_cast<uint32_t>(_sp[2]);
    const std::string& pod_id = get_pod_ref(runtime);
    int32_t& ret = *reinterpret_cast<int32_t*>(_sp);

    if (!check_host_perm(runtime, pod_id, hal::PeripheralType::RmtTx, 0, hal::AccessMode::Write)) {
        ret = hal::HAL_ERR_PERM;
        return m3Err_none;
    }
    if (count == 0 || count > hal::kRmtMaxDurations) {
        ret = hal::HAL_ERR_INVAL;
        return m3Err_none;
    }
    size_t mem_size = m3_GetMemorySizeAt(_mem);
    if (static_cast<uint64_t>(data_offset) + 2ULL * count > mem_size) {
        ret = hal::HAL_ERR_FAULT;
        return m3Err_none;
    }
    if (runtime_stop_requested(runtime)) return m3Err_trapInterrupted;   // being stopped: end here, no new frame
    ret = hal::rmt_send(pod_id, static_cast<const uint8_t*>(_mem) + data_offset, count);
    return m3Err_none;
}

// esp32_rmt_receive: signature "i(ii)" -> returns int32_t, args: (buf_offset, cap)
// The oldest frame the pod's RMT RX channel captured, without waiting: the
// number of uint16 durations copied, K32_ERR_AGAIN when none is queued,
// K32_ERR_TOOBIG when the frame has more than `cap` (the first `cap` are
// copied, the frame is gone). Frames the receiver dropped since the last
// call are reported in the pod's log.
static const void* raw_esp32_rmt_receive(IM3Runtime runtime, IM3ImportContext _ctx, uint64_t* _sp, void* _mem) {
    (void)_ctx;
    uint32_t buf_offset = static_cast<uint32_t>(_sp[1]);
    uint32_t cap        = static_cast<uint32_t>(_sp[2]);
    const std::string& pod_id = get_pod_ref(runtime);
    int32_t& ret = *reinterpret_cast<int32_t*>(_sp);

    if (!check_host_perm(runtime, pod_id, hal::PeripheralType::RmtRx, 0, hal::AccessMode::Read)) {
        ret = hal::HAL_ERR_PERM;
        return m3Err_none;
    }
    if (cap > hal::kRmtMaxDurations) cap = hal::kRmtMaxDurations;   // no frame is longer
    size_t mem_size = m3_GetMemorySizeAt(_mem);
    if (static_cast<uint64_t>(buf_offset) + 2ULL * cap > mem_size) {
        ret = hal::HAL_ERR_FAULT;
        return m3Err_none;
    }
    hal::RmtDrops drops;
    ret = hal::rmt_receive(pod_id, static_cast<uint8_t*>(_mem) + buf_offset, cap, &drops);
    if (drops.queue_full || drops.too_long) {
        char line[128];
        int n = snprintf(line, sizeof line, "[kube32] RMT receiver dropped");
        if (drops.queue_full) n += snprintf(line + n, sizeof line - n, " %u frame(s) on a full queue", (unsigned)drops.queue_full);
        if (drops.too_long) {
            n += snprintf(line + n, sizeof line - n, "%s %u frame(s) longer than %u durations", drops.queue_full ? "," : "", (unsigned)drops.too_long,
                          (unsigned)hal::kRmtMaxDurations);
        }
        printf("[POD %s] %s\n", pod_id.c_str(), line);
        PodLogStore::runtime().append(pod_id, std::string_view(line, static_cast<size_t>(n)));
    }
    return m3Err_none;
}

// esp32_get_time_us: signature "I()" -> returns int64_t
static const void* raw_esp32_get_time_us(IM3Runtime runtime, IM3ImportContext _ctx, uint64_t* _sp, void* _mem) {
    (void)_ctx;
    (void)_mem;
    int64_t time_us = static_cast<int64_t>(osal::Thread::get_time_us()) + pod_clock_offset_ms(runtime) * 1000;
    *reinterpret_cast<int64_t*>(_sp) = time_us;
    return m3Err_none;
}

// Waits are cut into slices. A container being stopped leaves the call
// within one slice with the same trap the stop raises in guest code, so its
// thread ends instead of waiting out the call.
static constexpr uint32_t kWaitSliceMs = 20;

// esp32_delay_ms: signature "v(i)" -> returns void, args: (ms)
static const void* raw_esp32_delay_ms(IM3Runtime runtime, IM3ImportContext _ctx, uint64_t* _sp, void* _mem) {
    (void)_ctx;
    (void)_mem;
    uint32_t ms = static_cast<uint32_t>(_sp[0]);
    while (ms > 0) {
        if (runtime_stop_requested(runtime)) return m3Err_trapInterrupted;
        uint32_t slice = ms < kWaitSliceMs ? ms : kWaitSliceMs;
        osal::Thread::sleep_ms(slice);
        ms -= slice;
    }
    osal::System::feed_watchdog();
    return m3Err_none;
}

// kube32_channel_open: signature "i(ii)" -> returns int32_t handle, args: (name_offset, flags)
static const void* raw_kube32_channel_open(IM3Runtime runtime, IM3ImportContext _ctx, uint64_t* _sp, void* _mem) {
    (void)_ctx;
    uint32_t name_offset = static_cast<uint32_t>(_sp[1]);
    uint32_t flags       = static_cast<uint32_t>(_sp[2]);
    const std::string& pod_id = get_pod_ref(runtime);

    // 1. Gatekeeper Capability Firewall Check
    if (!check_host_perm(runtime, pod_id, hal::PeripheralType::IPC, 0, hal::AccessMode::ReadWrite)) {
        *reinterpret_cast<int32_t*>(_sp) = hal::HAL_ERR_PERM; // -EPERM
        return m3Err_none;
    }

    // 2. Validate linear memory bounds for channel name string
    size_t mem_size = m3_GetMemorySizeAt(_mem);
    if (name_offset >= mem_size) {
        *reinterpret_cast<int32_t*>(_sp) = hal::HAL_ERR_FAULT; // -EFAULT
        return m3Err_none;
    }

    const char* str_start = static_cast<const char*>(_mem) + name_offset;
    size_t max_len = mem_size - name_offset;
    size_t name_len = strnlen(str_start, max_len);
    if (name_len == max_len) {
        *reinterpret_cast<int32_t*>(_sp) = hal::HAL_ERR_FAULT; // Unterminated string
        return m3Err_none;
    }

    std::string channel_name(str_start, name_len);
    int32_t handle = ipc::ChannelManager::instance().open(pod_id, channel_name, flags);
    *reinterpret_cast<int32_t*>(_sp) = handle;
    return m3Err_none;
}

// kube32_channel_send: signature "i(iii)" -> returns int32_t bytes sent, args: (handle, data_offset, len)
static const void* raw_kube32_channel_send(IM3Runtime runtime, IM3ImportContext _ctx, uint64_t* _sp, void* _mem) {
    (void)_ctx;
    int32_t  handle      = static_cast<int32_t>(_sp[1]);
    uint32_t data_offset = static_cast<uint32_t>(_sp[2]);
    uint32_t len         = static_cast<uint32_t>(_sp[3]);
    const std::string& pod_id = get_pod_ref(runtime);

    size_t mem_size = m3_GetMemorySizeAt(_mem);
    if (static_cast<uint64_t>(data_offset) + len > mem_size) {
        *reinterpret_cast<int32_t*>(_sp) = hal::HAL_ERR_FAULT;
        return m3Err_none;
    }

    const uint8_t* data = static_cast<const uint8_t*>(_mem) + data_offset;
    int32_t sent = ipc::ChannelManager::instance().send(pod_id, handle, data, len);
    *reinterpret_cast<int32_t*>(_sp) = sent;
    return m3Err_none;
}

// kube32_channel_recv: signature "i(iiii)" -> returns int32_t bytes received, args: (handle, buf_offset, max_len, timeout_ms)
static const void* raw_kube32_channel_recv(IM3Runtime runtime, IM3ImportContext _ctx, uint64_t* _sp, void* _mem) {
    (void)_ctx;
    int32_t  handle      = static_cast<int32_t>(_sp[1]);
    uint32_t buf_offset  = static_cast<uint32_t>(_sp[2]);
    uint32_t max_len     = static_cast<uint32_t>(_sp[3]);
    uint32_t timeout_ms  = static_cast<uint32_t>(_sp[4]);
    const std::string& pod_id = get_pod_ref(runtime);

    size_t mem_size = m3_GetMemorySizeAt(_mem);
    if (static_cast<uint64_t>(buf_offset) + max_len > mem_size) {
        *reinterpret_cast<int32_t*>(_sp) = hal::HAL_ERR_FAULT;
        return m3Err_none;
    }

    uint8_t* buf = static_cast<uint8_t*>(_mem) + buf_offset;
    int32_t recvd = ipc::ChannelManager::instance().recv(pod_id, handle, buf, max_len, timeout_ms < kWaitSliceMs ? timeout_ms : kWaitSliceMs);
    uint32_t waited = kWaitSliceMs;
    while (recvd == ipc::IPC_ERR_TIMEDOUT && waited < timeout_ms) {
        if (runtime_stop_requested(runtime)) return m3Err_trapInterrupted;
        uint32_t slice = (timeout_ms - waited) < kWaitSliceMs ? (timeout_ms - waited) : kWaitSliceMs;
        recvd = ipc::ChannelManager::instance().recv(pod_id, handle, buf, max_len, slice);
        waited += slice;
    }
    *reinterpret_cast<int32_t*>(_sp) = recvd;
    return m3Err_none;
}

// kube32_channel_close: signature "i(i)" -> returns int32_t status, args: (handle)
static const void* raw_kube32_channel_close(IM3Runtime runtime, IM3ImportContext _ctx, uint64_t* _sp, void* _mem) {
    (void)_ctx;
    (void)_mem;
    int32_t handle = static_cast<int32_t>(_sp[1]);
    const std::string& pod_id = get_pod_ref(runtime);

    int32_t res = ipc::ChannelManager::instance().close(pod_id, handle);
    *reinterpret_cast<int32_t*>(_sp) = res;
    return m3Err_none;
}

// -----------------------------------------------------------------------------
// ESP-Mosaico Expansion Module Host Functions (Interaction + Camera)
// -----------------------------------------------------------------------------

// k32_interact_read: signature "i(i)" -> returns 0 or K32_ERR_*
// Writes 12-byte k32_interact_inputs_t to out_offset.
static const void* raw_k32_interact_read(IM3Runtime runtime, IM3ImportContext _ctx, uint64_t* _sp, void* _mem) {
    (void)_ctx;
    const uint32_t out_offset = static_cast<uint32_t>(_sp[1]);
    int32_t& ret = *reinterpret_cast<int32_t*>(_sp);
    const std::string& pod_id = get_pod_ref(runtime);

    if (!check_host_perm(runtime, pod_id, hal::PeripheralType::Interact, 0, hal::AccessMode::Read)) {
        ret = hal::HAL_ERR_PERM;
        return m3Err_none;
    }
    if (static_cast<uint64_t>(out_offset) + 12ULL > m3_GetMemorySizeAt(_mem)) {
        ret = hal::HAL_ERR_FAULT;
        return m3Err_none;
    }
    hal::MosaicoInteractInputs in{};
    ret = hal::MosaicoModules::instance().interact_read(in);
    if (ret == hal::HAL_OK) {
        struct WireInteractInputs {
            uint8_t left_pressed;
            uint8_t right_pressed;
            uint8_t motion_detected;
            uint8_t light_level;
            int32_t light_raw;
            uint8_t led_count;
            uint8_t button_mode;
            uint16_t reserved;
        } wire = {
            static_cast<uint8_t>(in.left_pressed ? 1 : 0),
            static_cast<uint8_t>(in.right_pressed ? 1 : 0),
            static_cast<uint8_t>(in.motion_detected ? 1 : 0),
            in.light_level,
            in.light_raw,
            in.led_count,
            in.button_mode,
            0,
        };
        static_assert(sizeof(wire) == 12, "k32_interact_inputs_t wire size");
        std::memcpy(static_cast<uint8_t*>(_mem) + out_offset, &wire, sizeof(wire));
    }
    return m3Err_none;
}

// k32_interact_led_set: signature "i(ii)" -> returns 0 or K32_ERR_*
// Sets LED index (0..5, or K32_LED_ALL=0xFFFFFFFF to fill all 6) to 0xRRGGBB.
static const void* raw_k32_interact_led_set(IM3Runtime runtime, IM3ImportContext _ctx, uint64_t* _sp, void* _mem) {
    (void)_ctx;
    (void)_mem;
    const uint32_t index = static_cast<uint32_t>(_sp[1]);
    const uint32_t rgb   = static_cast<uint32_t>(_sp[2]) & 0xFFFFFFu;
    int32_t& ret = *reinterpret_cast<int32_t*>(_sp);
    const std::string& pod_id = get_pod_ref(runtime);

    if (!check_host_perm(runtime, pod_id, hal::PeripheralType::Interact, 0, hal::AccessMode::Write)) {
        ret = hal::HAL_ERR_PERM;
        return m3Err_none;
    }
    ret = hal::MosaicoModules::instance().led_set(index, rgb);
    return m3Err_none;
}

// k32_interact_ir_send_nec: signature "i(ii)" -> returns 0 or K32_ERR_*
// Sends one 38 kHz NEC infrared frame (8-bit address, 8-bit command).
static const void* raw_k32_interact_ir_send_nec(IM3Runtime runtime, IM3ImportContext _ctx, uint64_t* _sp, void* _mem) {
    (void)_ctx;
    (void)_mem;
    const uint32_t addr = static_cast<uint32_t>(_sp[1]);
    const uint32_t cmd  = static_cast<uint32_t>(_sp[2]);
    int32_t& ret = *reinterpret_cast<int32_t*>(_sp);
    const std::string& pod_id = get_pod_ref(runtime);

    if (!check_host_perm(runtime, pod_id, hal::PeripheralType::Interact, 0, hal::AccessMode::Write)) {
        ret = hal::HAL_ERR_PERM;
        return m3Err_none;
    }
    if (addr > 0xFFu || cmd > 0xFFu) {
        ret = hal::HAL_ERR_INVAL;
        return m3Err_none;
    }
    if (runtime_stop_requested(runtime)) return m3Err_trapInterrupted;
    ret = hal::MosaicoModules::instance().interact_ir_send_nec(static_cast<uint8_t>(addr), static_cast<uint8_t>(cmd));
    return m3Err_none;
}

// k32_camera_info: signature "i(i)" -> returns 0 or K32_ERR_*
// Writes 16-byte k32_camera_info_t to out_offset.
static const void* raw_k32_camera_info(IM3Runtime runtime, IM3ImportContext _ctx, uint64_t* _sp, void* _mem) {
    (void)_ctx;
    const uint32_t out_offset = static_cast<uint32_t>(_sp[1]);
    int32_t& ret = *reinterpret_cast<int32_t*>(_sp);
    const std::string& pod_id = get_pod_ref(runtime);

    if (!check_host_perm(runtime, pod_id, hal::PeripheralType::Camera, 0, hal::AccessMode::Read)) {
        ret = hal::HAL_ERR_PERM;
        return m3Err_none;
    }
    if (static_cast<uint64_t>(out_offset) + 16ULL > m3_GetMemorySizeAt(_mem)) {
        ret = hal::HAL_ERR_FAULT;
        return m3Err_none;
    }
    hal::MosaicoCameraInfo info{};
    ret = hal::MosaicoModules::instance().camera_info(info);
    if (ret == hal::HAL_OK) {
        uint32_t wire[4] = {info.width, info.height, info.pixel_format, info.present ? 1u : 0u};
        std::memcpy(static_cast<uint8_t*>(_mem) + out_offset, wire, sizeof(wire));
    }
    return m3Err_none;
}

// k32_camera_capture_jpeg: signature "i(iii)" -> returns JPEG byte size or K32_ERR_*
// Captures one real frame and hardware-JPEG-encodes it. If buf_offset==0 and cap==0,
// returns the captured JPEG size without copying into linear memory.
static const void* raw_k32_camera_capture_jpeg(IM3Runtime runtime, IM3ImportContext _ctx, uint64_t* _sp, void* _mem) {
    (void)_ctx;
    const uint32_t buf_offset = static_cast<uint32_t>(_sp[1]);
    const uint32_t cap        = static_cast<uint32_t>(_sp[2]);
    const uint32_t quality    = static_cast<uint32_t>(_sp[3]);
    int32_t& ret = *reinterpret_cast<int32_t*>(_sp);
    const std::string& pod_id = get_pod_ref(runtime);

    if (!check_host_perm(runtime, pod_id, hal::PeripheralType::Camera, 0, hal::AccessMode::Read)) {
        ret = hal::HAL_ERR_PERM;
        return m3Err_none;
    }
    const size_t mem_size = m3_GetMemorySizeAt(_mem);
    if (cap > 0 && static_cast<uint64_t>(buf_offset) + cap > mem_size) {
        ret = hal::HAL_ERR_FAULT;
        return m3Err_none;
    }
    if (runtime_stop_requested(runtime)) return m3Err_trapInterrupted;

    std::vector<uint8_t> jpeg;
    const uint8_t q = quality == 0 ? 75 : (quality > 95 ? 95 : static_cast<uint8_t>(quality));
    const int32_t rc = hal::MosaicoModules::instance().camera_capture_jpeg(jpeg, nullptr, q);
    if (rc != hal::HAL_OK) {
        ret = rc;
        return m3Err_none;
    }
    if (cap == 0 && buf_offset == 0) {
        ret = static_cast<int32_t>(jpeg.size());
        return m3Err_none;
    }
    if (jpeg.size() > cap) {
        ret = hal::HAL_ERR_TOOBIG;
        return m3Err_none;
    }
    if (!jpeg.empty()) {
        std::memcpy(static_cast<uint8_t*>(_mem) + buf_offset, jpeg.data(), jpeg.size());
    }
    ret = static_cast<int32_t>(jpeg.size());
    return m3Err_none;
}

// k32_camera_capture_tensor: signature "i(iiii)" -> returns bytes written or K32_ERR_*
// Captures a raw frame from the persistent camera stream and downsamples it
// natively into packed HWC int8 YCbCr ([Y-128, Cb-128, Cr-128] in [-127, 127]).
static const void* raw_k32_camera_capture_tensor(IM3Runtime runtime, IM3ImportContext _ctx, uint64_t* _sp, void* _mem) {
    (void)_ctx;
    const uint32_t out_offset = static_cast<uint32_t>(_sp[1]);
    const uint32_t out_w      = static_cast<uint32_t>(_sp[2]);
    const uint32_t out_h      = static_cast<uint32_t>(_sp[3]);
    const uint32_t flags      = static_cast<uint32_t>(_sp[4]);
    int32_t& ret = *reinterpret_cast<int32_t*>(_sp);
    const std::string& pod_id = get_pod_ref(runtime);

    if (!check_host_perm(runtime, pod_id, hal::PeripheralType::Camera, 0, hal::AccessMode::Read)) {
        ret = hal::HAL_ERR_PERM;
        return m3Err_none;
    }
    if (out_w == 0 || out_h == 0 || out_w > 320 || out_h > 240) {
        ret = hal::HAL_ERR_INVAL;
        return m3Err_none;
    }
    if ((flags & 0xFu) != K32_CAM_TENSOR_YCBCR_I8 || (flags & ~0x3Fu) != 0u) {
        ret = hal::HAL_ERR_INVAL;
        return m3Err_none;
    }
    const uint64_t need_bytes = static_cast<uint64_t>(out_w) * static_cast<uint64_t>(out_h) * 3ULL;
    const size_t mem_size = m3_GetMemorySizeAt(_mem);
    if (static_cast<uint64_t>(out_offset) + need_bytes > mem_size) {
        ret = hal::HAL_ERR_FAULT;
        return m3Err_none;
    }
    if (runtime_stop_requested(runtime)) return m3Err_trapInterrupted;

    int8_t* dst = reinterpret_cast<int8_t*>(static_cast<uint8_t*>(_mem) + out_offset);
    ret = hal::MosaicoModules::instance().camera_capture_tensor(dst, out_w, out_h, flags);
    return m3Err_none;
}

// k32_camera_preview: signature "i()" -> returns 0 or K32_ERR_*
// Captures one frame and blits RGB565 preview directly to the 480x480 AMOLED.
static const void* raw_k32_camera_preview(IM3Runtime runtime, IM3ImportContext _ctx, uint64_t* _sp, void* _mem) {
    (void)_ctx;
    (void)_mem;
    int32_t& ret = *reinterpret_cast<int32_t*>(_sp);
    const std::string& pod_id = get_pod_ref(runtime);

    if (!check_host_perm(runtime, pod_id, hal::PeripheralType::Camera, 0, hal::AccessMode::Read) ||
        !check_host_perm(runtime, pod_id, hal::PeripheralType::Display, 0, hal::AccessMode::Write)) {
        ret = hal::HAL_ERR_PERM;
        return m3Err_none;
    }
    if (runtime_stop_requested(runtime)) return m3Err_trapInterrupted;
    hal::Board* board = hal::board_for("esp-mosaico");
    if (!board) {
        ret = hal::HAL_ERR_NODEV;
        return m3Err_none;
    }
    ret = hal::MosaicoModules::instance().camera_preview_to_display(*board);
    return m3Err_none;
}

// -----------------------------------------------------------------------------
// link_host_functions implementation
// -----------------------------------------------------------------------------

void unlink_host_functions(IM3Runtime runtime, IM3Module module) {
    if (s_fallback_registry_count.load(std::memory_order_acquire) == 0) return;
    std::lock_guard<std::mutex> lock(s_pod_registry_mutex);
    if (runtime) s_runtime_to_pod.erase(runtime);
    if (module) s_module_to_pod.erase(module);
    s_fallback_registry_count.store(s_runtime_to_pod.size() + s_module_to_pod.size(), std::memory_order_release);
}

bool link_host_functions(IM3Module module, const std::string& pod_id) {
    if (!module) return false;

    IM3Runtime rt = m3_GetModuleRuntime(module);
    if (!rt || !rt->userdata) {
        std::lock_guard<std::mutex> lock(s_pod_registry_mutex);
        s_module_to_pod[module] = pod_id;
        if (rt) s_runtime_to_pod[rt] = pod_id;
        s_fallback_registry_count.store(s_runtime_to_pod.size() + s_module_to_pod.size(), std::memory_order_release);
    }

    // Link raw functions under "env" module
    m3_LinkRawFunction(module, "env", "esp32_gpio_set_mode", "i(ii)",   &raw_esp32_gpio_set_mode);
    m3_LinkRawFunction(module, "env", "esp32_gpio_write",    "i(ii)",   &raw_esp32_gpio_write);
    m3_LinkRawFunction(module, "env", "esp32_gpio_read",     "i(i)",    &raw_esp32_gpio_read);
    m3_LinkRawFunction(module, "env", "esp32_adc_read",      "i(i)",    &raw_esp32_adc_read);
    m3_LinkRawFunction(module, "env", "esp32_chip_temp_read", "i(i)",   &raw_esp32_chip_temp_read);
    m3_LinkRawFunction(module, "env", "esp32_i2c_write",     "i(iiii)", &raw_esp32_i2c_write);
    m3_LinkRawFunction(module, "env", "esp32_i2c_read",      "i(iiii)", &raw_esp32_i2c_read);
    m3_LinkRawFunction(module, "env", "esp32_uart_write",    "i(iii)",  &raw_esp32_uart_write);
    m3_LinkRawFunction(module, "env", "esp32_uart_read",     "i(iii)",  &raw_esp32_uart_read);
    m3_LinkRawFunction(module, "env", "esp32_rmt_send",      "i(ii)",   &raw_esp32_rmt_send);
    m3_LinkRawFunction(module, "env", "esp32_rmt_receive",   "i(ii)",   &raw_esp32_rmt_receive);
    m3_LinkRawFunction(module, "env", "esp32_get_time_us",   "I()",     &raw_esp32_get_time_us);
    m3_LinkRawFunction(module, "env", "esp32_delay_ms",      "v(i)",    &raw_esp32_delay_ms);

    // Link Virtual Channel IPC functions
    m3_LinkRawFunction(module, "env", "kube32_channel_open",  "i(ii)",   &raw_kube32_channel_open);
    m3_LinkRawFunction(module, "env", "kube32_channel_send",  "i(iii)",  &raw_kube32_channel_send);
    m3_LinkRawFunction(module, "env", "kube32_channel_recv",  "i(iiii)", &raw_kube32_channel_recv);
    m3_LinkRawFunction(module, "env", "kube32_channel_close", "i(i)",    &raw_kube32_channel_close);

    // Link ESP-Mosaico expansion module functions (Interaction + Camera)
    m3_LinkRawFunction(module, "env", "k32_interact_read",        "i(i)",   &raw_k32_interact_read);
    m3_LinkRawFunction(module, "env", "k32_interact_led_set",     "i(ii)",  &raw_k32_interact_led_set);
    m3_LinkRawFunction(module, "env", "k32_interact_ir_send_nec", "i(ii)",  &raw_k32_interact_ir_send_nec);
    m3_LinkRawFunction(module, "env", "k32_camera_info",           "i(i)",    &raw_k32_camera_info);
    m3_LinkRawFunction(module, "env", "k32_camera_capture_jpeg",   "i(iii)",  &raw_k32_camera_capture_jpeg);
    m3_LinkRawFunction(module, "env", "k32_camera_capture_tensor", "i(iiii)", &raw_k32_camera_capture_tensor);
    m3_LinkRawFunction(module, "env", "k32_camera_preview",        "i()",     &raw_k32_camera_preview);

    return true;
}

// -----------------------------------------------------------------------------
// ABI-Stable C Host Functions
// -----------------------------------------------------------------------------

extern "C" {

int32_t esp32_gpio_set_mode(uint32_t pin, uint32_t mode) {
#if defined(KUBE32_TARGET_ESP32)
    gpio_config_t io_conf = {};
    io_conf.pin_bit_mask = (1ULL << pin);
    io_conf.mode = (mode == 1) ? GPIO_MODE_OUTPUT : GPIO_MODE_INPUT;
    return (gpio_config(&io_conf) == ESP_OK) ? hal::HAL_OK : hal::HAL_ERR_IO;
#else
    return hal::MockHal::instance().gpio_set_mode(pin, static_cast<hal::PinMode>(mode));
#endif
}

int32_t esp32_gpio_write(uint32_t pin, uint32_t value) {
#if defined(KUBE32_TARGET_ESP32)
    return (gpio_set_level(static_cast<gpio_num_t>(pin), value ? 1 : 0) == ESP_OK) ? hal::HAL_OK : hal::HAL_ERR_IO;
#else
    return hal::MockHal::instance().gpio_write(pin, value);
#endif
}

int32_t esp32_gpio_read(uint32_t pin) {
#if defined(KUBE32_TARGET_ESP32)
    return gpio_get_level(static_cast<gpio_num_t>(pin));
#else
    return hal::MockHal::instance().gpio_read(pin);
#endif
}

#if defined(KUBE32_TARGET_ESP32)
static adc_oneshot_unit_handle_t s_adc1_handle = nullptr;
static uint16_t s_adc1_configured_mask = 0;
static std::mutex s_adc_mutex;

static bool adc1_prepare(uint32_t channel) {
    std::lock_guard<std::mutex> lock(s_adc_mutex);
    if (!s_adc1_handle) {
        adc_oneshot_unit_init_cfg_t init_cfg = {};
        init_cfg.unit_id = ADC_UNIT_1;
        init_cfg.ulp_mode = ADC_ULP_MODE_DISABLE;
        if (adc_oneshot_new_unit(&init_cfg, &s_adc1_handle) != ESP_OK) return false;
    }
    if (!(s_adc1_configured_mask & (1u << channel))) {
        adc_oneshot_chan_cfg_t ch_cfg = {};
        // The widest input range; a chip with one range (ESP32-S31) has only that
        ch_cfg.atten = SOC_ADC_ATTEN_NUM > 1 ? ADC_ATTEN_DB_12 : ADC_ATTEN_DB_0;
        ch_cfg.bitwidth = ADC_BITWIDTH_DEFAULT;
        if (adc_oneshot_config_channel(s_adc1_handle, static_cast<adc_channel_t>(channel), &ch_cfg) != ESP_OK) return false;
        s_adc1_configured_mask |= (1u << channel);
    }
    return true;
}
#endif

int32_t esp32_adc_read(uint32_t channel) {
#if defined(KUBE32_TARGET_ESP32)
    if (channel >= hal::KUBE32_ADC1_CHANNELS || !adc1_prepare(channel)) return hal::HAL_ERR_NODEV;
    int raw = 0;
    esp_err_t err = adc_oneshot_read(s_adc1_handle, static_cast<adc_channel_t>(channel), &raw);
    return (err == ESP_OK) ? raw : hal::HAL_ERR_IO;
#else
    return hal::MockHal::instance().adc1_read(channel);
#endif
}

int32_t esp32_i2c_write(uint32_t bus, uint8_t addr, const uint8_t* data, uint32_t len) {
    return hal::i2c_bus_write(bus, addr, data, len);
}

int32_t esp32_i2c_read(uint32_t bus, uint8_t addr, uint8_t* buf, uint32_t len) {
    return hal::i2c_bus_read(bus, addr, buf, len);
}

int32_t esp32_uart_write(uint32_t port, const uint8_t* data, uint32_t len) {
    return hal::uart_port_write(port, data, len);
}

int32_t esp32_uart_read(uint32_t port, uint8_t* buf, uint32_t max_len) {
    return hal::uart_port_read(port, buf, max_len, 50);
}

int64_t esp32_get_time_us() {
    return static_cast<int64_t>(osal::Thread::get_time_us());
}

void esp32_delay_ms(uint32_t ms) {
    osal::Thread::sleep_ms(ms);
    osal::System::feed_watchdog();
}

int32_t kube32_channel_open(const char* channel_name, uint32_t flags) {
    return ipc::ChannelManager::instance().open("native", channel_name ? channel_name : "", flags);
}

int32_t kube32_channel_send(int32_t handle, const uint8_t* data, size_t len) {
    return ipc::ChannelManager::instance().send("native", handle, data, len);
}

int32_t kube32_channel_recv(int32_t handle, uint8_t* out_buf, size_t max_len, uint32_t timeout_ms) {
    return ipc::ChannelManager::instance().recv("native", handle, out_buf, max_len, timeout_ms);
}

int32_t kube32_channel_close(int32_t handle) {
    return ipc::ChannelManager::instance().close("native", handle);
}

} // extern "C"

} // namespace kube32::runtime
