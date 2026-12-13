#include "models/peripherals.hpp"
#include "models/resources.hpp"

#include <charconv>
#include <cctype>

namespace kube32::models {

PeripheralKey peripheral_key(std::string_view name) {
    using Kind = PeripheralKind;
    if (name.substr(0, 9) == "esp32.io/") name.remove_prefix(9);
    else if (name.substr(0, 7) == "esp.io/") name.remove_prefix(7);
    else return {};
    if (name == "gpio") return {Kind::Gpio};
    if (name == "adc") return {Kind::Adc};
    if (name == "i2c") return {Kind::I2c};
    if (name == "uart") return {Kind::Uart};
    if (name == "rmt-tx") return {Kind::RmtTx};
    if (name == "rmt-rx") return {Kind::RmtRx};
    static constexpr struct {
        std::string_view prefix;
        Kind kind;
        int first, last;
    } numbered[] = {{"gpio-input-", Kind::Input, 0, 63}, {"gpio-", Kind::Gpio, 0, 63},
                    {"adc1-channel-", Kind::Adc, 0, 15}, {"i2c-bus-", Kind::I2c, 0, 1},
                    {"uart-", Kind::Uart, 1, 2}};
    for (const auto& type : numbered) {
        if (name.substr(0, type.prefix.size()) != type.prefix) continue;
        name.remove_prefix(type.prefix.size());
        int index = 0;
        const auto end = name.data() + name.size();
        const auto r = std::from_chars(name.data(), end, index);
        if (name.empty() || name.front() == '-' || r.ec != std::errc{} || r.ptr != end ||
            index < type.first || index > type.last) return {Kind::Invalid};
        return {type.kind, index};
    }
    return {};
}

const JsonValue* grant_list(const JsonValue& container) {
    const auto* res = container.get("resources");
    if (!res) return nullptr;
    const auto* req = res->get("requests");
    return req && req->is_object() ? req : res->get("limits");
}

std::string validate_peripherals(const JsonValue& resources) {
    const auto* req = resources.get("requests");
    for (const char* field : {"requests", "limits"}) {
        const auto* list = resources.get(field);
        if (!list) continue;
        for (const auto& item : list->members()) {
            const auto key = peripheral_key(item.first);
            if (key.kind == PeripheralKind::Other) continue;
            auto error = [&](const char* detail) { return std::string(".") + field + "[" + item.first + "] " + detail; };
            if (key.kind == PeripheralKind::Invalid) return error("has an invalid peripheral index");
            const auto amount = quantity(&item.second);
            if (!amount.valid || amount.fractional || amount.value > UINT32_MAX)
                return error("must be a non-negative whole number");
            if ((key.index >= 0 || key.channel()) && amount.value > 1) return error("must be 0 or 1");
            for (const auto& prev : list->members()) {
                if (&prev == &item) break;
                if (peripheral_key(prev.first) == key) return error("duplicates another peripheral claim");
            }
            if (req && req->is_object() && list != req) {
                const JsonValue* requested = nullptr;
                for (const auto& r : req->members()) if (peripheral_key(r.first) == key) requested = &r.second;
                if (quantity(requested).value != amount.value)
                    return error("must have an equal request when a requests map is present");
            }
        }
    }
    return {};
}

// "sda=8,scl=9" or "pin=1,active=low" -> {name: value}, names in lower case;
// false when an item is not <name>=<value>.
bool parse_settings(const std::string& spec, std::map<std::string, std::string>& out) {
    auto trim = [](std::string v) {
        while (!v.empty() && (v.front() == ' ' || v.front() == '\t')) v.erase(v.begin());
        while (!v.empty() && (v.back() == ' ' || v.back() == '\t')) v.pop_back();
        return v;
    };
    size_t start = 0;
    while (start <= spec.size()) {
        size_t end = spec.find(',', start);
        if (end == std::string::npos) end = spec.size();
        std::string item = trim(spec.substr(start, end - start));
        start = end + 1;
        if (item.empty()) continue;
        size_t eq = item.find('=');
        if (eq == std::string::npos) return false;
        std::string key = trim(item.substr(0, eq));
        std::string val = trim(item.substr(eq + 1));
        if (key.empty() || val.empty()) return false;
        for (auto& c : key) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
        out[key] = val;
    }
    return true;
}

// A decimal number of at most 9 digits
bool parse_setting_uint(const std::string& val, uint32_t& out) {
    if (val.empty() || val.size() > 9) return false;
    const auto end = val.data() + val.size();
    const auto parsed = std::from_chars(val.data(), end, out);
    return parsed.ec == std::errc{} && parsed.ptr == end;
}

// "sda=8,scl=9,hz=400000" -> {sda: 8, scl: 9, hz: 400000}; false when an item
// is not <name>=<decimal number>.
bool parse_bus_spec(const std::string& spec, std::map<std::string, uint32_t>& out) {
    std::map<std::string, std::string> items;
    if (!parse_settings(spec, items)) return false;
    for (const auto& kv : items) {
        if (!parse_setting_uint(kv.second, out[kv.first])) return false;
    }
    return true;
}

size_t PeripheralInventory::encode(char (&out)[kEncodedBytes]) const {
    static_assert(kEncodedBytes >= 2 + 16 * 3 + 4 + 2 * 3 + 7 + 26 * 2);
    auto* p = out;
    *p++ = '1';
    *p++ = '/';
    auto mask = [&](auto value) {
        p = std::to_chars(p, out + sizeof(out), value, 16).ptr;
        *p++ = '/';
    };
    mask(gpio);
    mask(input);
    mask(rmt_tx);
    mask(adc);
    mask(i2c);
    mask(shared);
    mask(uart);
    constexpr char hex[] = "0123456789abcdef";
    for (const auto pin : pins) {
        *p++ = hex[pin >> 4];
        *p++ = hex[pin & 15];
    }
    return static_cast<size_t>(p - out);
}

bool PeripheralInventory::decode(std::string_view text) {
    if (text.size() > kEncodedBytes || text.substr(0, 2) != "1/") return false;
    text.remove_prefix(2);
    auto mask = [&](auto& value) {
        if (text.empty()) return false;
        const auto* end = text.data() + text.size();
        const auto r = std::from_chars(text.data(), end, value, 16);
        if (r.ec != std::errc{} || r.ptr == end || *r.ptr != '/') return false;
        text.remove_prefix(static_cast<size_t>(r.ptr + 1 - text.data()));
        return true;
    };
    if (!mask(gpio) || !mask(input) || !mask(rmt_tx) || !mask(adc) ||
        !mask(i2c) || !mask(shared) || !mask(uart) || text.size() != pins.size() * 2) return false;
    if ((i2c | shared) > 3 || (i2c & shared) || (uart & ~6u)) return false;
    for (auto& pin : pins) {
        const auto r = std::from_chars(text.data(), text.data() + 2, pin, 16);
        if (r.ec != std::errc{} || r.ptr != text.data() + 2 || (pin >= 64 && pin != kAbsent && pin != kFixed)) return false;
        text.remove_prefix(2);
    }
    return true;
}

} // namespace kube32::models
