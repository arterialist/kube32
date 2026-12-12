#include "models/volume.hpp"
#include "models/kube_models.hpp"
#include "models/finalizers.hpp"
#include "models/label_selector.hpp"
#include "models/peripherals.hpp"
#include "models/resources.hpp"

namespace kube32::models {

bool valid_volume_claim(std::string_view name) {
    return !name.empty() && name.size() <= 32 && name.front() != '-' &&
           name.find_first_not_of("abcdefghijklmnopqrstuvwxyz0123456789-") == std::string_view::npos;
}

std::string parse_volume(const JsonValue& spec, PodVolume& out, std::string_view claim_template) {
    out = {};
    if (!claim_template.empty()) {
        out.name = claim_template;
        out.claim = claim_template;
    }
    const auto* volumes = spec.get("volumes");
    if (volumes && !volumes->is_null()) {
        if (!volumes->is_array()) return "volumes must be an array";
        for (const auto& v : volumes->arr_val) {
            if (!claim_template.empty() && v.get_string("name") == claim_template)
                return "volumes[].name conflicts with a claim template";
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
            out.requires_card = out.card;
            const auto* read_only = source->get("readOnly");
            if (read_only && !read_only->is_bool()) return "volumes[].readOnly must be a boolean";
            out.read_only = read_only && read_only->bool_val;
        }
    }
    const auto* containers = spec.get("containers");
    if (!containers) return {};
    for (const auto& container : containers->arr_val) {
        const auto* grants = grant_list(container);
        const auto* sd = grants ? grants->get("hardware.kube32.io/sd") : nullptr;
        if (sd && (sd->is_string() ? sd->str_val != "0" : sd->is_number() && sd->num_val == 1))
            out.requires_card = true;
        const auto* sc = container.get("securityContext");
        const auto* caps = sc ? sc->get("capabilities") : nullptr;
        const auto* add = caps ? caps->get("add") : nullptr;
        if (add) for (const auto& cap : add->arr_val)
            if (cap.str_val == "SD" || cap.str_val == "SD_CARD") out.requires_card = true;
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
            if (m.get("recursiveReadOnly") || m.get("bindMountOptions"))
                return "containers[].volumeMounts cannot use recursiveReadOnly or bind mount options";
            const auto* read_only = m.get("readOnly");
            if (read_only && !read_only->is_bool()) return "containers[].volumeMounts[].readOnly must be a boolean";
            out.read_only = out.read_only || (read_only && read_only->bool_val);
        }
    }
    return {};
}

namespace {
JsonValue text(const std::string& s) { return {JsonType::String, false, 0, s, {}, {}}; }
JsonValue object() { JsonValue v; v.type = JsonType::Object; return v; }
} // namespace

std::string volume_annotation(const JsonValue& doc, const char* key) {
    const auto* meta = doc.get("metadata");
    const auto* a = meta ? meta->get("annotations") : nullptr;
    return a ? a->get_string(key) : "";
}

VolumeBinding volume_binding(const JsonValue& pod) {
    return {volume_annotation(pod, kClaimUid), volume_annotation(pod, kClaimMedium),
            volume_annotation(pod, kClaimAccess), volume_annotation(pod, kClaimCapacity)};
}

void set_volume_annotation(JsonValue& doc, const char* key, const std::string& value) {
    auto* meta = doc.get_mut("metadata");
    if (!meta) return;
    auto* a = meta->get_mut("annotations");
    if (value.empty()) {
        if (a) a->remove(key);
        return;
    }
    if (!a || !a->is_object()) {
        meta->set("annotations", object());
        a = meta->get_mut("annotations");
    }
    a->set(key, text(value));
}

std::string ClaimSpec::parse(const JsonValue& claim) {
    const auto* spec = claim.get("spec");
    if (!spec || !spec->is_object()) return "spec is required";
    for (const auto& entry : spec->obj_val) {
        if (entry.first != "accessModes" && entry.first != "resources" && entry.first != "storageClassName" &&
            entry.first != "volumeMode" && entry.first != "volumeName")
            return "spec." + entry.first + " is unsupported for local volumes";
    }
    if (spec->get("volumeMode") && spec->get_string("volumeMode") != "Filesystem")
        return "spec.volumeMode must be Filesystem";
    auto cls = spec->get("storageClassName") ? spec->get_string("storageClassName") : "kube32-local";
    if (cls != "kube32-local" && cls != "kube32-sd")
        return "spec.storageClassName must be kube32-local or kube32-sd";
    card = cls == "kube32-sd";
    const auto* modes = spec->get("accessModes");
    const auto mode = modes && modes->is_array() && modes->arr_val.size() == 1 ? modes->arr_val.front().str_val : "";
    if (mode != "ReadWriteOnce" && mode != "ReadWriteOncePod")
        return "spec.accessModes must contain exactly one of ReadWriteOnce and ReadWriteOncePod";
    single_pod = mode == "ReadWriteOncePod";
    const auto* res = spec->get("resources");
    const auto* requests = res ? res->get("requests") : nullptr;
    if (!requests || requests->obj_val.size() != 1 || res->obj_val.size() != 1)
        return "spec.resources must contain only a positive requests.storage quantity";
    const auto size = quantity(requests->get("storage"));
    if (!size.valid || !size.value || size.value > INT64_MAX)
        return "spec.resources must contain only a positive requests.storage quantity";
    bytes = size.value;
    return {};
}

bool claim_deleting(const JsonValue& doc) {
    const auto* meta = doc.get("metadata");
    return deleting(meta);
}

std::string admit_claim(JsonValue& doc, const JsonValue* previous) {
    ClaimSpec request;
    if (auto why = request.parse(doc); !why.empty()) return why;
    auto* spec = doc.get_mut("spec");
    if (!spec->get("volumeMode")) spec->set("volumeMode", text("Filesystem"));
    if (!spec->get("storageClassName")) spec->set("storageClassName", text("kube32-local"));
    auto* storage = spec->get_mut("resources")->get_mut("requests")->get_mut("storage");
    if (!storage->is_string()) *storage = text(std::to_string(request.bytes));
    if (previous) {
        const auto* old = previous->get("spec");
        if (!old || !json_equal(*spec, *old)) return "a local volume claim's spec is immutable";
    } else if (spec->get("volumeName")) {
        return "spec.volumeName is assigned by the scheduler";
    }
    auto* meta = doc.get_mut("metadata");
    if (!meta || !valid_namespace_name(meta->get_string("name")) || !valid_volume_claim(meta->get_string("name")))
        return "metadata.name must be a DNS label of at most 32 characters";
    if (auto why = validate_finalizers(meta->get("finalizers")); !why.empty()) return why;
    if (!previous || !claim_deleting(*previous) || has_finalizer(previous->get("metadata"), kClaimProtection)) {
        if (!has_finalizer(meta, kClaimProtection)) {
            auto* list = meta->get_mut("finalizers");
            if (!list || list->is_null()) {
                JsonValue empty;
                empty.type = JsonType::Array;
                meta->set("finalizers", std::move(empty));
                list = meta->get_mut("finalizers");
            }
            list->arr_val.push_back(text(kClaimProtection));
        }
    }
    for (const auto* key : {kSelectedNode, kClaimMedium})
        set_volume_annotation(doc, key, previous ? volume_annotation(*previous, key) : "");
    if (previous && previous->get("status")) doc.set("status", *previous->get("status"));
    else {
        auto status = object();
        status.set("phase", text("Pending"));
        doc.set("status", std::move(status));
    }
    return {};
}

} // namespace kube32::models
