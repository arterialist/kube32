#include "models/resources.hpp"
#include "models/peripherals.hpp"

#include <algorithm>
#include <cmath>

namespace kube32::models {
namespace {

bool digit(char c) { return c >= '0' && c <= '9'; }

// Move the decimal point for SI units and exponents. For binary suffixes
// multiply the decimal digits directly. No floating point, exceptions or
// heap allocation, even for very long inputs or quantities below one byte.
Quantity read_text(std::string_view s, int decimal_places = 0) {
    if (!s.empty() && s.front() == '+') s.remove_prefix(1);
    size_t integer = 0;
    while (integer < s.size() && digit(s[integer])) ++integer;
    const bool dot = integer < s.size() && s[integer] == '.';
    size_t end = integer + dot;
    while (end < s.size() && digit(s[end])) ++end;
    const size_t digits = end - dot;
    if (!digits) return {};
    const auto suffix = s.substr(end);
    int64_t point = static_cast<int64_t>(integer) + decimal_places;
    uint64_t scale = 1;
    if (suffix.size() == 2 && suffix[1] == 'i') {
        const auto unit = std::string_view("KMGTPE").find(suffix[0]);
        if (unit == std::string_view::npos) return {};
        scale <<= 10 * (unit + 1);
    } else if (suffix.size() == 1) {
        const auto unit = std::string_view("numkMGTPE").find(suffix[0]);
        if (unit == std::string_view::npos) return {};
        constexpr int powers[] = {-9, -6, -3, 3, 6, 9, 12, 15, 18};
        point += powers[unit];
    } else if (!suffix.empty()) {
        if (suffix[0] != 'e' && suffix[0] != 'E') return {};
        size_t i = 1;
        const bool negative = suffix[i] == '-';
        if (negative || suffix[i] == '+') ++i;
        if (i == suffix.size()) return {};
        int64_t exp = 0;
        for (; i < suffix.size(); ++i) {
            if (!digit(suffix[i])) return {};
            if (exp < INT32_MAX) exp = exp * 10 + suffix[i] - '0';
        }
        point += negative ? -exp : exp;
    }
    auto at = [&](size_t index) -> uint64_t {
        return s[index + (dot && index >= integer)] - '0';
    };
    uint64_t value = 0;
    const size_t whole = static_cast<size_t>(std::clamp<int64_t>(point, 0, digits));
    for (size_t i = 0; i < whole; ++i) {
        const auto next = at(i);
        if (value > (UINT64_MAX - next) / 10) return {UINT64_MAX, true};
        value = value * 10 + next;
    }
    // A nonzero value saturates after at most 20 iterations. Zero needs
    // none, regardless of exponent.
    for (int64_t i = static_cast<int64_t>(digits); value && i < point; ++i) {
        if (value > UINT64_MAX / 10) return {UINT64_MAX, true};
        value *= 10;
    }
    bool fractional = false;
    uint64_t carry = 0;
    for (size_t i = digits; i > whole; --i) {
        // scale <= 2^60, carry < scale, so a decimal digit always fits.
        const auto product = at(i - 1) * scale + carry;
        if (product % 10) fractional = true;
        carry = product / 10;
    }
    carry += fractional;
    if (value > (UINT64_MAX - carry) / scale) return {UINT64_MAX, true, fractional};
    return {value * scale + carry, true, fractional};
}

const JsonValue* get_psram(const JsonValue* list) {
    if (!list) return nullptr;
    if (const auto* v = list->get("esp32.io/psram")) return v;
    return list->get("esp.io/psram");
}

} // namespace

uint64_t parse_quantity(const std::string& value) {
    return read_text(value).value;
}

Quantity quantity(const JsonValue* value) {
    if (!value) return {};
    if (value->is_string()) return read_text(value->string());
    if (!value->is_number() || !std::isfinite(value->number()) || value->number() < 0) return {};
    const double n = std::ceil(value->number());
    if (n >= static_cast<double>(UINT64_MAX)) return {UINT64_MAX, true};
    return {static_cast<uint64_t>(n), true, n != value->number()};
}

Quantity milli_quantity(const JsonValue* value) {
    if (!value) return {};
    if (value->is_string()) return read_text(value->string(), 3);
    if (!value->is_number() || !std::isfinite(value->number()) || value->number() < 0) return {};
    // JSON numbers arrive as doubles. Test the nearest millivalue by
    // round trip so e.g. 0.1 doesn't become 0.10000000000000001.
    const auto n = value->number() * 1000;
    if (n >= static_cast<double>(UINT64_MAX)) return {UINT64_MAX, true};
    const auto m = std::round(n);
    if (m / 1000 == value->number()) return {static_cast<uint64_t>(m), true};
    return {static_cast<uint64_t>(std::ceil(n)), true, true};
}

std::string milli_text(uint64_t value) {
    return value % 1000 ? std::to_string(value) + "m" : std::to_string(value / 1000);
}

ContainerCpu container_cpu(const JsonValue& container, std::string* error) {
    const auto* resources = container.get("resources");
    if (!resources) return {};
    const auto* req = resources->get("requests");
    const auto* lim = resources->get("limits");
    const auto* request = req ? req->get("cpu") : nullptr;
    const auto* limit = lim ? lim->get("cpu") : nullptr;
    const auto r = milli_quantity(request), l = milli_quantity(limit);
    if (error) {
        if (request && (!r.valid || r.fractional || r.value > UINT32_MAX))
            *error = ".requests.cpu must be a non-negative quantity in whole millicores";
        else if (limit && (!l.valid || l.fractional || !l.value || l.value > UINT32_MAX))
            *error = ".limits.cpu must be a positive quantity in whole millicores";
        else if (limit && r.value > l.value) *error = ".requests.cpu exceeds limits.cpu";
    }
    return {request ? r.value : l.value, l.value};
}

std::string byte_quantity(uint64_t bytes) {
    if (!bytes) return "0";
    constexpr const char* suffix[] = {"", "Ki", "Mi", "Gi", "Ti", "Pi", "Ei"};
    unsigned unit = 0;
    while (unit < 6 && bytes % 1024 == 0) {
        bytes /= 1024;
        ++unit;
    }
    return std::to_string(bytes) + suffix[unit];
}

ContainerMemory container_memory(const JsonValue& container, std::string* error) {
    const auto* resources = container.get("resources");
    if (!resources || resources->is_null()) return {};
    const auto* req = resources->get("requests");
    const auto* lim = resources->get("limits");
    const auto* request = req ? req->get("memory") : nullptr;
    const auto* limit = lim ? lim->get("memory") : nullptr;
    const auto* psram = get_psram(req);
    const auto* psram_limit = get_psram(lim);
    const auto r = quantity(request), l = quantity(limit);
    const auto p = quantity(psram), pl = quantity(psram_limit);
    if (error) {
        if (!resources->is_object()) *error = " must be an object";
        else if (req && !req->is_null() && !req->is_object()) *error = ".requests must be an object";
        else if (lim && !lim->is_null() && !lim->is_object()) *error = ".limits must be an object";
        else if (request && !r.valid) *error = ".requests.memory must be a non-negative quantity";
        else if (limit && (!l.valid || !l.value)) *error = ".limits.memory must be a positive quantity";
        else if (limit && r.value > l.value) *error = ".requests.memory exceeds limits.memory";
        else if (psram && !p.valid) *error = ".requests.esp32.io/psram must be a non-negative quantity";
        else if (psram_limit && !pl.valid) *error = ".limits.esp32.io/psram must be a non-negative quantity";
        else if ((req && req->get("esp32.io/psram") && req->get("esp.io/psram")) ||
                 (lim && lim->get("esp32.io/psram") && lim->get("esp.io/psram")))
            *error = " must use only one PSRAM spelling per resource list";
        else if (psram && psram_limit && p.value != pl.value) *error = ".requests.esp32.io/psram must equal its limit";
    }
    return {request ? r.value : l.value, l.value, psram ? p.value : pl.value};
}

uint32_t linear_memory_budget(const ContainerMemory& memory) {
    const auto limit = memory.limit ? memory.limit : memory.request;
    const auto bytes = std::max(limit ? limit : kDefaultLinearMemory, memory.psram);
    return static_cast<uint32_t>(std::min<uint64_t>(bytes, UINT32_MAX));
}

std::string validate_pod_resources(const JsonValue& spec) {
    const auto* containers = spec.get("containers");
    if (!containers) return {};
    uint64_t budget = 0;
    for (size_t i = 0; i < containers->items().size(); ++i) {
        std::string error;
        const auto& c = containers->items()[i];
        const auto mem = container_memory(c, &error);
        if (error.empty()) container_cpu(c, &error);
        if (const auto* res = c.get("resources"); res && error.empty()) error = validate_peripherals(*res);
        if (!error.empty()) return "containers[" + std::to_string(i) + "].resources" + error;
        const auto bytes = std::max(mem.limit ? mem.limit : mem.request, mem.psram);
        if (bytes > UINT32_MAX - budget) return "containers exceed the 32-bit Wasm memory budget";
        budget += bytes;
    }
    return {};
}

} // namespace kube32::models
