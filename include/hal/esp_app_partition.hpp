#pragma once

#include "esp_ota_ops.h"
#include "esp_partition.h"

namespace kube32::hal {

// ESP-IDF wraps back to ota_0 on a single-slot board. Neither firmware
// staging nor the blob store may use the image executing from that slot.
inline const esp_partition_t* passive_app_partition(const esp_partition_t* running) {
    if (!running) return nullptr;
    const auto* next = esp_ota_get_next_update_partition(running);
    if (!next || next->address == running->address) return nullptr;
    return next;
}

} // namespace kube32::hal
