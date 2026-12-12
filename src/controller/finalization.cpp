#include "controller/finalization.hpp"
#include "models/job.hpp"

namespace kube32::controller {

storage::Status remove_or_hold(storage::Store& store, const std::string& key, uint64_t version,
                               models::JsonValue& doc, bool* retained, const char* stop_reason) {
    auto* meta = doc.get_mut("metadata");
    if (!version || !meta) return storage::Status::VersionConflict();
    const bool pod = key.rfind("/registry/pods/", 0) == 0;
    const bool held = models::has_finalizers(meta, pod ? models::kJobTracking : "");
    if (retained) *retained = held;
    if (!held) return store.remove(key, version);

    if (pod && stop_reason && !models::pod_stopped(doc)) {
        models::mark_pod_stopped(doc, stop_reason);
    } else {
        if (models::deleting(meta)) return storage::Status::Ok();
        // A collected orphan has no remaining Job to record a result.
        if (pod) models::release_finalizer(*meta, models::kJobTracking);
        models::mark_deleting(*meta, 0);
    }
    return store.put_extended(key, doc.to_string(), true, true, version);
}

bool collect_resource(storage::Store& store, const std::string& key, uint64_t version) {
    std::string json, err;
    uint64_t current = 0;
    if (!version || !store.get_extended(key, json, &current).ok() || current != version) return false;
    if (json.find("\"finalizers\"") == std::string::npos) return store.remove(key, version).ok();
    models::JsonValue doc;
    bool held = false;
    return models::parse_json(json, doc, err) && remove_or_hold(store, key, version, doc, &held).ok() && !held;
}

} // namespace kube32::controller
