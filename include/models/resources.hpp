#pragma once

#include "models/kube_models.hpp"

namespace kube32::models {

// Retain the distinction between an invalid quantity, zero and a positive
// fraction. Memory rounds up to bytes. Discrete devices require whole units.
struct Quantity {
    uint64_t value{0};
    bool valid{false};
    bool fractional{false};
};

Quantity quantity(const JsonValue* value);
// Scale before rounding so a ratio such as 1.5 or 1500m stays exact.
Quantity milli_quantity(const JsonValue* value);
std::string milli_text(uint64_t value);
std::string byte_quantity(uint64_t bytes);

// One CPU is 1,000 millicores. An absent limit is represented by zero.
struct ContainerCpu {
    uint64_t request{0};
    uint64_t limit{0};
};

ContainerCpu container_cpu(const JsonValue& container, std::string* error = nullptr);

struct ContainerMemory {
    uint64_t request{0};
    uint64_t limit{0};
    uint64_t psram{0};
};

constexpr uint32_t kDefaultLinearMemory = 64 * 1024;

// Kubernetes defaults each missing request from the corresponding limit.
// The Wasm budget may be larger than the scheduler reservation.
ContainerMemory container_memory(const JsonValue& container, std::string* error = nullptr);
uint32_t linear_memory_budget(const ContainerMemory& memory);
std::string validate_pod_resources(const JsonValue& spec);

} // namespace kube32::models
