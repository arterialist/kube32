#pragma once

#include <array>
#include <cstdint>
#include <string>
#include <string_view>

namespace kube32::models {

struct JsonValue;

inline constexpr char kClaimPrefix[] = "/registry/persistentvolumeclaims/";
inline constexpr char kClaimUid[] = "kube32.io/volume-uid";
inline constexpr char kClaimMedium[] = "kube32.io/volume-medium";
inline constexpr char kClaimAccess[] = "kube32.io/volume-access";
inline constexpr char kClaimCapacity[] = "kube32.io/volume-capacity";
inline constexpr char kSelectedNode[] = "volume.kubernetes.io/selected-node";
inline constexpr char kStorageMedium[] = "kube32.io/storage-medium";
inline constexpr char kStorageCapacity[] = "kube32.io/storage-capacity";
inline constexpr char kStorageFree[] = "kube32.io/storage-free";

// The Wasm filesystem ABI exposes one volume as its root. The Pod,
// scheduler and node all resolve the same source and mount restrictions.
struct PodVolume {
    std::string name;
    std::string claim;
    std::string mount_path;
    bool card{false};
    bool requires_card{false};
    bool read_only{false};

    // The original Wasm shorthand has no volumeMounts. It continues to
    // reference a local directory without creating a cluster resource.
    bool managed() const { return !card && !mount_path.empty(); }

    bool operator==(const PodVolume& other) const {
        return name == other.name && claim == other.claim && mount_path == other.mount_path &&
               card == other.card && requires_card == other.requires_card && read_only == other.read_only;
    }
};

bool valid_volume_claim(std::string_view name);
// A StatefulSet may supply the filesystem through a claim template. The
// actual Pod always declares the concrete per-ordinal volume.
std::string parse_volume(const JsonValue& spec, PodVolume& out, std::string_view claim_template = {});

struct ClaimSpec {
    uint64_t bytes{0};
    bool single_pod{false};
    bool card{false};

    std::string parse(const JsonValue& claim);
};

// Apply the supported storage class, access mode and controller-owned
// fields. The Pod binding is established only by the scheduler.
std::string admit_claim(JsonValue& doc, const JsonValue* previous = nullptr);
bool claim_deleting(const JsonValue& doc);
std::string volume_annotation(const JsonValue& doc, const char* key);
void set_volume_annotation(JsonValue& doc, const char* key, const std::string& value);
using VolumeBinding = std::array<std::string, 4>;
VolumeBinding volume_binding(const JsonValue& pod);

} // namespace kube32::models
