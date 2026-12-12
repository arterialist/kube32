#pragma once

#include "models/device.hpp"
#include "models/peripherals.hpp"

namespace kube32::scheduler {

struct ResourceSpec;

// References the manifest only for the duration of this Pod's visit.
struct PeripheralRequest {
    uint64_t gpio{0}, input{0};
    uint16_t adc{0};
    uint8_t i2c{0}, uart{0}, rmt{0};
    uint32_t any_gpio{0}, any_adc{0}, any_i2c{0}, any_uart{0};
    models::I2cLocation device;
    const models::JsonValue* annotations{nullptr};
    bool invalid{false};

    void read(const models::JsonValue& pod, ResourceSpec& totals);
    bool empty() const;
};

// One scratch inventory per board, only for Pods that request peripherals.
// A placement can conflict with at most one shared I2C device requested by
// the incoming Pod. Track that address rather than retaining all the others.
class BoardPeripherals {
public:
    BoardPeripherals(const models::JsonValue& node, const PeripheralRequest& incoming);
    void account(const PeripheralRequest& bound, bool reflected, ResourceSpec& additional);
    bool fits(const PeripheralRequest& request, std::string& reason) const;

private:
    bool reserve(const PeripheralRequest& req, bool reflected, std::string* error);
    models::PeripheralInventory free_;
    models::I2cLocation target_;
    bool reported_{false};
    bool invalid_{false};
    bool device_busy_{false};
};

} // namespace kube32::scheduler
