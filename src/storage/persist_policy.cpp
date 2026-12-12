#include "storage/persist_policy.hpp"
#include "models/kube_models.hpp"
#include "models/image.hpp"
#include "models/peripherals.hpp"
#include "models/volume.hpp"

namespace kube32::storage {

PersistClass persist_class(const std::string& key) {
    // Only the resource prefix identifies an ephemeral collection.
    // Namespaces and workloads can themselves be named telemetry or heartbeat.
    if (key.rfind("/registry/leases/", 0) == 0 || key.rfind("/registry/events/", 0) == 0) {
        return PersistClass::Ephemeral;
    }
    if (key.rfind("/registry/nodes/", 0) == 0 || key.rfind("/registry/resourcequotas/", 0) == 0)
        return PersistClass::Deferred;
    if (key.rfind(kFlashOnlyPrefix, 0) == 0) return PersistClass::FlashOnly;
    return PersistClass::Immediate;
}

static uint64_t fnv(uint64_t h, const std::string& s) {
    for (unsigned char c : s) { h ^= c; h *= 1099511628211ull; }
    h ^= 0xFF;
    h *= 1099511628211ull;
    return h;
}

uint64_t durable_fingerprint(const std::string& key, const std::string& json) {
    models::JsonValue doc;
    std::string err;
    uint64_t h = 1469598103934665603ull;
    if (!models::parse_json(json, doc, err) || !doc.is_object()) return fnv(h, json);
    if (key.rfind("/registry/resourcequotas/", 0) == 0) {
        // Usage is a projection of the registry. An API commit must still
        // make every change to policy or user metadata durable.
        doc.remove("status");
        if (auto* meta = doc.get_mut("metadata")) meta->remove("resourceVersion");
        return fnv(h, doc.to_string());
    }
    if (const models::JsonValue* meta = doc.get("metadata")) {
        if (const models::JsonValue* l = meta->get("labels")) h = fnv(h, l->to_string());
        if (const auto* a = meta->get("annotations")) {
            // The scheduler sees live availability in RAM. Rewriting the
            // Node on flash for each reading would defeat deferred flushes.
            if (!a->is_object() || key.rfind("/registry/nodes/", 0) != 0) h = fnv(h, a->to_string());
            else for (const auto& [name, value] : a->obj_val) {
                if (name == "kube32.io/memory-free" || name == "kube32.io/heap-free" ||
                    name == "kube32.io/psram-free" || name == "kube32.io/sd-free" ||
                    name == models::kStorageFree || name == models::kFreePeripherals) continue;
                h = fnv(fnv(h, name), value.to_string());
            }
        }
        h = fnv(h, meta->get_string("uid", ""));
        h = fnv(h, meta->get_string("deletionTimestamp", ""));
        if (const auto* grace = meta->get("deletionGracePeriodSeconds")) h = fnv(h, grace->to_string());
        if (const auto* held = meta->get("finalizers")) h = fnv(h, held->to_string());
    }
    if (const models::JsonValue* spec = doc.get("spec")) h = fnv(h, spec->to_string());
    const models::JsonValue* st = doc.get("status");
    h = models::hash_images(h, st);
    const models::JsonValue* conds = st ? st->get("conditions") : nullptr;
    if (conds && conds->is_array()) {
        for (const auto& c : conds->arr_val) {
            if (c.is_object() && c.get_string("type", "") == "Ready") h = fnv(h, c.get_string("status", ""));
        }
    }
    return h;
}

} // namespace kube32::storage
