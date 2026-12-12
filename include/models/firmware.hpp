#pragma once

// Names shared by the firmware rollout controller, the kubelet's firmware
// agent and the API (docs/firmware-updates.md).

#include <string>

namespace kube32::models {

struct JsonValue;

// Validate the final object on create, update and patch. A rollout can be
// paused or have its timeout adjusted, but cannot change image or scope.
std::string validate_firmware_rollout(const JsonValue& doc, const JsonValue* previous = nullptr);

// An accepted reboot reserves the Node until the new firmware confirms
// or the kubelet reports failure and the previous image is running.
bool firmware_update_pending(const JsonValue& node);

// Node annotation the rollout controller sets: the SHA-256 of the image the
// node is to run. The kubelet acts on it.
constexpr const char* kAnnotationFirmwareTarget = "kube32.io/firmware";

// Node annotations the kubelet keeps: the running image, its slot, whether
// it confirmed itself (Confirmed, Verifying), and the image that last failed
// on the node (rolled back, or failed to download or verify)
constexpr const char* kAnnotationFirmwareVersion = "kube32.io/firmware-version";
constexpr const char* kAnnotationFirmwareSha256 = "kube32.io/firmware-sha256";
constexpr const char* kAnnotationFirmwareSlot = "kube32.io/firmware-slot";
constexpr const char* kAnnotationFirmwareSlotBytes = "kube32.io/firmware-slot-bytes";
constexpr const char* kAnnotationFirmwareChip = "kube32.io/firmware-chip";
constexpr const char* kAnnotationFirmwareState = "kube32.io/firmware-state";
constexpr const char* kAnnotationFirmwareFailed = "kube32.io/firmware-failed";

// Node condition the kubelet reports with every heartbeat: True while an
// update is under way on the node
constexpr const char* kConditionFirmwareUpdate = "FirmwareUpdate";

} // namespace kube32::models
