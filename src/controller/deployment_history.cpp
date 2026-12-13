#include "controller/deployment_history.hpp"
#include "controller/deployment_controller.hpp"
#include "models/json_view.hpp"

#include <algorithm>
#include <charconv>

namespace kube32::controller {
namespace {
using models::JsonType;
using models::JsonValue;
using storage::Status;

JsonValue object() { return JsonValue(JsonType::Object); }
JsonValue text(std::string s) { JsonValue v(JsonType::String); v.mutable_string() = std::move(s); return v; }
JsonValue number(int64_t n) { JsonValue v; v.set_number(static_cast<double>(n)); return v; }
JsonValue yes() { JsonValue v; v.set_bool(true); return v; }

JsonValue& ensure(JsonValue& doc, const char* key) {
    auto* field = doc.get_mut(key);
    if (field && field->is_object()) return *field;
    doc.set(key, object());
    return *doc.get_mut(key);
}

int64_t revision_of(const JsonValue& meta) {
    const auto* a = meta.get("annotations");
    const auto* revision = a ? a->get(models::kDeploymentRevision) : nullptr;
    if (!revision || revision->string().empty()) return 0;
    const auto& s = revision->string();
    int64_t value = 0;
    auto end = s.data() + s.size();
    auto parsed = std::from_chars(s.data(), end, value);
    return parsed.ec == std::errc{} && parsed.ptr == end && value > 0 ? value : 0;
}

JsonValue revision_annotations(const JsonValue& meta, int64_t revision) {
    JsonValue result = object();
    if (const auto* annotations = meta.get("annotations")) {
        for (const auto& kv : annotations->members()) {
            if (kv.first == "kubectl.kubernetes.io/last-applied-configuration" ||
                kv.first.rfind("deployment.kubernetes.io/", 0) == 0) continue;
            result.set(kv.first, kv.second);
        }
    }
    result.set(models::kDeploymentRevision, text(std::to_string(revision)));
    return result;
}

// Client-go reorders fields and serializes empty ResourceRequirements and
// a null creation time when it sends a JSON Patch for rollout undo. Ignore
// those differences for comparison only. Keep array order and user data.
void normalize_template(JsonValue& tmpl) {
    if (auto* meta = tmpl.get_mut("metadata")) {
        if (const auto* t = meta->get("creationTimestamp"); t && t->is_null()) meta->remove("creationTimestamp");
        if (auto* labels = meta->get_mut("labels")) {
            labels->remove("pod-template-hash");
            if (labels->members().empty()) meta->remove("labels");
        }
        if (meta->members().empty()) tmpl.remove("metadata");
    }
    auto* spec = tmpl.get_mut("spec");
    if (auto* containers = spec ? spec->get_mut("containers") : nullptr; containers && containers->is_array()) {
        for (auto& c : containers->mutable_items()) {
            const auto* r = c.get("resources");
            if (r && r->is_object() && r->members().empty()) c.remove("resources");
        }
    }
}

JsonValue make_set(const JsonValue& deployment, const std::string& name, const std::string& uid,
                   const std::string& hash, int64_t revision) {
    const auto& owner = *deployment.get("metadata");
    const auto& source = *deployment.get("spec");
    auto rs = object();
    rs.set("kind", text("ReplicaSet"));
    rs.set("apiVersion", text("apps/v1"));
    auto spec = object();
    spec.set("replicas", number(0));
    if (auto* min_ready = source.get("minReadySeconds")) spec.set("minReadySeconds", *min_ready);
    if (auto* selector = source.get("selector")) spec.set("selector", *selector);
    ensure(ensure(spec, "selector"), "matchLabels").set("pod-template-hash", text(hash));
    auto tmpl = *source.get("template");
    auto& labels = ensure(ensure(tmpl, "metadata"), "labels");
    labels.set("pod-template-hash", text(hash));

    auto meta = object();
    meta.set("name", text(name));
    meta.set("namespace", text(owner.get_string("namespace", "default")));
    meta.set("uid", text(uid));
    meta.set("generation", number(1));
    if (auto now = models::now_rfc3339(); !now.empty()) meta.set("creationTimestamp", text(std::move(now)));
    meta.set("labels", labels);
    meta.set("annotations", revision_annotations(owner, revision));
    auto ref = object();
    ref.set("apiVersion", text("apps/v1"));
    ref.set("kind", text("Deployment"));
    ref.set("name", text(owner.get_string("name")));
    ref.set("uid", text(owner.get_string("uid")));
    ref.set("controller", yes());
    ref.set("blockOwnerDeletion", yes());
    JsonValue refs(JsonType::Array);
    refs.mutable_items().push_back(std::move(ref));
    meta.set("ownerReferences", std::move(refs));
    rs.set("metadata", std::move(meta));
    spec.set("template", std::move(tmpl));
    rs.set("spec", std::move(spec));
    auto status = object();
    status.set("observedGeneration", number(1));
    status.set("replicas", number(0));
    rs.set("status", std::move(status));
    return rs;
}

Status read_set(storage::Store& store, const std::string& key, uint64_t expected, JsonValue& rs) {
    std::string raw, why;
    uint64_t version = 0;
    auto read = store.get_extended(key, raw, &version);
    if (!read.ok()) return read;
    if (!expected || version != expected) return Status::VersionConflict();
    if (!models::parse_json(raw, rs, why) || !rs.get("metadata") || !rs.get("spec"))
        return Status::InternalError("Cannot read ReplicaSet " + key);
    return Status::Ok();
}
} // namespace

storage::Status DeploymentHistory::open(const JsonValue& deployment, bool paused, std::string& hash) {
    const auto& meta = *deployment.get("metadata");
    const auto uid = meta.get_string("uid");
    const auto prefix = std::string(models::kReplicaSets) + meta.get_string("namespace", "default") + "/";
    int64_t latest = revision_of(meta);
    JsonValue wanted;
    bool valid = true;
    bool annotations_changed = false;
    auto scan = store_.visit_versioned(prefix, [&](const std::string& key, const std::string& raw, uint64_t version) {
        if (raw.find(uid) == std::string::npos) return true;
        JsonValue rs;
        std::string error;
        if (!models::parse_json(raw, rs, error)) return valid = false;
        if (!models::managed_replica_set(rs) || !models::has_owner(rs, "Deployment", uid)) return true;
        auto* info = rs.get("metadata");
        auto* labels = info->get("labels");
        auto* spec = rs.get_mut("spec");
        auto* tmpl = spec ? spec->get_mut("template") : nullptr;
        const auto h = labels ? labels->get_string("pod-template-hash") : "";
        if (h.empty() || !tmpl || !version || models::deleting(info)) return valid = false;
        auto& set = sets_[h];
        set.key = key;
        set.uid = info->get_string("uid");
        set.version = version;
        set.revision = revision_of(*info);
        set.desired = spec->get_int("replicas");
        set.min_ready_seconds = spec->get_int("minReadySeconds");
        if (!set.revision || set.uid.empty()) return valid = false;
        latest = std::max(latest, set.revision);
        if (const auto* st = rs.get("status")) {
            set.observed = {st->get_int("replicas"), st->get_int("readyReplicas"),
                            st->get_int("availableReplicas"), st->get_int("terminatingReplicas")};
        }
        if (wanted.is_null()) {
            wanted = *deployment.get("spec")->get("template");
            normalize_template(wanted);
        }
        normalize_template(*tmpl);
        if ((!current_ || set.revision > current_->revision) && models::json_equal(wanted, *tmpl)) {
            const auto* annotations = info->get("annotations");
            annotations_changed = !annotations || !models::json_equal(*annotations, revision_annotations(meta, set.revision));
            hash = h;
            current_ = &set;
        }
        return true;
    });
    if (!scan.ok()) return scan;
    if (!valid) return Status::InternalError("Cannot read Deployment history");
    wanted = {}; // Release the normalized copy before building or updating a set.
    if (paused) {
        current_ = nullptr;
        return Status::Ok();
    }
    const bool same = current_ && current_->revision == latest;
    if (same && !annotations_changed) return Status::Ok();
    if (!same && latest == INT64_MAX) return Status::InvalidArgument("Deployment revision exhausted");
    if (current_) {
        // Returning to a retained template advances its existing ReplicaSet.
        JsonValue rs;
        auto result = read_set(store_, current_->key, current_->version, rs);
        if (!result.ok()) return result;
        const int64_t revision = same ? latest : latest + 1;
        rs.get_mut("metadata")->set("annotations", revision_annotations(meta, revision));
        result = store_.put_extended(current_->key, rs.to_string(), true, true, current_->version, &current_->version);
        if (result.ok()) current_->revision = revision;
        return result;
    }

    // An older Deployment with the same name can still be draining.
    // Never adopt its set or overwrite a different template on collision.
    const auto base = meta.get_string("name");
    const auto first = hash;
    for (unsigned trial = 0; trial < 8; ++trial) {
        if (trial) hash = DeploymentController::template_hash(first + uid + std::to_string(trial));
        const auto name = base + "-" + hash;
        Revision set;
        set.key = prefix + name;
        set.uid = models::generate_uid();
        set.revision = latest + 1;
        set.min_ready_seconds = deployment.get("spec")->get_int("minReadySeconds");
        auto rs = make_set(deployment, name, set.uid, hash, set.revision);
        auto result = store_.put_extended(set.key, rs.to_string(), false, true, 0, &set.version);
        if (result.code == storage::StatusCode::AlreadyExists) continue;
        if (!result.ok()) return result;
        current_ = &sets_.emplace(hash, std::move(set)).first->second;
        return Status::Ok();
    }
    return Status::VersionConflict("ReplicaSet name collision");
}

bool DeploymentHistory::stamp(JsonValue& deployment) const {
    auto* meta = deployment.get_mut("metadata");
    if (!current_ || !meta || revision_of(*meta) == current_->revision) return false;
    ensure(*meta, "annotations").set(models::kDeploymentRevision, text(std::to_string(current_->revision)));
    return true;
}

storage::Status DeploymentHistory::sync(const std::map<std::string, ReplicaCounts>& counts,
                                         const models::DeploymentPolicy& policy, int64_t desired, bool complete) {
    std::vector<const Revision*> retired;
    for (auto& entry : sets_) {
        auto& set = entry.second;
        const auto it = counts.find(entry.first);
        const auto now = it == counts.end() ? ReplicaCounts{} : it->second;
        const bool current = &set == current_;
        if (!current && current_ && complete && !now.active && !now.terminating)
            retired.push_back(&set);
        const auto target = policy.paused ? set.desired : current ? desired : now.active;
        const auto min_ready = static_cast<int64_t>(policy.min_ready_ms / 1000);
        const bool change_ready = current && set.min_ready_seconds != min_ready;
        const bool change_spec = change_ready || set.desired != target;
        const auto& prev = set.observed;
        if (!change_spec && now.active == prev.active && now.ready == prev.ready &&
            now.available == prev.available && now.terminating == prev.terminating) continue;

        JsonValue rs;
        auto result = read_set(store_, set.key, set.version, rs);
        if (!result.ok()) return result;
        const int64_t generation = rs.get("metadata")->get_int("generation", 1) + change_spec;
        rs.get_mut("metadata")->set("generation", number(generation));
        rs.get_mut("spec")->set("replicas", number(target));
        if (change_ready) rs.get_mut("spec")->set("minReadySeconds", number(min_ready));
        auto status = object();
        status.set("observedGeneration", number(generation));
        status.set("replicas", number(now.active));
        status.set("fullyLabeledReplicas", number(now.active));
        status.set("readyReplicas", number(now.ready));
        status.set("availableReplicas", number(now.available));
        if (now.terminating) status.set("terminatingReplicas", number(now.terminating));
        rs.set("status", std::move(status));
        result = store_.put_extended(set.key, rs.to_string(), true, true, set.version, &set.version);
        if (!result.ok()) return result;
    }

    // Only remove inactive sets after the rollout is available.
    std::sort(retired.begin(), retired.end(), [](const auto* a, const auto* b) { return a->revision > b->revision; });
    for (size_t i = static_cast<size_t>(policy.history_limit); i < retired.size(); ++i) {
        auto result = store_.remove(retired[i]->key, retired[i]->version);
        if (!result.ok() && result.code != storage::StatusCode::NotFound) return result;
    }
    return Status::Ok();
}

void DeploymentHistory::collect_orphans(storage::Store& store, const std::set<std::string>& live) {
    std::vector<std::pair<std::string, uint64_t>> remove;
    auto read = store.visit_versioned(models::kReplicaSets, [&](const std::string& key, const std::string& raw, uint64_t version) {
        JsonValue refs;
        std::string why;
        const auto meta = models::member_view(raw, "metadata");
        const auto owners = models::member_view(meta, "ownerReferences");
        if (!version || owners.empty() || !models::parse_json(owners, refs, why)) return true;
        for (const auto& ref : refs.items()) {
            if (ref.get_bool("controller") && ref.get_string("kind") == "Deployment" &&
                !live.count(ref.get_string("uid"))) remove.emplace_back(key, version);
        }
        return true;
    });
    if (read.ok()) for (const auto& item : remove) store.remove(item.first, item.second);
}

} // namespace kube32::controller
