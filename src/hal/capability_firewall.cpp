#include "hal/capability_firewall.hpp"
#include "models/kube_models.hpp"
#include "models/migration.hpp"
#include "models/resources.hpp"
#include "models/volume.hpp"
#include "models/label_selector.hpp"
#include "osal/thread.hpp"
#if defined(ESP_PLATFORM)
#include "esp_adc/adc_oneshot.h"
#endif
#include <cctype>
#include <cstdio>

namespace kube32::hal {

CapabilityFirewall& CapabilityFirewall::instance() {
    static CapabilityFirewall s_instance;
    return s_instance;
}

CapabilityFirewall::CapabilityFirewall() {
    reset();
}

void CapabilityFirewall::reset() {
    bus_release_all();
    rmt_release_all();
    osal::LockGuard guard(mutex_);
    profile_ = BoardProfile{};
    pod_records_.clear();
    for (auto& o : gpio_owners_) o.clear();
    for (auto& o : adc1_owners_) o.clear();
    for (auto& o : i2c_owners_) o.clear();
    for (auto& o : uart_owners_) o.clear();
    allocated_gpio_mask_ = 0;
    allocated_adc1_mask_ = 0;
    allocated_i2c_mask_ = 0;
    allocated_uart_mask_ = 0;
    lent_i2c_mask_ = 0;
    admissions_ = 0;
    for (uint8_t& n : i2c_sharers_) n = 0;
    for (uint8_t& n : i2c_shared_scans_) n = 0;
    sync_i2c_reserved_bits_locked();
    generation_.fetch_add(1, std::memory_order_release);
}

void CapabilityFirewall::sync_i2c_reserved_bits_locked() {
    for (uint32_t bus = 0; bus < 2; ++bus) {
        uint64_t lo = 0, hi = 0;
        for (uint32_t addr = 0; addr < 64; ++addr) {
            if (profile_.i2c_reserved[bus].test(addr)) lo |= (1ULL << addr);
            if (profile_.i2c_reserved[bus].test(addr + 64)) hi |= (1ULL << addr);
        }
        i2c_reserved_bits_[bus * 2].store(lo, std::memory_order_relaxed);
        i2c_reserved_bits_[bus * 2 + 1].store(hi, std::memory_order_relaxed);
    }
}

bool CapabilityFirewall::is_i2c_reserved_fast(uint32_t bus, uint32_t addr) const {
    if (bus >= 2 || addr >= 128) return false;
    const uint64_t word = i2c_reserved_bits_[bus * 2 + (addr >> 6)].load(std::memory_order_relaxed);
    return (word & (1ULL << (addr & 63))) != 0;
}

void CapabilityFirewall::set_board_profile(const BoardProfile& profile) {
    osal::LockGuard guard(mutex_);
    profile_ = profile;
    profile_.i2c_bus_mask &= KUBE32_CHIP_I2C_MASK;
    profile_.uart_port_mask &= KUBE32_CHIP_UART_MASK;
    profile_.rmt_tx_pin_mask &= KUBE32_CHIP_GPIO_MASK;
    profile_.i2c_fixed_mask &= profile_.i2c_bus_mask;
    profile_.rmt_fixed_mask &= rmt_dir_bit(RmtDir::Tx) | rmt_dir_bit(RmtDir::Rx);
    sync_i2c_reserved_bits_locked();
    generation_.fetch_add(1, std::memory_order_release);
}

BoardProfile CapabilityFirewall::board_profile() const {
    osal::LockGuard guard(mutex_);
    return profile_;
}

uint32_t CapabilityFirewall::onboard_devices() const {
    osal::LockGuard guard(mutex_);
    return profile_.onboard_devices;
}

uint32_t CapabilityFirewall::node_devices() const {
    osal::LockGuard guard(mutex_);
    return profile_.onboard_devices | (profile_.chip_temp ? KUBE32_CAP_CHIP_TEMP : 0);
}

bool CapabilityFirewall::pod_devices(const std::string& pod_id, uint32_t& listed, uint32_t& held, bool& follows) const {
    osal::LockGuard guard(mutex_);
    auto it = pod_records_.find(pod_id);
    if (it == pod_records_.end()) return false;
    listed = it->second->listed_devices;
    held = it->second->grant.capabilities_mask & models::kFollowedDevices;
    follows = it->second->follows_hardware;
    return true;
}

bool CapabilityFirewall::capability_held(uint32_t capabilities) const {
    osal::LockGuard guard(mutex_);
    for (const auto& kv : pod_records_) {
        if ((kv.second->grant.capabilities_mask & capabilities) != 0) return true;
    }
    return false;
}

int adc1_channel_gpio(uint32_t ch) {
#if defined(ESP_PLATFORM)
    int io = -1;
    return adc_oneshot_channel_to_io(ADC_UNIT_1, static_cast<adc_channel_t>(ch), &io) == ESP_OK ? io : -1;
#else
    return static_cast<int>(ch) + 1;
#endif
}

std::string chip_display_name() {
#if defined(ESP_PLATFORM)
    std::string t = CONFIG_IDF_TARGET;
#else
    std::string t = "esp32s3";
#endif
    for (char& c : t) c = static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
    return t.size() > 5 ? t.substr(0, 5) + "-" + t.substr(5) : t;
}

uint64_t CapabilityFirewall::claimable_gpio_mask_locked() const {
    return KUBE32_SAFE_GPIO_MASK & ~profile_.reserved_gpio_mask & ~profile_.input_only_gpio_mask;
}

uint16_t CapabilityFirewall::claimable_adc1_mask_locked() const {
    const uint64_t pins = (KUBE32_SAFE_GPIO_MASK | KUBE32_CHIP_INPUT_ONLY_MASK) &
                          ~profile_.reserved_gpio_mask & ~profile_.input_only_gpio_mask;
    uint16_t mask = 0;
    for (uint32_t ch = 0; ch < KUBE32_ADC1_CHANNELS; ++ch) {
        const int gpio = adc1_channel_gpio(ch);
        if (gpio >= 0 && gpio < 64 && (pins & (1ULL << gpio))) mask |= static_cast<uint16_t>(1U << ch);
    }
    return mask;
}

uint64_t CapabilityFirewall::claimable_gpio_mask() const {
    osal::LockGuard guard(mutex_);
    return claimable_gpio_mask_locked();
}

uint16_t CapabilityFirewall::claimable_adc1_mask() const {
    osal::LockGuard guard(mutex_);
    return claimable_adc1_mask_locked();
}

PeripheralSnapshot CapabilityFirewall::peripheral_snapshot() const {
    using Inventory = models::PeripheralInventory;
    osal::LockGuard guard(mutex_);
    PeripheralSnapshot result;
    result.gpio = claimable_gpio_mask_locked();
    result.i2c = profile_.i2c_bus_mask;
    result.uart = profile_.uart_port_mask;
    auto& free = result.available;
    free.gpio = result.gpio & ~allocated_gpio_mask_;
    free.input = (KUBE32_INPUT_GPIO_MASK | profile_.input_only_gpio_mask) &
                 ~profile_.reserved_gpio_mask & ~allocated_gpio_mask_;
    free.rmt_tx = profile_.rmt_tx_pin_mask & ~allocated_gpio_mask_;
    static_assert(KUBE32_ADC1_CHANNELS <= 16);
    const uint64_t adc_claimable = (KUBE32_SAFE_GPIO_MASK | KUBE32_CHIP_INPUT_ONLY_MASK) &
                                   ~profile_.reserved_gpio_mask & ~profile_.input_only_gpio_mask;
    const uint64_t adc_free = adc_claimable & ~allocated_gpio_mask_;
    for (uint32_t ch = 0; ch < KUBE32_ADC1_CHANNELS; ++ch) {
        const auto pin = adc1_channel_gpio(ch);
        if (pin < 0 || pin >= 64 || !(adc_claimable & (1ULL << pin))) continue;
        free.pins[Inventory::kAdc + ch] = static_cast<uint8_t>(pin);
        result.adc |= 1u << ch;
        if (adc_free & (1ULL << pin)) free.adc |= 1u << ch;
    }
    free.uart = result.uart & ~allocated_uart_mask_;
    auto wire = [](int pin, bool fixed) {
        return fixed ? Inventory::kFixed : pin < 0 ? Inventory::kAbsent : static_cast<uint8_t>(pin);
    };
    for (size_t i = 0; i < 2; ++i) {
        if (i2c_sharers_[i]) free.shared |= 1u << i;
        const bool fixed = profile_.i2c_fixed_mask & (1u << i);
        free.pins[Inventory::kI2c + 2 * i] = wire(profile_.i2c_pins[i].a, fixed);
        free.pins[Inventory::kI2c + 2 * i + 1] = wire(profile_.i2c_pins[i].b, fixed);
        free.pins[Inventory::kUart + 2 * i] = wire(profile_.uart_pins[i + 1].a, false);
        free.pins[Inventory::kUart + 2 * i + 1] = wire(profile_.uart_pins[i + 1].b, false);
    }
    free.i2c = result.i2c & ~(allocated_i2c_mask_ | free.shared);
    free.pins[Inventory::kRmt] = wire(profile_.rmt_tx_default_pin, profile_.rmt_fixed_mask & rmt_dir_bit(RmtDir::Tx));
    free.pins[Inventory::kRmt + 1] = wire(profile_.rmt_rx_default_pin, profile_.rmt_fixed_mask & rmt_dir_bit(RmtDir::Rx));
    return result;
}

uint8_t CapabilityFirewall::claimable_i2c_mask() const {
    osal::LockGuard guard(mutex_);
    return profile_.i2c_bus_mask;
}

uint32_t CapabilityFirewall::claimable_rmt_count_locked(RmtDir dir) const {
    if (profile_.rmt_fixed_mask & rmt_dir_bit(dir)) return 1;
    uint32_t chip_channels = dir == RmtDir::Tx ? KUBE32_CHIP_RMT_TX_CHANNELS : KUBE32_CHIP_RMT_RX_CHANNELS;
    if (chip_channels > kRmtChannels) chip_channels = kRmtChannels;
    if (chip_channels == 0) return 0;
    uint64_t pins = claimable_gpio_mask_locked();
    if (dir == RmtDir::Tx) pins |= profile_.rmt_tx_pin_mask;
    uint32_t n = 0;
    for (; pins; pins &= pins - 1) n++;
    uint32_t channels = chip_channels;
    if (dir == RmtDir::Tx) channels -= profile_.rmt_tx_board_channels < chip_channels ? profile_.rmt_tx_board_channels : chip_channels;
    return n < channels ? n : channels;
}

uint32_t CapabilityFirewall::allocated_rmt_count_locked(RmtDir dir) const {
    const uint32_t cap = dir == RmtDir::Tx ? KUBE32_CAP_RMT_TX : KUBE32_CAP_RMT_RX;
    uint32_t n = 0;
    for (const auto& kv : pod_records_) {
        if (kv.second->grant.has_capability(cap)) n++;
    }
    return n;
}

uint32_t CapabilityFirewall::claimable_rmt_tx_count() const {
    osal::LockGuard guard(mutex_);
    return claimable_rmt_count_locked(RmtDir::Tx);
}

uint32_t CapabilityFirewall::claimable_rmt_rx_count() const {
    osal::LockGuard guard(mutex_);
    return claimable_rmt_count_locked(RmtDir::Rx);
}

uint32_t CapabilityFirewall::get_allocated_rmt_tx_count() const {
    osal::LockGuard guard(mutex_);
    return allocated_rmt_count_locked(RmtDir::Tx);
}

uint32_t CapabilityFirewall::get_allocated_rmt_rx_count() const {
    osal::LockGuard guard(mutex_);
    return allocated_rmt_count_locked(RmtDir::Rx);
}

bool CapabilityFirewall::allocate_generic_gpios(uint32_t count, DeviceGrant& grant, const std::string& pod_id, std::vector<uint32_t>& out_claimed, std::string& out_error) {
    uint32_t allocated = 0;
    std::vector<uint32_t> claimed_pins;

    const uint64_t claimable = claimable_gpio_mask_locked();
    for (uint32_t pin = 0; pin < 64 && allocated < count; ++pin) {
        if ((claimable & (1ULL << pin)) == 0) continue;
        if (!gpio_owners_[pin].empty()) continue;

        claimed_pins.push_back(pin);
        allocated++;
    }

    if (allocated < count) {
        out_error = "Insufficient allocatable GPIO pins: requested " + std::to_string(count) + ", available " + std::to_string(allocated);
        return false;
    }

    for (uint32_t pin : claimed_pins) {
        grant.gpio_read_mask |= (1ULL << pin);
        grant.gpio_write_mask |= (1ULL << pin);
        gpio_owners_[pin] = pod_id;
        allocated_gpio_mask_ |= (1ULL << pin);
        out_claimed.push_back(pin);
    }
    return true;
}

bool CapabilityFirewall::allocate_generic_i2c(uint32_t count, DeviceGrant& grant, const std::string& pod_id, std::vector<uint32_t>& out_claimed, std::string& out_error) {
    uint32_t allocated = 0;
    std::vector<uint32_t> claimed_buses;

    for (uint32_t bus = 0; bus < 2 && allocated < count; ++bus) {
        if ((profile_.i2c_bus_mask & (1U << bus)) == 0) continue;
        if (!i2c_owners_[bus].empty() || i2c_sharers_[bus] > 0 || i2c_shared_scans_[bus] > 0) continue;
        claimed_buses.push_back(bus);
        allocated++;
    }

    if (allocated < count) {
        out_error = "Insufficient allocatable I2C buses: requested " + std::to_string(count) + ", available " + std::to_string(allocated);
        return false;
    }

    for (uint32_t bus : claimed_buses) {
        grant.i2c_bus_mask |= (1U << bus);
        i2c_owners_[bus] = pod_id;
        allocated_i2c_mask_ |= (1U << bus);
        out_claimed.push_back(bus);
    }
    return true;
}

// A GPIO driver and an ADC driver cannot independently own the same pad.
// Reserving a channel gives no digital GPIO permissions. A Pod explicitly
// requesting both functions on the same pin may switch between them.
bool CapabilityFirewall::reserve_adc_pad(uint32_t ch, const std::string& pod_id, std::vector<uint32_t>& pins,
                                         std::string& error) {
    const int pin = adc1_channel_gpio(ch);
    if (pin < 0 || pin >= 64) {
        error = "No GPIO for ADC1 channel " + std::to_string(ch);
        return false;
    }
    if (gpio_owners_[pin] == pod_id) return true;
    const uint64_t adc_input_only =
        KUBE32_CHIP_INPUT_ONLY_MASK & ~profile_.reserved_gpio_mask & ~profile_.input_only_gpio_mask;
    return claim_pin(pod_id, static_cast<uint32_t>(pin), "ADC1", adc_input_only, pins, error);
}

bool CapabilityFirewall::allocate_generic_adc(uint32_t count, DeviceGrant& grant, const std::string& pod_id,
                                               std::vector<uint32_t>& out_claimed, std::vector<uint32_t>& pins,
                                               std::string& out_error) {
    uint32_t allocated = 0;
    std::vector<uint32_t> claimed_channels;

    const uint16_t claimable = claimable_adc1_mask_locked();
    for (uint32_t ch = 0; ch < KUBE32_ADC1_CHANNELS && allocated < count; ++ch) {
        if ((claimable & (1U << ch)) == 0) continue;
        if (!adc1_owners_[ch].empty()) continue;
        const int pin = adc1_channel_gpio(ch);
        if (pin < 0 || pin >= 64 || !gpio_owners_[pin].empty()) continue;
        claimed_channels.push_back(ch);
        allocated++;
    }

    if (allocated < count) {
        out_error = "Insufficient allocatable ADC1 channels: requested " + std::to_string(count) + ", available " + std::to_string(allocated);
        return false;
    }

    for (uint32_t ch : claimed_channels) {
        if (!reserve_adc_pad(ch, pod_id, pins, out_error)) return false;
        grant.adc1_channel_mask |= (1U << ch);
        adc1_owners_[ch] = pod_id;
        allocated_adc1_mask_ |= (1U << ch);
        out_claimed.push_back(ch);
    }
    return true;
}

bool CapabilityFirewall::register_pod(const std::string& pod_id, const std::string& pod_manifest_json, std::string& out_error, bool* out_busy) {
    BusyResource busy;
    const bool ok = register_pod(pod_id, pod_manifest_json, out_error, busy);
    if (out_busy) *out_busy = busy != BusyResource::None;
    return ok;
}

bool CapabilityFirewall::register_pod(const std::string& pod_id, const std::string& pod_manifest_json, std::string& out_error, BusyResource& busy) {
    busy = BusyResource::None;
    models::JsonValue doc;
    if (!models::parse_json(pod_manifest_json, doc, out_error) || !doc.is_object()) {
        out_error = "Failed to parse pod manifest: " + out_error;
        return false;
    }
    return register_pod(pod_id, doc, out_error, busy);
}

bool CapabilityFirewall::register_pod(const std::string& pod_id, const models::JsonValue& pod_manifest, std::string& out_error, BusyResource& busy) {
    std::vector<BusAssignment> buses;
    std::vector<RmtAssignment> rmt;
    BusAssignment shared;
    bool has_shared = false;
    busy = BusyResource::None;
    if (!pod_manifest.is_object()) {
        out_error = "Failed to parse pod manifest: root must be object";
        return false;
    }
    begin_admission();
    bool ok;
    {
        osal::LockGuard guard(mutex_);
        ok = register_pod_locked(pod_id, pod_manifest, buses, rmt, out_error, busy);
        auto it = ok ? pod_records_.find(pod_id) : pod_records_.end();
        if (it != pod_records_.end() && it->second->has_i2c_device) {
            // A shared bus runs on the board's default pins at the default speed
            const uint8_t bus = it->second->i2c_device.bus;
            shared.kind = BusKind::I2c;
            shared.index = bus;
            shared.pin_a = static_cast<uint8_t>(profile_.i2c_pins[bus].a);
            shared.pin_b = static_cast<uint8_t>(profile_.i2c_pins[bus].b);
            shared.speed = kDefaultI2cHz;
            has_shared = true;
        }
    }
    end_admission();
    return ok && install_drivers(pod_id, buses, rmt, has_shared ? &shared : nullptr, out_error);
}

void CapabilityFirewall::begin_admission() {
    {
        osal::LockGuard guard(mutex_);
        ++admissions_;
    }
    // A lent bus comes back within milliseconds (one scan of the bus);
    // no new lend starts while admissions_ is non-zero
    for (int i = 0; i < 200; ++i) {
        {
            osal::LockGuard guard(mutex_);
            if (lent_i2c_mask_ == 0) return;
        }
        osal::Thread::sleep_ms(5);
    }
}

void CapabilityFirewall::end_admission() {
    osal::LockGuard guard(mutex_);
    if (admissions_ > 0) --admissions_;
}

bool CapabilityFirewall::lend_i2c_bus(uint8_t bus, BusPins& out_pins, bool* out_shared) {
    osal::LockGuard guard(mutex_);
    if (bus >= 2 || admissions_ > 0 || (lent_i2c_mask_ & (1U << bus)) != 0) return false;
    if ((profile_.i2c_bus_mask & (1U << bus)) == 0 || !i2c_owners_[bus].empty()) return false;
    if (i2c_sharers_[bus] > 0 || i2c_shared_scans_[bus] > 0) {
        // Shared by device grants: lent as it is installed, one scan at a time
        if (!out_shared || i2c_shared_scans_[bus] > 0) return false;
        ++i2c_shared_scans_[bus];
        *out_shared = true;
        out_pins = profile_.i2c_pins[bus];
        return true;
    }
    if (out_shared) *out_shared = false;
    const BusPins pins = profile_.i2c_pins[bus];
    if ((profile_.i2c_fixed_mask & (1U << bus)) == 0) {
        if (pins.a < 0 || pins.b < 0) return false;
        const uint64_t claimable = claimable_gpio_mask_locked();
        for (int8_t pin : {pins.a, pins.b}) {
            if ((claimable & (1ULL << pin)) == 0 || !gpio_owners_[pin].empty()) return false;
        }
    }
    lent_i2c_mask_ |= static_cast<uint8_t>(1U << bus);
    out_pins = pins;
    return true;
}

void CapabilityFirewall::return_i2c_bus(uint8_t bus) {
    osal::LockGuard guard(mutex_);
    if (bus >= 2) return;
    if (i2c_shared_scans_[bus] > 0) {
        --i2c_shared_scans_[bus];
        release_shared_i2c_locked(bus);
        return;
    }
    lent_i2c_mask_ &= static_cast<uint8_t>(~(1U << bus));
}

uint32_t CapabilityFirewall::i2c_sharers(uint8_t bus) const {
    osal::LockGuard guard(mutex_);
    return bus < 2 ? i2c_sharers_[bus] : 0;
}

bool CapabilityFirewall::i2c_address_reserved(uint8_t bus, uint8_t addr) const {
    osal::LockGuard guard(mutex_);
    return bus < 2 && addr < 128 && profile_.i2c_reserved[bus].test(addr);
}

bool CapabilityFirewall::i2c_device_granted(const models::I2cLocation& loc) const {
    osal::LockGuard guard(mutex_);
    for (const auto& kv : pod_records_) {
        if (kv.second->has_i2c_device && kv.second->i2c_device == loc) return true;
    }
    return false;
}

// The owner of a shared bus's pins, as collisions name it
static std::string shared_i2c_owner(uint8_t bus) {
    return "I2C" + std::to_string(bus) + " (shared by device grants)";
}

void CapabilityFirewall::release_shared_i2c_locked(uint8_t bus) {
    if (i2c_sharers_[bus] > 0 || i2c_shared_scans_[bus] > 0) return;
    const std::string owner = shared_i2c_owner(bus);
    for (size_t pin = 0; pin < gpio_owners_.size(); ++pin) {
        if (gpio_owners_[pin] != owner) continue;
        gpio_owners_[pin].clear();
        allocated_gpio_mask_ &= ~(1ULL << pin);
    }
}

bool CapabilityFirewall::claim_i2c_device(const std::string& pod_id, const std::string& annotation, const DeviceGrant& grant,
                                          models::I2cLocation& out_loc, std::string& out_error, BusyResource& out_busy) {
    std::string why;
    if (!models::parse_i2c_device_annotation(annotation, out_loc, why)) {
        out_error = "Invalid kube32.io/i2c-device \"" + annotation + "\": " + why + " (want \"bus=<n>,addr=0x<hh>[,mux=0x<hh>:<channel>]\")";
        return false;
    }
    const uint8_t bus = out_loc.bus;
    const std::string n = std::to_string(bus);
    if ((profile_.i2c_bus_mask & (1U << bus)) == 0) {
        out_error = "I2C bus " + n + " is not offered by the " + profile_.name + " board";
        return false;
    }
    for (uint8_t addr : {out_loc.address, out_loc.mux}) {
        if (addr == 0 || !profile_.i2c_reserved[bus].test(addr)) continue;
        char hex[8];
        snprintf(hex, sizeof(hex), "0x%02x", addr);
        out_error = "I2C" + n + " address " + hex + " is used by the " + profile_.name + " board";
        return false;
    }
    if (grant.i2c_bus_mask & (1U << bus)) {
        out_error = "The pod claims I2C bus " + n + " whole (esp32.io/i2c-bus-" + n + ") and a device on it (kube32.io/i2c-device): claim one or the other";
        return false;
    }
    if (!i2c_owners_[bus].empty()) {
        out_busy = BusyResource::Bus;
        out_error = "I2C bus " + n + " is claimed whole by " + i2c_owners_[bus] + " (esp32.io/i2c-bus-" + n +
                    "): the device grant waits until it is released";
        return false;
    }
    // One driver per part
    for (const auto& kv : pod_records_) {
        if (kv.first == pod_id || !kv.second->has_i2c_device || kv.second->i2c_device != out_loc) continue;
        out_busy = BusyResource::Bus;
        out_error = "I2C" + n + " device " + models::i2c_location_text(out_loc) + " is granted to " + kv.first;
        return false;
    }
    if (i2c_sharers_[bus] == 0 && i2c_shared_scans_[bus] == 0 && (profile_.i2c_fixed_mask & (1U << bus)) == 0) {
        // The first grant: the bus runs on the board's default pins
        const BusPins pins = profile_.i2c_pins[bus];
        if (pins.a < 0 || pins.b < 0) {
            out_error = "I2C" + n + " has no default pins on the " + profile_.name + " board, and a shared bus runs on the default pins";
            return false;
        }
        const std::string owner = shared_i2c_owner(bus);
        std::vector<uint32_t> claimed;
        if (!claim_pin(owner, static_cast<uint32_t>(pins.a), "I2C" + n + " sda", 0, claimed, out_error) ||
            !claim_pin(owner, static_cast<uint32_t>(pins.b), "I2C" + n + " scl", 0, claimed, out_error)) {
            for (uint32_t pin : claimed) {
                gpio_owners_[pin].clear();
                allocated_gpio_mask_ &= ~(1ULL << pin);
            }
            // Held by another pod (a GPIO, a UART on the same pins): free once it goes
            out_busy = BusyResource::Bus;
            return false;
        }
    }
    ++i2c_sharers_[bus];
    return true;
}

// Driver installs take milliseconds and touch no firewall state: they run
// without the lock, so host calls of other pods are not held up.
bool CapabilityFirewall::install_drivers(const std::string& pod_id, const std::vector<BusAssignment>& buses, const std::vector<RmtAssignment>& rmt,
                                         const BusAssignment* shared, std::string& out_error) {
    if ((buses.empty() || bus_install(pod_id, buses, out_error)) && (!shared || i2c_share(pod_id, *shared, out_error)) &&
        (rmt.empty() || rmt_install(pod_id, rmt, out_error))) {
        return true;
    }
    unregister_pod(pod_id);
    return false;
}

bool CapabilityFirewall::register_pod_locked(const std::string& pod_id, const models::JsonValue& doc, std::vector<BusAssignment>& out_buses,
                                             std::vector<RmtAssignment>& out_rmt, std::string& out_error, BusyResource& out_busy) {
    if (pod_records_.find(pod_id) != pod_records_.end()) {
        out_error = "Pod already registered in capability firewall: " + pod_id;
        return false;
    }

    DeviceGrant grant;
    models::PodVolume volume;
    uint32_t generic_gpio_count = 0;
    uint32_t generic_i2c_count = 0;
    uint32_t generic_uart_count = 0;
    uint32_t generic_adc_count = 0;
    std::map<std::string, std::string> bus_annotations;   // kube32.io/i2c-bus-N, kube32.io/uart-N, kube32.io/rmt-tx, kube32.io/rmt-rx
    std::string i2c_device_annotation;                    // kube32.io/i2c-device

    std::vector<uint32_t> claimed_gpios;
    std::vector<uint32_t> claimed_adcs;
    std::vector<uint32_t> claimed_i2cs;
    std::vector<uint32_t> claimed_uarts;

    auto cleanup_claimed = [&]() {
        for (uint32_t pin : claimed_gpios) {
            gpio_owners_[pin].clear();
            allocated_gpio_mask_ &= ~(1ULL << pin);
        }
        for (uint32_t ch : claimed_adcs) {
            adc1_owners_[ch].clear();
            allocated_adc1_mask_ &= ~(1U << ch);
        }
        for (uint32_t bus : claimed_i2cs) {
            i2c_owners_[bus].clear();
            allocated_i2c_mask_ &= ~(1U << bus);
        }
        for (uint32_t port : claimed_uarts) {
            uart_owners_[port].clear();
            allocated_uart_mask_ &= ~(1U << port);
        }
    };

    const models::JsonValue* meta = doc.get("metadata");
    if (meta && meta->is_object()) {
        const models::JsonValue* annotations = meta->get("annotations");
        if (annotations && annotations->is_object()) {
            std::string ipc_ann = annotations->get_string("kube32.io/ipc", "");
            if (ipc_ann == "true" || ipc_ann == "1") {
                grant.capabilities_mask |= KUBE32_CAP_IPC;
            }
            i2c_device_annotation = annotations->get_string(models::kAnnotationI2cDevice, "");
            for (const auto& kv : annotations->members()) {
                if ((kv.first.rfind("kube32.io/i2c-bus-", 0) == 0 || kv.first.rfind("kube32.io/uart-", 0) == 0 || kv.first == "kube32.io/rmt-tx" ||
                     kv.first == "kube32.io/rmt-rx") &&
                    kv.second.is_string()) {
                    bus_annotations[kv.first] = kv.second.string();
                }
            }
        }
    }

    const models::JsonValue* spec = doc.get("spec");
    if (spec && spec->is_object()) {
        const models::JsonValue* containers = spec->get("containers");
        if (containers && containers->is_array()) {
            for (const auto& c : containers->items()) {
                if (!c.is_object()) continue;
                const auto* req = models::grant_list(c);
                if (!req || !req->is_object()) continue;

                for (const auto& kv : req->members()) {
                    using Kind = models::PeripheralKind;
                    const auto& key = kv.first;
                    const auto claim = models::peripheral_key(key);
                    if (claim.kind == Kind::Invalid) {
                        cleanup_claimed();
                        if (key.rfind("esp32.io/uart-", 0) == 0 || key.rfind("esp.io/uart-", 0) == 0)
                            out_error = "Invalid UART port in " + key + " (UART0 is console; allowed 1, 2)";
                        else out_error = "Security Violation: invalid peripheral index in " + key;
                        return false;
                    }
                    if (claim.kind != Kind::Other) {
                        const auto amount = models::quantity(&kv.second);
                        if (!amount.valid || amount.fractional || amount.value > UINT32_MAX ||
                            ((claim.index >= 0 || claim.channel()) && amount.value > 1)) {
                            cleanup_claimed();
                            out_error = "Invalid " + key + (claim.channel() ? " (a pod claims one channel)" : " quantity");
                            return false;
                        }
                        if (!amount.value) continue;
                        if (claim.channel()) {
                            grant.capabilities_mask |= claim.kind == Kind::RmtTx ? KUBE32_CAP_RMT_TX : KUBE32_CAP_RMT_RX;
                            continue;
                        }
                        if (claim.index < 0) {
                            auto& count = claim.kind == Kind::Gpio ? generic_gpio_count : claim.kind == Kind::Adc ? generic_adc_count
                                        : claim.kind == Kind::I2c ? generic_i2c_count : generic_uart_count;
                            if (amount.value > UINT32_MAX - count) {
                                cleanup_claimed();
                                out_error = "Invalid " + key + " quantity";
                                return false;
                            }
                            count += static_cast<uint32_t>(amount.value);
                            continue;
                        }
                    }

                    // Additional device flags retain the legacy "true" spelling.
                    const std::string_view val_str = kv.second.is_string() ? std::string_view(kv.second.string())
                        : kv.second.is_number() && kv.second.number() == 1 ? "1" : "0";
                    if (claim.kind == Kind::Input) {
                        const uint32_t pin = claim.index;
                        const uint64_t bit = pin < 64 ? (1ULL << pin) : 0;
                        if (!bit || ((KUBE32_SAFE_GPIO_MASK | KUBE32_INPUT_GPIO_MASK | profile_.input_only_gpio_mask) & bit) == 0) {
                            cleanup_claimed();
                            out_error = "Security Violation: Pin GPIO " + std::to_string(pin) + " is reserved or unsafe.";
                            return false;
                        }
                        if ((profile_.reserved_gpio_mask & bit) != 0) {
                            cleanup_claimed();
                            out_error = "Security Violation: Pin GPIO " + std::to_string(pin) + " is used by the " + profile_.name + " board.";
                            return false;
                        }
                        if (!gpio_owners_[pin].empty() && gpio_owners_[pin] != pod_id) {
                            cleanup_claimed();
                            out_error = "Hardware Collision: GPIO " + std::to_string(pin) + " already claimed by " + gpio_owners_[pin];
                            return false;
                        }
                        grant.gpio_read_mask |= bit;
                        gpio_owners_[pin] = pod_id;
                        allocated_gpio_mask_ |= bit;
                        claimed_gpios.push_back(pin);
                    }
                    else if (claim.kind == Kind::Gpio) {
                        const uint32_t pin = claim.index;
                        if (pin >= 64 || (KUBE32_SAFE_GPIO_MASK & (1ULL << pin)) == 0) {
                            cleanup_claimed();
                            out_error = "Security Violation: Pin GPIO " + std::to_string(pin) + " is reserved or unsafe.";
                            return false;
                        }
                        if ((profile_.reserved_gpio_mask & (1ULL << pin)) != 0) {
                            cleanup_claimed();
                            out_error = "Security Violation: Pin GPIO " + std::to_string(pin) + " is used by the " + profile_.name + " board.";
                            return false;
                        }
                        if ((profile_.input_only_gpio_mask & (1ULL << pin)) != 0) {
                            cleanup_claimed();
                            out_error = "Security Violation: Pin GPIO " + std::to_string(pin) + " is input-only on the " + profile_.name +
                                        " board (request esp32.io/gpio-input-" + std::to_string(pin) + ").";
                            return false;
                        }
                        if (!gpio_owners_[pin].empty() && gpio_owners_[pin] != pod_id) {
                            cleanup_claimed();
                            out_error = "Hardware Collision: GPIO " + std::to_string(pin) + " already claimed by " + gpio_owners_[pin];
                            return false;
                        }
                        grant.gpio_read_mask |= (1ULL << pin);
                        grant.gpio_write_mask |= (1ULL << pin);
                        gpio_owners_[pin] = pod_id;
                        allocated_gpio_mask_ |= (1ULL << pin);
                        claimed_gpios.push_back(pin);
                    }
                    else if (claim.kind == Kind::Adc) {
                        const uint32_t ch = claim.index;
                        if (ch >= KUBE32_ADC1_CHANNELS) {
                            cleanup_claimed();
                            out_error = "Invalid ADC1 channel: " + std::to_string(ch) + " (Max " + std::to_string(KUBE32_ADC1_CHANNELS - 1) + ")";
                            return false;
                        }
                        if ((claimable_adc1_mask_locked() & (1U << ch)) == 0) {
                            cleanup_claimed();
                            out_error = "Security Violation: ADC1 channel " + std::to_string(ch) + " (GPIO " + std::to_string(adc1_channel_gpio(ch)) +
                                        ") is used by the " + profile_.name + " board.";
                            return false;
                        }
                        if (!adc1_owners_[ch].empty() && adc1_owners_[ch] != pod_id) {
                            cleanup_claimed();
                            out_error = "Hardware Collision: ADC1 channel " + std::to_string(ch) + " claimed by " + adc1_owners_[ch];
                            return false;
                        }
                        if (!reserve_adc_pad(ch, pod_id, claimed_gpios, out_error)) {
                            cleanup_claimed();
                            return false;
                        }
                        grant.adc1_channel_mask |= (1U << ch);
                        adc1_owners_[ch] = pod_id;
                        allocated_adc1_mask_ |= (1U << ch);
                        claimed_adcs.push_back(ch);
                    }
                    else if (claim.kind == Kind::I2c) {
                        const uint32_t bus = claim.index;
                        if (bus >= 8 || (KUBE32_CHIP_I2C_MASK & (1U << bus)) == 0) {
                            cleanup_claimed();
                            out_error = "Invalid I2C bus: " + std::to_string(bus) + " (the chip has " + std::to_string(__builtin_popcount(KUBE32_CHIP_I2C_MASK)) + " I2C buses)";
                            return false;
                        }
                        if ((profile_.i2c_bus_mask & (1U << bus)) == 0) {
                            cleanup_claimed();
                            out_error = "I2C bus " + std::to_string(bus) + " is not offered by the " + profile_.name + " board";
                            return false;
                        }
                        if (i2c_sharers_[bus] > 0 || i2c_shared_scans_[bus] > 0) {
                            cleanup_claimed();
                            out_busy = BusyResource::Bus;
                            out_error = "I2C bus " + std::to_string(bus) + " is shared by " + std::to_string(i2c_sharers_[bus]) +
                                        " device grant(s) (kube32.io/i2c-device): the pod claims it whole (esp32.io/i2c-bus-" +
                                        std::to_string(bus) + ") once they are released";
                            return false;
                        }
                        if (!i2c_owners_[bus].empty() && i2c_owners_[bus] != pod_id) {
                            cleanup_claimed();
                            out_error = "Hardware Collision: I2C bus " + std::to_string(bus) + " claimed by " + i2c_owners_[bus];
                            return false;
                        }
                        grant.i2c_bus_mask |= (1U << bus);
                        i2c_owners_[bus] = pod_id;
                        allocated_i2c_mask_ |= (1U << bus);
                        claimed_i2cs.push_back(bus);
                    }
                    else if (claim.kind == Kind::Uart) {
                        const uint32_t port = claim.index;
                        if ((profile_.uart_port_mask & (1U << port)) == 0) {
                            cleanup_claimed();
                            out_error = "UART" + std::to_string(port) + " is not offered by the " + profile_.name + " board";
                            return false;
                        }
                        if (!uart_owners_[port].empty() && uart_owners_[port] != pod_id) {
                            cleanup_claimed();
                            out_error = "Hardware Collision: UART " + std::to_string(port) + " claimed by " + uart_owners_[port];
                            return false;
                        }
                        grant.uart_port_mask |= (1U << port);
                        uart_owners_[port] = pod_id;
                        allocated_uart_mask_ |= (1U << port);
                        claimed_uarts.push_back(port);
                    }
                    // Virtual Channel IPC: "kube32.io/ipc" / "hardware.kube32.io/ipc": "1" or "true"
                    else if (key == "kube32.io/ipc" || key == "hardware.kube32.io/ipc") {
                        if (val_str == "1" || val_str == "true") {
                            grant.capabilities_mask |= KUBE32_CAP_IPC;
                        }
                    }
                    // On-board peripherals exposed as extended resources
                    else if (key == "hardware.kube32.io/tft-display") {
                        if (val_str != "0") grant.capabilities_mask |= KUBE32_CAP_DISPLAY;
                    }
                    else if (key == "hardware.kube32.io/keyboard") {
                        if (val_str != "0") grant.capabilities_mask |= KUBE32_CAP_KEYBOARD;
                    }
                    else if (key == "hardware.kube32.io/speaker") {
                        if (val_str != "0") grant.capabilities_mask |= KUBE32_CAP_SPEAKER;
                    }
                    else if (key == "hardware.kube32.io/microphone") {
                        if (val_str != "0") grant.capabilities_mask |= KUBE32_CAP_MICROPHONE;
                    }
                    else if (key == "hardware.kube32.io/touch") {
                        if (val_str != "0") grant.capabilities_mask |= KUBE32_CAP_TOUCH;
                    }
                    else if (key == "hardware.kube32.io/led") {
                        if (val_str != "0") grant.capabilities_mask |= KUBE32_CAP_LED;
                    }
                    else if (key == "hardware.kube32.io/camera") {
                        if (val_str != "0") grant.capabilities_mask |= KUBE32_CAP_CAMERA;
                    }
                    else if (key == "hardware.kube32.io/interact") {
                        if (val_str != "0") grant.capabilities_mask |= KUBE32_CAP_INTERACT;
                    }
                    else if (key == "hardware.kube32.io/imu") {
                        if (val_str != "0") grant.capabilities_mask |= KUBE32_CAP_IMU;
                    }
                    else if (key == "hardware.kube32.io/motor") {
                        if (val_str != "0") grant.capabilities_mask |= KUBE32_CAP_MOTOR;
                    }
                    else if (key == "hardware.kube32.io/qr-scanner") {
                        if (val_str != "0") grant.capabilities_mask |= KUBE32_CAP_QR_SCANNER;
                    }
                    else if (key == "hardware.kube32.io/chip-temp") {
                        if (val_str != "0") grant.capabilities_mask |= KUBE32_CAP_CHIP_TEMP;
                    }
                }
            }

            // securityContext.capabilities.add: [CHANNEL_IPC, DISPLAY, KEYBOARD, SPEAKER, MICROPHONE, TOUCH, LED, CAMERA, INTERACT, IMU, MOTOR, SD, SERVICE_CALL, CHIP_TEMP]
            for (const auto& c : containers->items()) {
                if (!c.is_object()) continue;
                const models::JsonValue* sc = c.get("securityContext");
                if (!sc || !sc->is_object()) continue;
                const models::JsonValue* caps = sc->get("capabilities");
                if (!caps || !caps->is_object()) continue;
                const models::JsonValue* add = caps->get("add");
                if (!add || !add->is_array()) continue;
                for (const auto& cap : add->items()) {
                    if (!cap.is_string()) continue;
                    const std::string& name = cap.string();
                    if (name == "CHANNEL_IPC" || name == "IPC") grant.capabilities_mask |= KUBE32_CAP_IPC;
                    else if (name == "DISPLAY" || name == "TFT_DISPLAY") grant.capabilities_mask |= KUBE32_CAP_DISPLAY;
                    else if (name == "KEYBOARD") grant.capabilities_mask |= KUBE32_CAP_KEYBOARD;
                    else if (name == "SPEAKER" || name == "AUDIO") grant.capabilities_mask |= KUBE32_CAP_SPEAKER;
                    else if (name == "MICROPHONE" || name == "MIC") grant.capabilities_mask |= KUBE32_CAP_MICROPHONE;
                    else if (name == "TOUCH") grant.capabilities_mask |= KUBE32_CAP_TOUCH;
                    else if (name == "LED") grant.capabilities_mask |= KUBE32_CAP_LED;
                    else if (name == "CAMERA") grant.capabilities_mask |= KUBE32_CAP_CAMERA;
                    else if (name == "INTERACT") grant.capabilities_mask |= KUBE32_CAP_INTERACT;
                    else if (name == "IMU") grant.capabilities_mask |= KUBE32_CAP_IMU;
                    else if (name == "MOTOR") grant.capabilities_mask |= KUBE32_CAP_MOTOR;
                    else if (name == "QR_SCANNER") grant.capabilities_mask |= KUBE32_CAP_QR_SCANNER;
                    else if (name == "SERVICE_CALL") grant.capabilities_mask |= KUBE32_CAP_SERVICE_CALL;
                    else if (name == "CHIP_TEMP") grant.capabilities_mask |= KUBE32_CAP_CHIP_TEMP;
                }
            }
        }

        if (auto why = models::parse_volume(*spec, volume); !why.empty()) {
            cleanup_claimed();
            out_error = std::move(why);
            return false;
        }
    }

    const auto slash = pod_id.find('/');
    if (!volume.claim.empty() && slash != std::string::npos && !models::valid_namespace_name(std::string_view(pod_id).substr(0, slash))) {
        cleanup_claimed();
        out_error = "Invalid namespace for volume claim";
        return false;
    }
    if (volume.requires_card && volume.claim.empty()) {
        cleanup_claimed();
        out_error = "hardware.kube32.io/sd requested but spec.volumes names no kube32.io/sd claim";
        return false;
    }
    VolumeGrant mount;
    mount.read_only = volume.read_only;
    if (volume.requires_card) mount.required = StorageMedium::SdCard;
    if (volume.managed()) {
        mount.uid = models::volume_annotation(doc, models::kClaimUid);
        const auto medium = models::volume_annotation(doc, models::kClaimMedium);
        const auto access = models::volume_annotation(doc, models::kClaimAccess);
        const auto* meta = doc.get("metadata");
        const auto* annotations = meta ? meta->get("annotations") : nullptr;
        const auto capacity = models::quantity(annotations ? annotations->get(models::kClaimCapacity) : nullptr);
        mount.exclusive = access == "ReadWriteOncePod";
        mount.capacity = capacity.value;
        if (mount.uid.size() != 36 || mount.uid.find_first_not_of("0123456789abcdef-") != std::string::npos ||
            (!mount.exclusive && access != "ReadWriteOnce") || !capacity.valid || capacity.fractional || !mount.capacity ||
            (medium != "sd" && medium != "flash") || (volume.requires_card && medium != "sd")) {
            cleanup_claimed();
            out_error = "The volume has no valid binding on this node";
            return false;
        }
        // Forced deletion releases the API object before the old Wasm task
        // has necessarily stopped. Keep its exclusive mount until teardown.
        for (const auto& entry : pod_records_) {
            const auto& active = entry.second->volume;
            if (active.uid != mount.uid || !(active.exclusive || mount.exclusive)) continue;
            cleanup_claimed();
            out_busy = BusyResource::Volume;
            out_error = "ReadWriteOncePod volume is still mounted by " + entry.first;
            return false;
        }
        mount.required = medium == "sd" ? StorageMedium::SdCard : StorageMedium::InternalFlash;
    }
    // A volume lives on the node's storage root; kube32.io/sd volumes and
    // hardware.kube32.io/sd requests insist on the card
    if (!volume.claim.empty()) grant.capabilities_mask |= KUBE32_CAP_SD;

    // Buses first, then their pins, then pins handed out by count: a bus's
    // default pins must not go to the same pod as plain GPIOs.
    if (generic_i2c_count > 0 && !allocate_generic_i2c(generic_i2c_count, grant, pod_id, claimed_i2cs, out_error)) {
        cleanup_claimed();
        return false;
    }
    if (generic_uart_count > 0 && !allocate_generic_uart(generic_uart_count, grant, pod_id, claimed_uarts, out_error)) {
        cleanup_claimed();
        return false;
    }
    std::vector<BusAssignment> buses;
    if (!claim_bus_pins(pod_id, grant, bus_annotations, buses, claimed_gpios, out_error)) {
        cleanup_claimed();
        return false;
    }
    std::vector<RmtAssignment> rmt;
    if (!claim_rmt_pins(pod_id, grant, bus_annotations, rmt, claimed_gpios, out_error)) {
        cleanup_claimed();
        return false;
    }
    // Allocate ADC-capable pads before less constrained digital pins.
    if (generic_adc_count > 0 && !allocate_generic_adc(generic_adc_count, grant, pod_id, claimed_adcs, claimed_gpios, out_error)) {
        cleanup_claimed();
        return false;
    }
    if (generic_gpio_count > 0 && !allocate_generic_gpios(generic_gpio_count, grant, pod_id, claimed_gpios, out_error)) {
        cleanup_claimed();
        return false;
    }
    // Last, so nothing after it can fail: the device grant joins its bus
    models::I2cLocation i2c_device;
    if (!i2c_device_annotation.empty() && !claim_i2c_device(pod_id, i2c_device_annotation, grant, i2c_device, out_error, out_busy)) {
        cleanup_claimed();
        return false;
    }

    // A pod that follows its hardware holds the devices it lists that this
    // node has; on another node, those that one has
    const uint32_t listed_devices = grant.capabilities_mask & models::kFollowedDevices;
    const bool follows = models::follows_hardware(doc);
    if (follows) grant.capabilities_mask &= ~(listed_devices & ~(profile_.onboard_devices | (profile_.chip_temp ? KUBE32_CAP_CHIP_TEMP : 0)));

    auto record = std::make_shared<PodSecurityRecord>();
    record->pod_id = pod_id;
    record->grant = grant;
    record->listed_devices = listed_devices;
    record->follows_hardware = follows;
    record->action = SecurityAction::LogAndDeny;
    record->violation_count.store(0, std::memory_order_relaxed);
    mount.claim = std::move(volume.claim);
    record->volume = std::move(mount);
    record->buses = buses;
    record->rmt = rmt;
    record->has_i2c_device = !i2c_device_annotation.empty();
    record->i2c_device = i2c_device;
    pod_records_[pod_id] = std::move(record);
    generation_.fetch_add(1, std::memory_order_release);
    out_buses = std::move(buses);
    out_rmt = std::move(rmt);

    return true;
}

bool CapabilityFirewall::valid_sd_claim(const std::string& claim) {
    return models::valid_volume_claim(claim);
}

bool CapabilityFirewall::volume_needs_card(const std::string& pod_id) const {
    osal::LockGuard guard(mutex_);
    auto it = pod_records_.find(pod_id);
    return it != pod_records_.end() && it->second->volume.required == StorageMedium::SdCard;
}

std::string CapabilityFirewall::sd_claim(const std::string& pod_id) const {
    osal::LockGuard guard(mutex_);
    auto it = pod_records_.find(pod_id);
    if (it == pod_records_.end() || !it->second->grant.has_capability(KUBE32_CAP_SD)) return std::string();
    return it->second->volume.claim;
}

VolumeGrant CapabilityFirewall::volume_grant(const std::string& pod_id) const {
    osal::LockGuard guard(mutex_);
    auto it = pod_records_.find(pod_id);
    if (it == pod_records_.end() || !it->second->grant.has_capability(KUBE32_CAP_SD)) return {};
    return it->second->volume;
}

bool CapabilityFirewall::grant_capabilities(const std::string& pod_id, const DeviceGrant& grant, std::string& out_error) {
    std::vector<BusAssignment> buses;
    std::vector<RmtAssignment> rmt;
    begin_admission();
    bool ok;
    {
        osal::LockGuard guard(mutex_);
        ok = grant_capabilities_locked(pod_id, grant, buses, rmt, out_error);
    }
    end_admission();
    return ok && install_drivers(pod_id, buses, rmt, nullptr, out_error);
}

bool CapabilityFirewall::grant_capabilities_locked(const std::string& pod_id, const DeviceGrant& grant, std::vector<BusAssignment>& out_buses,
                                                   std::vector<RmtAssignment>& out_rmt, std::string& out_error) {
    if (pod_records_.find(pod_id) != pod_records_.end()) {
        out_error = "Pod already registered in capability firewall: " + pod_id;
        return false;
    }

    // Validate GPIO mask against safety mask and collisions
    uint64_t combined_gpio = grant.gpio_read_mask | grant.gpio_write_mask;
    if ((combined_gpio & ~claimable_gpio_mask_locked()) != 0) {
        out_error = "Security Violation: Requested GPIOs contain reserved pins";
        return false;
    }

    std::vector<uint32_t> claimed_gpios;
    for (uint32_t pin = 0; pin < 64; ++pin) {
        if ((combined_gpio & (1ULL << pin)) != 0) {
            if (!gpio_owners_[pin].empty() && gpio_owners_[pin] != pod_id) {
                for (uint32_t p : claimed_gpios) {
                    gpio_owners_[p].clear();
                    allocated_gpio_mask_ &= ~(1ULL << p);
                }
                out_error = "Hardware Collision: GPIO " + std::to_string(pin) + " already claimed by " + gpio_owners_[pin];
                return false;
            }
            gpio_owners_[pin] = pod_id;
            allocated_gpio_mask_ |= (1ULL << pin);
            claimed_gpios.push_back(pin);
        }
    }

    std::vector<uint32_t> claimed_adcs;
    for (uint32_t ch = 0; ch < 16; ++ch) {
        if ((grant.adc1_channel_mask & (1U << ch)) != 0) {
            if (ch >= KUBE32_ADC1_CHANNELS || (claimable_adc1_mask_locked() & (1U << ch)) == 0 ||
                (!adc1_owners_[ch].empty() && adc1_owners_[ch] != pod_id) ||
                !reserve_adc_pad(ch, pod_id, claimed_gpios, out_error)) {
                for (uint32_t p : claimed_gpios) {
                    gpio_owners_[p].clear();
                    allocated_gpio_mask_ &= ~(1ULL << p);
                }
                for (uint32_t c : claimed_adcs) {
                    adc1_owners_[c].clear();
                    allocated_adc1_mask_ &= ~(1U << c);
                }
                out_error = "Hardware Collision: ADC1 channel " + std::to_string(ch);
                return false;
            }
            adc1_owners_[ch] = pod_id;
            allocated_adc1_mask_ |= (1U << ch);
            claimed_adcs.push_back(ch);
        }
    }

    std::vector<uint32_t> claimed_i2cs;
    for (uint32_t b = 0; b < 8; ++b) {
        if ((grant.i2c_bus_mask & (1U << b)) != 0) {
            if (b >= 2 || (profile_.i2c_bus_mask & (1U << b)) == 0 || (!i2c_owners_[b].empty() && i2c_owners_[b] != pod_id) ||
                i2c_sharers_[b] > 0 || i2c_shared_scans_[b] > 0) {
                for (uint32_t p : claimed_gpios) {
                    gpio_owners_[p].clear();
                    allocated_gpio_mask_ &= ~(1ULL << p);
                }
                for (uint32_t c : claimed_adcs) {
                    adc1_owners_[c].clear();
                    allocated_adc1_mask_ &= ~(1U << c);
                }
                for (uint32_t bus : claimed_i2cs) {
                    i2c_owners_[bus].clear();
                    allocated_i2c_mask_ &= ~(1U << bus);
                }
                out_error = "Hardware Collision: I2C bus " + std::to_string(b);
                return false;
            }
            i2c_owners_[b] = pod_id;
            allocated_i2c_mask_ |= (1U << b);
            claimed_i2cs.push_back(b);
        }
    }

    std::vector<uint32_t> claimed_uarts;
    for (uint32_t u = 0; u < 8; ++u) {
        if ((grant.uart_port_mask & (1U << u)) != 0) {
            if (u == 0 || u > 2 || (profile_.uart_port_mask & (1U << u)) == 0 || (!uart_owners_[u].empty() && uart_owners_[u] != pod_id)) {
                for (uint32_t p : claimed_gpios) {
                    gpio_owners_[p].clear();
                    allocated_gpio_mask_ &= ~(1ULL << p);
                }
                for (uint32_t c : claimed_adcs) {
                    adc1_owners_[c].clear();
                    allocated_adc1_mask_ &= ~(1U << c);
                }
                for (uint32_t bus : claimed_i2cs) {
                    i2c_owners_[bus].clear();
                    allocated_i2c_mask_ &= ~(1U << bus);
                }
                for (uint32_t port : claimed_uarts) {
                    uart_owners_[port].clear();
                    allocated_uart_mask_ &= ~(1U << port);
                }
                out_error = "Hardware Collision: UART port " + std::to_string(u);
                return false;
            }
            uart_owners_[u] = pod_id;
            allocated_uart_mask_ |= (1U << u);
            claimed_uarts.push_back(u);
        }
    }

    // Granted buses and RMT channels run on the board's default pins
    std::vector<BusAssignment> buses;
    std::vector<RmtAssignment> rmt;
    std::vector<uint32_t> bus_pins;
    if (!claim_bus_pins(pod_id, grant, {}, buses, bus_pins, out_error) || !claim_rmt_pins(pod_id, grant, {}, rmt, bus_pins, out_error)) {
        for (uint32_t p : claimed_gpios) { gpio_owners_[p].clear(); allocated_gpio_mask_ &= ~(1ULL << p); }
        for (uint32_t p : bus_pins) { gpio_owners_[p].clear(); allocated_gpio_mask_ &= ~(1ULL << p); }
        for (uint32_t c : claimed_adcs) { adc1_owners_[c].clear(); allocated_adc1_mask_ &= ~(1U << c); }
        for (uint32_t b : claimed_i2cs) { i2c_owners_[b].clear(); allocated_i2c_mask_ &= ~(1U << b); }
        for (uint32_t u : claimed_uarts) { uart_owners_[u].clear(); allocated_uart_mask_ &= ~(1U << u); }
        return false;
    }

    auto record = std::make_shared<PodSecurityRecord>();
    record->pod_id = pod_id;
    record->grant = grant;
    record->action = SecurityAction::LogAndDeny;
    record->violation_count.store(0, std::memory_order_relaxed);
    record->buses = buses;
    record->rmt = rmt;
    pod_records_[pod_id] = std::move(record);
    generation_.fetch_add(1, std::memory_order_release);
    out_buses = std::move(buses);
    out_rmt = std::move(rmt);
    return true;
}

bool CapabilityFirewall::claim_pin(const std::string& pod_id, uint32_t pin, const std::string& what, uint64_t also_allowed,
                                   std::vector<uint32_t>& out_claimed_pins, std::string& out_error) {
    const bool offered = pin < 64 && (also_allowed & (1ULL << pin)) != 0;
    if (!offered && (pin >= 64 || (KUBE32_SAFE_GPIO_MASK & (1ULL << pin)) == 0)) {
        out_error = "Security Violation: Pin GPIO " + std::to_string(pin) + " (" + what + ") is reserved or unsafe.";
        return false;
    }
    if (!offered && ((profile_.reserved_gpio_mask | profile_.input_only_gpio_mask) & (1ULL << pin)) != 0) {
        out_error = "Security Violation: Pin GPIO " + std::to_string(pin) + " (" + what + ") is used by the " + profile_.name + " board.";
        return false;
    }
    if (!gpio_owners_[pin].empty()) {
        out_error = gpio_owners_[pin] == pod_id ? "GPIO " + std::to_string(pin) + " (" + what + ") is claimed twice by the pod"
                                                : "Hardware Collision: GPIO " + std::to_string(pin) + " (" + what + ") already claimed by " + gpio_owners_[pin];
        return false;
    }
    gpio_owners_[pin] = pod_id;
    allocated_gpio_mask_ |= (1ULL << pin);
    out_claimed_pins.push_back(pin);
    return true;
}

bool CapabilityFirewall::claim_bus_pins(const std::string& pod_id, const DeviceGrant& grant, const std::map<std::string, std::string>& annotations,
                                        std::vector<BusAssignment>& out_buses, std::vector<uint32_t>& out_claimed_pins, std::string& out_error) {
    struct Kind {
        BusKind kind;
        uint8_t mask;
        uint32_t first, last;
        const char* name;          // "I2C", "UART"
        const char* annotation;    // "kube32.io/i2c-bus-", "kube32.io/uart-"
        const char* pin_a;         // "sda", "tx"
        const char* pin_b;         // "scl", "rx"
        const char* speed;         // "hz", "baud"
        uint32_t speed_default, speed_min, speed_max;
        const BusPins* defaults;
    };
    const Kind kinds[] = {
        {BusKind::I2c, grant.i2c_bus_mask, 0, 1, "I2C", "kube32.io/i2c-bus-", "sda", "scl", "hz", kDefaultI2cHz, 1000, 1000000, profile_.i2c_pins},
        {BusKind::Uart, grant.uart_port_mask, 1, 2, "UART", "kube32.io/uart-", "tx", "rx", "baud", kDefaultUartBaud, 300, 5000000, profile_.uart_pins},
    };
    for (const Kind& k : kinds) {
        for (uint32_t n = k.first; n <= k.last; ++n) {
            if ((k.mask & (1U << n)) == 0) continue;
            const std::string label = std::string(k.name) + std::to_string(n);
            const std::string key = k.annotation + std::to_string(n);
            BusAssignment b;
            b.kind = k.kind;
            b.index = static_cast<uint8_t>(n);
            b.speed = k.speed_default;
            auto it = annotations.find(key);
            if (k.kind == BusKind::I2c && (profile_.i2c_fixed_mask & (1U << n)) != 0) {
                // The board set the bus's pins and speed: nothing to claim or choose
                if (it != annotations.end()) {
                    out_error = label + " runs on the " + profile_.name + " board's own pins and speed: annotation " + key + " cannot set them";
                    return false;
                }
                b.pin_a = b.pin_b = kBoardWiredPin;
                out_buses.push_back(b);
                continue;
            }
            int32_t pa = k.defaults[n].a, pb = k.defaults[n].b;
            if (it != annotations.end()) {
                std::map<std::string, uint32_t> v;
                if (!models::parse_bus_spec(it->second, v) || !v.count(k.pin_a) || !v.count(k.pin_b)) {
                    out_error = "Invalid " + key + " \"" + it->second + "\" (want \"" + k.pin_a + "=<pin>," + k.pin_b + "=<pin>[," + k.speed + "=<n>]\")";
                    return false;
                }
                for (const auto& kv : v) {
                    if (kv.first != k.pin_a && kv.first != k.pin_b && kv.first != k.speed) {
                        out_error = "Invalid " + key + ": unknown setting \"" + kv.first + "\"";
                        return false;
                    }
                }
                pa = static_cast<int32_t>(v[k.pin_a]);
                pb = static_cast<int32_t>(v[k.pin_b]);
                if (v.count(k.speed)) b.speed = v[k.speed];
                if (b.speed < k.speed_min || b.speed > k.speed_max) {
                    out_error = "Invalid " + key + ": " + k.speed + " must be " + std::to_string(k.speed_min) + ".." + std::to_string(k.speed_max);
                    return false;
                }
            } else if (pa < 0 || pb < 0) {
                out_error = label + " has no default pins on the " + profile_.name + " board: set annotation " + key + ": \"" + k.pin_a + "=<pin>," +
                            k.pin_b + "=<pin>\"";
                return false;
            }
            if (pa == pb) {
                out_error = "Invalid " + key + ": " + k.pin_a + " and " + k.pin_b + " are the same pin";
                return false;
            }
            if (!claim_pin(pod_id, static_cast<uint32_t>(pa), label + " " + k.pin_a, 0, out_claimed_pins, out_error) ||
                !claim_pin(pod_id, static_cast<uint32_t>(pb), label + " " + k.pin_b, 0, out_claimed_pins, out_error)) {
                return false;
            }
            b.pin_a = static_cast<uint8_t>(pa);
            b.pin_b = static_cast<uint8_t>(pb);
            out_buses.push_back(b);
        }
    }
    return true;
}

bool CapabilityFirewall::claim_rmt_pins(const std::string& pod_id, const DeviceGrant& grant, const std::map<std::string, std::string>& annotations,
                                        std::vector<RmtAssignment>& out_rmt, std::vector<uint32_t>& out_claimed_pins, std::string& out_error) {
    for (RmtDir dir : {RmtDir::Tx, RmtDir::Rx}) {
        const bool tx = dir == RmtDir::Tx;
        if (!grant.has_capability(tx ? KUBE32_CAP_RMT_TX : KUBE32_CAP_RMT_RX)) continue;
        const std::string label = tx ? "RMT TX" : "RMT RX";
        const std::string key = tx ? "kube32.io/rmt-tx" : "kube32.io/rmt-rx";
        // The board's own transmitter or receiver: no pin to claim or choose
        const bool fixed = (profile_.rmt_fixed_mask & rmt_dir_bit(dir)) != 0;
        const char* want = tx ? (fixed ? "[carrier=<Hz>][,duty=<percent>]" : "pin=<n>[,carrier=<Hz>][,duty=<percent>]")
                              : (fixed ? "[active=low|high][,idle_us=<n>]" : "pin=<n>[,active=low|high][,idle_us=<n>]");
        if (allocated_rmt_count_locked(dir) >= claimable_rmt_count_locked(dir)) {
            out_error = "Insufficient allocatable " + label + " channels: requested 1, available 0";
            return false;
        }
        RmtAssignment a;
        a.dir = dir;
        a.carrier_hz = kRmtDefaultCarrierHz;
        a.duty_pct = kRmtDefaultDutyPct;
        a.active_low = true;
        a.idle_us = kRmtDefaultIdleUs;
        int32_t pin = fixed ? kBoardWiredPin : tx ? profile_.rmt_tx_default_pin : profile_.rmt_rx_default_pin;
        auto it = annotations.find(key);
        if (it != annotations.end()) {
            std::map<std::string, std::string> v;
            uint32_t n = 0;
            const bool parsed = models::parse_settings(it->second, v);
            if (parsed && fixed && v.count("pin")) {
                out_error = label + " runs on the " + profile_.name + (tx ? " board's own transmitter" : " board's own receiver") + ": annotation " +
                            key + " cannot set a pin";
                return false;
            }
            if (!parsed || (!fixed && (!v.count("pin") || !models::parse_setting_uint(v["pin"], n)))) {
                out_error = "Invalid " + key + " \"" + it->second + "\" (want \"" + want + "\")";
                return false;
            }
            if (!fixed) pin = static_cast<int32_t>(n < 64 ? n : 64);
            for (const auto& kv : v) {
                const std::string& name = kv.first;
                if (name == "pin") continue;
                if (tx && name == "carrier") {
                    if (!models::parse_setting_uint(kv.second, n) || (n != 0 && (n < kRmtMinCarrierHz || n > kRmtMaxCarrierHz))) {
                        out_error = "Invalid " + key + ": carrier must be 0 (off) or " + std::to_string(kRmtMinCarrierHz) + ".." +
                                    std::to_string(kRmtMaxCarrierHz) + " Hz";
                        return false;
                    }
                    a.carrier_hz = n;
                } else if (tx && name == "duty") {
                    if (!models::parse_setting_uint(kv.second, n) || n < 1 || n > 99) {
                        out_error = "Invalid " + key + ": duty must be 1..99 percent";
                        return false;
                    }
                    a.duty_pct = static_cast<uint8_t>(n);
                } else if (!tx && name == "active") {
                    if (kv.second != "low" && kv.second != "high") {
                        out_error = "Invalid " + key + ": active must be low or high";
                        return false;
                    }
                    a.active_low = kv.second == "low";
                } else if (!tx && name == "idle_us") {
                    if (!models::parse_setting_uint(kv.second, n) || n < kRmtMinIdleUs || n > kRmtMaxIdleUs) {
                        out_error = "Invalid " + key + ": idle_us must be " + std::to_string(kRmtMinIdleUs) + ".." + std::to_string(kRmtMaxIdleUs);
                        return false;
                    }
                    a.idle_us = n;
                } else {
                    out_error = "Invalid " + key + ": unknown setting \"" + name + "\"";
                    return false;
                }
            }
        } else if (pin < 0) {
            out_error = label + " has no default pin on the " + profile_.name + " board: set annotation " + key + ": \"pin=<n>\"";
            return false;
        }
        if (!fixed && !claim_pin(pod_id, static_cast<uint32_t>(pin), label, tx ? profile_.rmt_tx_pin_mask : 0, out_claimed_pins, out_error)) {
            return false;
        }
        a.pin = static_cast<uint8_t>(pin);
        out_rmt.push_back(a);
    }
    return true;
}

bool CapabilityFirewall::allocate_generic_uart(uint32_t count, DeviceGrant& grant, const std::string& pod_id, std::vector<uint32_t>& out_claimed, std::string& out_error) {
    std::vector<uint32_t> ports;
    for (uint32_t port = 1; port <= 2 && ports.size() < count; ++port) {
        if ((profile_.uart_port_mask & (1U << port)) == 0 || !uart_owners_[port].empty()) continue;
        ports.push_back(port);
    }
    if (ports.size() < count) {
        out_error = "Insufficient allocatable UART ports: requested " + std::to_string(count) + ", available " + std::to_string(ports.size());
        return false;
    }
    for (uint32_t port : ports) {
        grant.uart_port_mask |= (1U << port);
        uart_owners_[port] = pod_id;
        allocated_uart_mask_ |= (1U << port);
        out_claimed.push_back(port);
    }
    return true;
}

uint8_t CapabilityFirewall::claimable_uart_mask() const {
    osal::LockGuard guard(mutex_);
    return profile_.uart_port_mask;
}

std::vector<BusAssignment> CapabilityFirewall::pod_buses(const std::string& pod_id) const {
    osal::LockGuard guard(mutex_);
    auto it = pod_records_.find(pod_id);
    return it == pod_records_.end() ? std::vector<BusAssignment>() : it->second->buses;
}

std::vector<RmtAssignment> CapabilityFirewall::pod_rmt(const std::string& pod_id) const {
    osal::LockGuard guard(mutex_);
    auto it = pod_records_.find(pod_id);
    return it == pod_records_.end() ? std::vector<RmtAssignment>() : it->second->rmt;
}

void CapabilityFirewall::unregister_pod(const std::string& pod_id) {
    // The drivers go before the pins are free for anyone else
    bus_release(pod_id);
    rmt_release(pod_id);
    osal::LockGuard guard(mutex_);
    auto rec = pod_records_.find(pod_id);
    if (rec != pod_records_.end()) {
        if (rec->second->has_i2c_device) {
            const uint8_t bus = rec->second->i2c_device.bus;
            if (i2c_sharers_[bus] > 0) --i2c_sharers_[bus];
            release_shared_i2c_locked(bus);
        }
        pod_records_.erase(rec);
        generation_.fetch_add(1, std::memory_order_release);
    }
    for (size_t i = 0; i < gpio_owners_.size(); ++i) {
        if (gpio_owners_[i] == pod_id) {
            gpio_owners_[i].clear();
            allocated_gpio_mask_ &= ~(1ULL << i);
        }
    }
    for (size_t i = 0; i < adc1_owners_.size(); ++i) {
        if (adc1_owners_[i] == pod_id) {
            adc1_owners_[i].clear();
            allocated_adc1_mask_ &= ~(1U << i);
        }
    }
    for (size_t i = 0; i < i2c_owners_.size(); ++i) {
        if (i2c_owners_[i] == pod_id) {
            i2c_owners_[i].clear();
            allocated_i2c_mask_ &= ~(1U << i);
        }
    }
    for (size_t i = 0; i < uart_owners_.size(); ++i) {
        if (uart_owners_[i] == pod_id) {
            uart_owners_[i].clear();
            allocated_uart_mask_ &= ~(1U << i);
        }
    }
}

bool CapabilityFirewall::is_permitted(const PodSecurityRecord& rec, PeripheralType type, uint32_t pin_or_port, AccessMode mode) {
    const DeviceGrant& grant = rec.grant;
    switch (type) {
        case PeripheralType::GPIO:
            return grant.is_gpio_permitted(pin_or_port, mode);
        case PeripheralType::ADC1:
            return grant.is_adc1_permitted(pin_or_port);
        case PeripheralType::I2C:
            return grant.is_i2c_permitted(pin_or_port);
        case PeripheralType::UART:
            return grant.is_uart_permitted(pin_or_port);
        case PeripheralType::IPC:
            return grant.is_ipc_permitted();
        case PeripheralType::Display:
            return grant.has_capability(KUBE32_CAP_DISPLAY);
        case PeripheralType::Keyboard:
            return grant.has_capability(KUBE32_CAP_KEYBOARD);
        case PeripheralType::Speaker:
            return grant.has_capability(KUBE32_CAP_SPEAKER);
        case PeripheralType::Microphone:
            return grant.has_capability(KUBE32_CAP_MICROPHONE);
        case PeripheralType::Touch:
            return grant.has_capability(KUBE32_CAP_TOUCH);
        case PeripheralType::Led:
            return grant.has_capability(KUBE32_CAP_LED);
        case PeripheralType::Camera:
            return grant.has_capability(KUBE32_CAP_CAMERA);
        case PeripheralType::Interact:
            return grant.has_capability(KUBE32_CAP_INTERACT);
        case PeripheralType::Imu:
            return grant.has_capability(KUBE32_CAP_IMU);
        case PeripheralType::Motor:
            return grant.has_capability(KUBE32_CAP_MOTOR);
        case PeripheralType::QrScanner:
            return grant.has_capability(KUBE32_CAP_QR_SCANNER);
        case PeripheralType::SdCard:
            return grant.has_capability(KUBE32_CAP_SD) && (!rec.volume.read_only || mode == AccessMode::Read);
        case PeripheralType::ServiceCall:
            return grant.has_capability(KUBE32_CAP_SERVICE_CALL);
        case PeripheralType::RmtTx:
            return grant.has_capability(KUBE32_CAP_RMT_TX);
        case PeripheralType::RmtRx:
            return grant.has_capability(KUBE32_CAP_RMT_RX);
        case PeripheralType::ChipTemp:
            return grant.has_capability(KUBE32_CAP_CHIP_TEMP);
    }
    return false;
}

void CapabilityFirewall::refresh_handle(std::string_view pod_id, FastPodHandle& handle) const {
    osal::LockGuard guard(mutex_);
    handle.generation = generation_.load(std::memory_order_acquire);
    auto it = pod_records_.find(pod_id);
    handle.record = (it != pod_records_.end()) ? it->second : nullptr;
}

bool CapabilityFirewall::check_permission_fast(std::string_view pod_id, FastPodHandle& handle, PeripheralType type, uint32_t pin_or_port, AccessMode mode) {
    if (handle.generation != generation_.load(std::memory_order_acquire)) {
        refresh_handle(pod_id, handle);
    }
    if (!handle.record) {
        log_violation(pod_id, type, pin_or_port, mode);
        return false;
    }
    if (is_permitted(*handle.record, type, pin_or_port, mode)) {
        return true;
    }
    handle.record->violation_count.fetch_add(1, std::memory_order_relaxed);
    log_violation(pod_id, type, pin_or_port, mode);
    return false;
}

I2cAccess CapabilityFirewall::check_i2c_fast(std::string_view pod_id, FastPodHandle& handle, uint32_t bus, uint32_t addr, AccessMode mode, models::I2cLocation& out_device) {
    if (handle.generation != generation_.load(std::memory_order_acquire)) {
        refresh_handle(pod_id, handle);
    }
    const bool reserved = is_i2c_reserved_fast(bus, addr);
    if (handle.record) {
        const PodSecurityRecord& r = *handle.record;
        if (r.grant.is_i2c_permitted(bus)) return reserved ? I2cAccess::Absent : I2cAccess::Bus;
        if (!reserved && r.has_i2c_device && r.i2c_device.bus == bus && r.i2c_device.address == addr) {
            out_device = r.i2c_device;
            return I2cAccess::Device;
        }
        handle.record->violation_count.fetch_add(1, std::memory_order_relaxed);
    }
    log_violation(pod_id, PeripheralType::I2C, bus, mode, static_cast<int32_t>(addr));
    return I2cAccess::Denied;
}

bool CapabilityFirewall::check_permission(std::string_view pod_id, PeripheralType type, uint32_t pin_or_port, AccessMode mode) {
    std::shared_ptr<PodSecurityRecord> rec;
    {
        osal::LockGuard guard(mutex_);
        auto it = pod_records_.find(pod_id);
        if (it != pod_records_.end()) rec = it->second;
    }
    if (!rec) {
        log_violation(pod_id, type, pin_or_port, mode);
        return false;
    }
    if (is_permitted(*rec, type, pin_or_port, mode)) {
        return true;
    }
    rec->violation_count.fetch_add(1, std::memory_order_relaxed);
    log_violation(pod_id, type, pin_or_port, mode);
    return false;
}

I2cAccess CapabilityFirewall::check_i2c(std::string_view pod_id, uint32_t bus, uint32_t addr, AccessMode mode, models::I2cLocation& out_device) {
    std::shared_ptr<PodSecurityRecord> rec;
    bool reserved = false;
    {
        osal::LockGuard guard(mutex_);
        auto it = pod_records_.find(pod_id);
        if (it != pod_records_.end()) rec = it->second;
        reserved = bus < 2 && addr < 128 && profile_.i2c_reserved[bus].test(addr);
    }
    if (rec) {
        const PodSecurityRecord& r = *rec;
        if (r.grant.is_i2c_permitted(bus)) return reserved ? I2cAccess::Absent : I2cAccess::Bus;
        // The granted address only: never the multiplexer, never a neighbour
        if (!reserved && r.has_i2c_device && r.i2c_device.bus == bus && r.i2c_device.address == addr) {
            out_device = r.i2c_device;
            return I2cAccess::Device;
        }
        rec->violation_count.fetch_add(1, std::memory_order_relaxed);
    }
    log_violation(pod_id, PeripheralType::I2C, bus, mode, static_cast<int32_t>(addr));
    return I2cAccess::Denied;
}

const PodSecurityRecord* CapabilityFirewall::get_pod_security_record(std::string_view pod_id) const {
    osal::LockGuard guard(mutex_);
    auto it = pod_records_.find(pod_id);
    if (it != pod_records_.end()) {
        return it->second.get();
    }
    return nullptr;
}

uint64_t CapabilityFirewall::get_allocated_gpio_mask() const {
    osal::LockGuard guard(mutex_);
    return allocated_gpio_mask_;
}

uint16_t CapabilityFirewall::get_allocated_adc1_mask() const {
    osal::LockGuard guard(mutex_);
    return allocated_adc1_mask_;
}

uint8_t CapabilityFirewall::get_allocated_i2c_mask() const {
    osal::LockGuard guard(mutex_);
    // A shared bus is not free for a pod to claim whole
    uint8_t shared = 0;
    for (uint8_t bus = 0; bus < 2; ++bus) {
        if (i2c_sharers_[bus] > 0) shared |= static_cast<uint8_t>(1U << bus);
    }
    return allocated_i2c_mask_ | shared;
}

uint8_t CapabilityFirewall::get_allocated_uart_mask() const {
    osal::LockGuard guard(mutex_);
    return allocated_uart_mask_;
}

void CapabilityFirewall::log_violation(std::string_view pod_id, PeripheralType type, uint32_t target, AccessMode mode, int32_t address) {
    // A denied hardware access is a real event worth seeing on the console;
    // bounded so a misbehaving pod cannot flood it.
    static std::atomic<int> logged{0};
    if (logged.load(std::memory_order_relaxed) >= 16) return;
    if (logged.fetch_add(1, std::memory_order_relaxed) >= 16) return;
    static const char* const names[] = {"gpio", "adc", "i2c", "uart", "ipc", "display", "keyboard", "speaker", "sd", "service-call", "rmt-tx", "rmt-rx", "chip-temp", "microphone", "touch", "led", "camera", "interact", "imu", "motor", "qr-scanner"};   // PeripheralType order
    unsigned ti = static_cast<unsigned>(type);
    char addr[16] = {};
    if (address >= 0) std::snprintf(addr, sizeof(addr), " address 0x%02x", static_cast<unsigned>(address) & 0xff);
    std::printf("[FIREWALL] denied %.*s: %s %u%s %s\n", static_cast<int>(pod_id.size()), pod_id.data(),
                ti < sizeof(names) / sizeof(names[0]) ? names[ti] : "peripheral",
                static_cast<unsigned>(target), addr, mode == AccessMode::Write ? "write" : "read");
}

} // namespace kube32::hal
