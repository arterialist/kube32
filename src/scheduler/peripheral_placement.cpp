#include "scheduler/peripheral_placement.hpp"
#include "models/resources.hpp"
#include "scheduler/scheduler.hpp"

#include <algorithm>

namespace kube32::scheduler {
namespace {

using Inventory = models::PeripheralInventory;
using Kind = models::PeripheralKind;

void add_count(uint32_t& count, uint64_t amount) {
    count += static_cast<uint32_t>(std::min<uint64_t>(UINT32_MAX - count, amount));
}

// The board allocates by count in ascending order. Bound the work by the
// width of the mask, including when a request exceeds the entire fleet.
template <class Mask>
bool take_first(Mask& available, uint32_t count, Mask& taken) {
    while (count && available) {
        const auto next = static_cast<Mask>(available & (0u - available));
        taken |= next;
        available &= ~next;
        --count;
    }
    return !count;
}

uint64_t bit(unsigned pin) {
    return pin < 64 ? 1ULL << pin : 0;
}

} // namespace

void PeripheralRequest::read(const models::JsonValue& pod, ResourceSpec& totals) {
    const auto* meta = pod.get("metadata");
    annotations = meta ? meta->get("annotations") : nullptr;
    if (const auto* grant = annotations ? annotations->get(models::kAnnotationI2cDevice) : nullptr) {
        std::string why;
        if (!grant->string().empty() && !models::parse_i2c_device_annotation(grant->string(), device, why)) invalid = true;
    }
    const auto* spec = pod.get("spec");
    const auto* containers = spec ? spec->get("containers") : nullptr;
    if (!containers) return;
    for (const auto& container : containers->items()) {
        const auto* list = models::grant_list(container);
        if (!list) continue;
        for (const auto& [name, value] : list->members()) {
            const auto key = models::peripheral_key(name);
            if (key.kind == Kind::Other) continue;
            const auto n = models::quantity(&value);
            if (key.kind == Kind::Invalid || !n.valid || n.fractional || n.value > UINT32_MAX ||
                ((key.index >= 0 || key.channel()) && n.value > 1)) {
                invalid = true;
                continue;
            }
            if (!n.value) continue;
            const auto mask = key.index < 0 ? 0 : bit(key.index);
            switch (key.kind) {
                case Kind::Gpio: if (mask) gpio |= mask; else add_count(any_gpio, n.value); break;
                case Kind::Input: input |= mask; break;
                case Kind::Adc: if (mask) adc |= mask; else add_count(any_adc, n.value); break;
                case Kind::I2c: if (mask) i2c |= mask; else add_count(any_i2c, n.value); break;
                case Kind::Uart: if (mask) uart |= mask; else add_count(any_uart, n.value); break;
                case Kind::RmtTx: rmt |= 1; break;
                case Kind::RmtRx: rmt |= 2; break;
                default: break;
            }
        }
    }
    totals.gpio_pins = any_gpio;
    add_count(totals.gpio_pins, __builtin_popcountll(gpio));
    totals.adc_channels = any_adc;
    add_count(totals.adc_channels, __builtin_popcount(adc));
    totals.i2c_buses = any_i2c;
    add_count(totals.i2c_buses, __builtin_popcount(i2c));
    totals.uart_ports = any_uart;
    add_count(totals.uart_ports, __builtin_popcount(uart));
    totals.rmt_tx_channels = rmt & 1;
    totals.rmt_rx_channels = rmt >> 1;
}

bool PeripheralRequest::empty() const {
    return !(gpio || input || adc || i2c || uart || rmt || any_gpio || any_adc || any_i2c || any_uart || device.address || invalid);
}

BoardPeripherals::BoardPeripherals(const models::JsonValue& node, const PeripheralRequest& incoming)
    : target_(incoming.device) {
    const auto* meta = node.get("metadata");
    const auto* ann = meta ? meta->get("annotations") : nullptr;
    const auto* report = ann ? ann->get(models::kFreePeripherals) : nullptr;
    if (report) {
        reported_ = true;
        invalid_ = !report->is_string() || !free_.decode(report->string());
    } else {
        // During a rolling firmware upgrade older boards report counts only.
        // Detect collisions with named claims without guessing their wiring.
        free_.gpio = UINT64_MAX;
        free_.adc = UINT16_MAX;
        free_.i2c = 3;
        free_.uart = 6;
    }
}

void BoardPeripherals::account(const PeripheralRequest& bound, bool reflected, ResourceSpec& additional) {
    if (invalid_ || bound.empty()) return;
    if (target_.address && target_ == bound.device) device_busy_ = true;
    const auto before = free_;
    reserve(bound, reflected, nullptr);
    if (reported_) {
        // A heartbeat may already include a named claim even when a later
        // Pod write made its resourceVersion newer. Charge only newly
        // occupied bits, including shared buses and pins used by drivers.
        additional.gpio_pins = __builtin_popcountll(before.gpio ^ free_.gpio);
        additional.adc_channels = __builtin_popcount(before.adc ^ free_.adc);
        additional.i2c_buses = __builtin_popcount(before.i2c ^ free_.i2c);
        additional.uart_ports = __builtin_popcount(before.uart ^ free_.uart);
    }
}

bool BoardPeripherals::fits(const PeripheralRequest& request, std::string& reason) const {
    if (invalid_ || request.invalid) {
        reason = invalid_ ? "node(s) reported invalid peripheral inventory" : "invalid peripheral request";
        return false;
    }
    if (device_busy_) {
        reason = "I2C device already reserved at " + models::i2c_location_text(target_);
        return false;
    }
    auto trial = *this;
    return trial.reserve(request, false, &reason);
}

bool BoardPeripherals::reserve(const PeripheralRequest& req, bool reflected, std::string* error) {
    // The live masks already exclude generic grants in the last heartbeat.
    // Named reservations are idempotent and always count, even while a Pod
    // is Pending or terminating. A stored Pod may predate the report.
    const bool allocate = reported_ && !reflected;
    auto fail = [&](const char* resource, int index = -1) {
        *error = std::string("Insufficient esp32.io/") + resource;
        if (index >= 0) *error += std::to_string(index);
        return false;
    };
    auto use_pads = [&](uint64_t mask) {
        free_.gpio &= ~mask;
        free_.input &= ~mask;
        free_.rmt_tx &= ~mask;
        for (unsigned ch = 0; ch < 16; ++ch) {
            if (mask & bit(free_.pins[Inventory::kAdc + ch])) free_.adc &= ~(1u << ch);
        }
    };
    const auto blocked = req.gpio & ~free_.gpio;
    if (error && blocked) return fail("gpio-", __builtin_ctzll(blocked));
    const auto unreadable = req.input & ~(free_.gpio | free_.input);
    if (error && unreadable) return fail("gpio-input-", __builtin_ctzll(unreadable));
    const unsigned denied = req.adc & ~free_.adc;
    if (error && denied) return fail("adc1-channel-", __builtin_ctz(denied));
    uint64_t pads = req.gpio | req.input;
    for (unsigned ch = 0; ch < 16; ++ch) if (req.adc & (1u << ch)) pads |= bit(free_.pins[Inventory::kAdc + ch]);
    free_.adc &= ~req.adc;
    use_pads(pads);

    auto route = [&](unsigned offset, const char* annotation, const char* a, const char* b, bool tx = false) {
        const auto* setting = annotation && req.annotations ? req.annotations->get(annotation) : nullptr;
        uint32_t first = free_.pins[offset];
        uint32_t second = b ? free_.pins[offset + 1] : Inventory::kAbsent;
        if (setting) {
            std::map<std::string, std::string> pairs;
            if (!models::parse_settings(setting->string(), pairs)) return false;
            if (first == Inventory::kFixed) return !b && !pairs.count("pin");
            if (!models::parse_setting_uint(pairs[a], first) || (b && !models::parse_setting_uint(pairs[b], second))) return false;
        } else if (first == Inventory::kFixed || !reported_) return true;
        const auto mask = bit(first) | bit(second);
        if (error && (!bit(first) || (b && (!bit(second) || first == second)) ||
                      (mask & ~(free_.gpio | (tx ? free_.rmt_tx : 0))))) return false;
        use_pads(mask);
        return true;
    };
    const unsigned no_i2c = req.i2c & ~free_.i2c;
    if (error && no_i2c) return fail("i2c-bus-", __builtin_ctz(no_i2c));
    free_.i2c &= ~req.i2c;
    auto buses = req.i2c;
    if (allocate && !take_first(free_.i2c, req.any_i2c, buses) && error) return fail("i2c");
    const unsigned no_uart = req.uart & ~free_.uart;
    if (error && no_uart) return fail("uart-", __builtin_ctz(no_uart));
    free_.uart &= ~req.uart;
    auto ports = req.uart;
    if (allocate && !take_first(free_.uart, req.any_uart, ports) && error) return fail("uart");
    for (unsigned n = 0; n < 2; ++n) {
        if ((buses & (1u << n)) && !route(Inventory::kI2c + 2 * n, n ? "kube32.io/i2c-bus-1" : "kube32.io/i2c-bus-0", "sda", "scl") && error)
            return fail("i2c-bus-", n);
        if ((ports & (2u << n)) && !route(Inventory::kUart + 2 * n, n ? "kube32.io/uart-2" : "kube32.io/uart-1", "tx", "rx") && error)
            return fail("uart-", n + 1);
    }
    if ((req.rmt & 1) && !route(Inventory::kRmt, "kube32.io/rmt-tx", "pin", nullptr, true) && error) return fail("rmt-tx");
    if ((req.rmt & 2) && !route(Inventory::kRmt + 1, "kube32.io/rmt-rx", "pin", nullptr) && error) return fail("rmt-rx");
    if (allocate && req.any_adc) {
        uint16_t selected = 0;
        if (!take_first(free_.adc, req.any_adc, selected) && error) return fail("adc");
        uint64_t pins = 0;
        for (unsigned ch = 0; ch < 16; ++ch) if (selected & (1u << ch)) pins |= bit(free_.pins[Inventory::kAdc + ch]);
        use_pads(pins);
    }
    if (allocate && req.any_gpio) {
        uint64_t selected = 0;
        if (!take_first(free_.gpio, req.any_gpio, selected) && error) return fail("gpio");
        use_pads(selected);
    }
    if (req.device.address) {
        const auto bus = req.device.bus;
        const auto mask = 1u << bus;
        if (!(free_.shared & mask)) {
            if (error && !(free_.i2c & mask)) return fail("i2c-bus-", bus);
            if (!route(Inventory::kI2c + 2 * bus, nullptr, "sda", "scl") && error) return fail("i2c-bus-", bus);
            free_.shared |= mask;
            free_.i2c &= ~mask;
        }
    }
    return true;
}

} // namespace kube32::scheduler
