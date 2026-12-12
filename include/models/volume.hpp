#pragma once

#include <string>
#include <string_view>

namespace kube32::models {

struct JsonValue;

// The Wasm filesystem ABI exposes one volume as its root. The Pod,
// scheduler and node all resolve the same source and mount restrictions.
struct PodVolume {
    std::string name;
    std::string claim;
    std::string mount_path;
    bool card{false};
    bool read_only{false};

    bool operator==(const PodVolume& other) const {
        return name == other.name && claim == other.claim && mount_path == other.mount_path &&
               card == other.card && read_only == other.read_only;
    }
};

bool valid_volume_claim(std::string_view name);
std::string parse_volume(const JsonValue& spec, PodVolume& out);

} // namespace kube32::models
