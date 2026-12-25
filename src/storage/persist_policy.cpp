#include "storage/persist_policy.hpp"
#include "models/autoscaler.hpp"
#include "models/deployment.hpp"
#include "models/json_view.hpp"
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
    if (key.rfind("/registry/nodes/", 0) == 0 || key.rfind("/registry/resourcequotas/", 0) == 0 ||
        key.rfind(models::kReplicaSets, 0) == 0 || key.rfind(models::kAutoscalers, 0) == 0)
        return PersistClass::Deferred;
    if (key.rfind(kFlashOnlyPrefix, 0) == 0) return PersistClass::FlashOnly;
    return PersistClass::Immediate;
}

static uint64_t fnv(uint64_t h, std::string_view s) {
    for (unsigned char c : s) { h ^= c; h *= 1099511628211ull; }
    h ^= 0xFF;
    h *= 1099511628211ull;
    return h;
}

static uint64_t hash_without_volatile(uint64_t h, const models::JsonValue& doc) {
    h = (h ^ static_cast<uint8_t>(models::JsonType::Object)) * 1099511628211ull;
    for (const auto& [name, val] : doc.members()) {
        if (name == "status") continue;
        h = fnv(h, name);
        if (name == "metadata" && val.is_object()) {
            h = (h ^ static_cast<uint8_t>(models::JsonType::Object)) * 1099511628211ull;
            for (const auto& [mk, mv] : val.members()) {
                if (mk == "resourceVersion") continue;
                h = models::hash_json(fnv(h, mk), mv);
            }
            h = (h ^ 0x00u) * 1099511628211ull;
        } else {
            h = models::hash_json(h, val);
        }
    }
    return (h ^ 0x00u) * 1099511628211ull;
}

static std::string_view string_or_empty(const models::JsonValue* obj, std::string_view field) {
    const models::JsonValue* v = obj ? obj->get(field) : nullptr;
    return (v && v->is_string()) ? std::string_view(v->string()) : std::string_view{};
}

static uint64_t hash_images_array(uint64_t seed, const models::JsonValue& images) {
    if (!images.is_array()) return seed;
    auto mix = [&seed](uint64_t value) { seed = (seed ^ value) * 1099511628211ULL; };
    mix(images.items().size());
    for (const auto& entry : images.items()) {
        mix(static_cast<uint64_t>(entry.get_int("sizeBytes")));
        if (const auto* names = entry.get("names")) {
            for (const auto& name : names->items()) {
                for (unsigned char c : name.string()) mix(c);
                mix(0xff);
            }
        }
    }
    return seed;
}

static bool is_json_object_envelope(std::string_view json) {
    const size_t first = json.find_first_not_of(" \t\r\n");
    if (first == std::string_view::npos || json[first] != '{') return false;
    const size_t last = json.find_last_not_of(" \t\r\n");
    return last != std::string_view::npos && json[last] == '}';
}

uint64_t durable_fingerprint(const std::string& key, const std::string& json) {
    uint64_t h = 1469598103934665603ull;
    if (key.rfind(models::kReplicaSets, 0) == 0) {
        // ReplicaSets always have status. Hash the original bytes on
        // either side of the two volatile values without constructing a
        // second Pod template while the controller still holds the first.
        const auto meta = models::member_view(json, "metadata");
        auto first = models::member_view(meta, "resourceVersion");
        auto second = models::member_view(json, "status");
        if (first.empty() || second.empty()) return fnv(h, json);
        if (first.data() > second.data()) std::swap(first, second);
        const std::string_view raw = json;
        const auto after = first.data() + first.size();
        h = fnv(h, raw.substr(0, first.data() - raw.data()));
        h = fnv(h, std::string_view(after, second.data() - after));
        return fnv(h, raw.substr(second.data() - raw.data() + second.size()));
    }
    if (key.rfind("/registry/resourcequotas/", 0) == 0 || key.rfind(models::kAutoscalers, 0) == 0) {
        // Usage is a projection of the registry. An API commit must still
        // make every change to policy or user metadata durable.
        models::JsonValue doc;
        std::string err;
        if (!models::parse_json(json, doc, err) || !doc.is_object()) return fnv(h, json);
        return hash_without_volatile(h, doc);
    }
    if (!is_json_object_envelope(json)) return fnv(h, json);

    const bool is_node = key.rfind("/registry/nodes/", 0) == 0;
    std::string err;
    const auto meta_view = models::member_view(json, "metadata");
    if (!meta_view.empty()) {
        models::JsonValue meta;
        if (!models::parse_json(meta_view, meta, err)) return fnv(h, json);
        if (const models::JsonValue* l = meta.get("labels")) h = models::hash_json(h, *l);
        if (const auto* a = meta.get("annotations")) {
            // The scheduler sees live availability in RAM. Rewriting the
            // Node on flash for each reading would defeat deferred flushes.
            if (!a->is_object() || !is_node) {
                h = models::hash_json(h, *a);
            } else {
                for (const auto& [name, value] : a->members()) {
                    if (name == "kube32.io/memory-free" || name == "kube32.io/heap-free" ||
                        name == "kube32.io/psram-free" || name == "kube32.io/sd-free" ||
                        name == models::kStorageFree || name == models::kFreePeripherals) continue;
                    h = models::hash_json(fnv(h, name), value);
                }
            }
        }
        h = fnv(h, string_or_empty(&meta, "uid"));
        h = fnv(h, string_or_empty(&meta, "deletionTimestamp"));
        if (const auto* grace = meta.get("deletionGracePeriodSeconds")) h = models::hash_json(h, *grace);
        if (const auto* held = meta.get("finalizers")) h = models::hash_json(h, *held);
    }
    const auto spec_view = models::member_view(json, "spec");
    if (!spec_view.empty()) {
        models::JsonValue spec;
        if (!models::parse_json(spec_view, spec, err)) return fnv(h, json);
        h = models::hash_json(h, spec);
    }
    const auto st_view = models::member_view(json, "status");
    if (!st_view.empty()) {
        const auto images_view = models::member_view(st_view, "images");
        if (!images_view.empty()) {
            models::JsonValue images;
            if (!models::parse_json(images_view, images, err)) return fnv(h, json);
            h = hash_images_array(h, images);
        }
        const auto conds_view = models::member_view(st_view, "conditions");
        if (!conds_view.empty()) {
            models::JsonValue conds;
            if (!models::parse_json(conds_view, conds, err)) return fnv(h, json);
            if (conds.is_array()) {
                for (const auto& c : conds.items()) {
                    if (c.is_object() && string_or_empty(&c, "type") == "Ready") {
                        h = fnv(h, string_or_empty(&c, "status"));
                    }
                }
            }
        }
    }
    return h;
}

} // namespace kube32::storage
