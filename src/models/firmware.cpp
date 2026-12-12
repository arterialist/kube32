#include "models/firmware.hpp"
#include "models/kube_models.hpp"
#include "osal/sha256.hpp"

#include <cmath>

namespace kube32::models {

bool firmware_update_pending(const JsonValue& node) {
    const auto* meta = node.get("metadata");
    const auto* a = meta ? meta->get("annotations") : nullptr;
    if (!a) return false;
    const auto* state = a->get(kAnnotationFirmwareState);
    if (state && state->str_val == "Verifying") return true;
    const auto* target = a->get(kAnnotationFirmwareTarget);
    if (!target || target->str_val.empty()) return false;
    const auto* failed = a->get(kAnnotationFirmwareFailed);
    if (failed && failed->str_val == target->str_val) return false;
    const auto* running = a->get(kAnnotationFirmwareSha256);
    return !running || running->str_val != target->str_val || !state || state->str_val != "Confirmed";
}

std::string validate_firmware_rollout(const JsonValue& doc, const JsonValue* previous) {
    const auto* spec = doc.get("spec");
    if (!spec || !spec->is_object() || !osal::Sha256::valid_hex(spec->get_string("sha256")))
        return "spec.sha256 must be the 64 hex digits of the staged firmware image";
    // Never interpret a misspelled selector as an instruction to reboot
    // every node. An omitted selector retains the original fleet behavior.
    for (const auto& [key, value] : spec->obj_val) {
        if (key == "sha256") continue;
        if (key == "nodeTimeoutSeconds") {
            if (!value.is_number() || value.num_val < 1 || value.num_val > INT32_MAX || value.num_val != std::trunc(value.num_val))
                return "spec.nodeTimeoutSeconds must be a positive 32-bit integer";
        } else if (key == "paused") {
            if (!value.is_bool()) return "spec.paused must be a boolean";
        } else if (key == "nodeSelector") {
            if (!value.is_object() || value.obj_val.empty()) return "spec.nodeSelector must be a nonempty map of Node labels";
            for (const auto& [label, v] : value.obj_val) {
                if (label.empty() || !v.is_string()) return "spec.nodeSelector requires label keys and string values";
            }
        } else return "unknown FirmwareRollout field spec." + key;
    }
    if (!previous) return {};
    const auto* old = previous->get("spec");
    if (!old || old->get_string("sha256") != spec->get_string("sha256")) return "spec.sha256 is immutable";
    const auto* before = old->get("nodeSelector");
    const auto* after = spec->get("nodeSelector");
    if (!before && !after) return {};
    if (!before || !after || before->obj_val.size() != after->obj_val.size()) return "spec.nodeSelector is immutable";
    for (const auto& [key, value] : before->obj_val) {
        const auto* v = after->get(key);
        if (!v || v->str_val != value.str_val) return "spec.nodeSelector is immutable";
    }
    return {};
}

} // namespace kube32::models
