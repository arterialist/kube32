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
    if (state && state->string() == "Verifying") return true;
    const auto* target = a->get(kAnnotationFirmwareTarget);
    if (!target || target->string().empty()) return false;
    const auto* failed = a->get(kAnnotationFirmwareFailed);
    if (failed && failed->string() == target->string()) return false;
    const auto* running = a->get(kAnnotationFirmwareSha256);
    return !running || running->string() != target->string() || !state || state->string() != "Confirmed";
}

std::string validate_firmware_rollout(const JsonValue& doc, const JsonValue* previous) {
    const auto* spec = doc.get("spec");
    if (!spec || !spec->is_object() || !osal::Sha256::valid_hex(spec->get_string("sha256")))
        return "spec.sha256 must be the 64 hex digits of the staged firmware image";
    // Never interpret a misspelled selector as an instruction to reboot
    // every node. An omitted selector retains the original fleet behavior.
    for (const auto& [key, value] : spec->members()) {
        if (key == "sha256") continue;
        if (key == "nodeTimeoutSeconds") {
            if (!value.is_number() || value.number() < 1 || value.number() > INT32_MAX || value.number() != std::trunc(value.number()))
                return "spec.nodeTimeoutSeconds must be a positive 32-bit integer";
        } else if (key == "paused") {
            if (!value.is_bool()) return "spec.paused must be a boolean";
        } else if (key == "nodeSelector") {
            if (!value.is_object() || value.members().empty()) return "spec.nodeSelector must be a nonempty map of Node labels";
            for (const auto& [label, v] : value.members()) {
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
    if (!before || !after || before->members().size() != after->members().size()) return "spec.nodeSelector is immutable";
    for (const auto& [key, value] : before->members()) {
        const auto* v = after->get(key);
        if (!v || v->string() != value.string()) return "spec.nodeSelector is immutable";
    }
    return {};
}

} // namespace kube32::models
