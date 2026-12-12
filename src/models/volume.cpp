#include "models/volume.hpp"
#include "models/kube_models.hpp"
#include "models/label_selector.hpp"

namespace kube32::models {

bool valid_volume_claim(std::string_view name) {
    return !name.empty() && name.size() <= 32 && name.front() != '-' &&
           name.find_first_not_of("abcdefghijklmnopqrstuvwxyz0123456789-") == std::string_view::npos;
}

std::string parse_volume(const JsonValue& spec, PodVolume& out) {
    out = {};
    const auto* volumes = spec.get("volumes");
    if (volumes && !volumes->is_null()) {
        if (!volumes->is_array()) return "volumes must be an array";
        for (const auto& v : volumes->arr_val) {
            const auto* card = v.get("kube32.io/sd");
            const auto* pvc = v.get("persistentVolumeClaim");
            if (!card && !pvc) continue;
            if (card && pvc) return "volumes must specify only one source per volume";
            if (!out.claim.empty()) return "volumes may contain only one filesystem claim";
            const auto* source = card ? card : pvc;
            if (!source->is_object()) return "volumes must supply an object for the claim";
            out.name = v.get_string("name");
            if (!valid_namespace_name(out.name)) return "volumes[].name must be a DNS label";
            out.claim = card ? card->get_string("claim", out.name) : pvc->get_string("claimName");
            if (!valid_volume_claim(out.claim)) return "volumes must name a claim of 1..32 lowercase letters, digits or '-' with no leading '-'";
            out.card = card != nullptr;
            const auto* read_only = source->get("readOnly");
            if (read_only && !read_only->is_bool()) return "volumes[].readOnly must be a boolean";
            out.read_only = read_only && read_only->bool_val;
        }
    }
    const auto* containers = spec.get("containers");
    if (!containers) return {};
    for (const auto& container : containers->arr_val) {
        const auto* mounts = container.get("volumeMounts");
        if (!mounts || mounts->is_null()) continue;
        if (!mounts->is_array()) return "containers[].volumeMounts must be an array";
        for (const auto& m : mounts->arr_val) {
            if (out.claim.empty() || m.get_string("name") != out.name)
                return "containers[].volumeMounts[].name must match a declared filesystem volume";
            if (!out.mount_path.empty()) return "the Wasm filesystem supports a single volume mount";
            out.mount_path = m.get_string("mountPath");
            if (out.mount_path.empty() || out.mount_path.front() != '/')
                return "containers[].volumeMounts[].mountPath must be absolute";
            if (m.get("subPath") || m.get("subPathExpr") || m.get_string("mountPropagation", "None") != "None")
                return "containers[].volumeMounts cannot use subPath, subPathExpr or mount propagation";
            const auto* read_only = m.get("readOnly");
            if (read_only && !read_only->is_bool()) return "containers[].volumeMounts[].readOnly must be a boolean";
            out.read_only = out.read_only || (read_only && read_only->bool_val);
        }
    }
    return {};
}

} // namespace kube32::models
