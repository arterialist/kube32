#include "controller/controller_revision.hpp"
#include "models/daemonset.hpp"
#include "models/json_view.hpp"

#include <algorithm>
#include <vector>

namespace kube32::controller {
namespace {
using models::JsonType;
using models::JsonValue;
using storage::Status;

struct Revision {
    std::string key, hash;
    uint64_t version;
    int64_t number;
};

JsonValue object() { JsonValue v; v.type = JsonType::Object; return v; }
JsonValue text(std::string s) { JsonValue v; v.type = JsonType::String; v.str_val = std::move(s); return v; }
JsonValue number(int64_t n) { JsonValue v; v.type = JsonType::Number; v.num_val = static_cast<double>(n); return v; }
JsonValue yes() { JsonValue v; v.type = JsonType::Boolean; v.bool_val = true; return v; }

// Keep the original DaemonSet hash. Upgrading the control plane must
// not restart the drivers already running on every board.
std::string template_revision(const std::string& json) {
    uint32_t h = 2166136261u;
    for (unsigned char c : json) { h ^= c; h *= 16777619u; }
    constexpr char alphabet[] = "bcdfghjklmnpqrstvwxz2456789";
    std::string out;
    for (int i = 0; i < 10; ++i) {
        out += alphabet[h % 27];
        h /= 27;
        if (!h) h = 2166136261u ^ static_cast<uint32_t>(i);
    }
    return out;
}

JsonValue make_revision(const JsonValue& owner, const std::string& kind, const JsonValue& tmpl,
                        const std::string& name, const std::string& hash, int64_t revision) {
    auto meta = object();
    meta.set("name", text(name));
    meta.set("namespace", text(owner.get_string("namespace", "default")));
    meta.set("uid", text(models::generate_uid()));
    if (auto now = models::now_rfc3339(); !now.empty()) meta.set("creationTimestamp", text(std::move(now)));
    auto labels = object();
    const auto* tm = tmpl.get("metadata");
    if (const auto* l = tm ? tm->get("labels") : nullptr; l && l->is_object()) labels = *l;
    labels.set(models::kRevisionLabel, text(hash));
    meta.set("labels", std::move(labels));
    constexpr char cause[] = "kubernetes.io/change-cause";
    const auto* annotations = owner.get("annotations");
    if (const auto* value = annotations ? annotations->get(cause) : nullptr) {
        auto a = object();
        a.set(cause, *value);
        meta.set("annotations", std::move(a));
    }
    auto ref = object();
    ref.set("apiVersion", text("apps/v1"));
    ref.set("kind", text(kind));
    ref.set("name", text(owner.get_string("name")));
    ref.set("uid", text(owner.get_string("uid")));
    ref.set("controller", yes());
    ref.set("blockOwnerDeletion", yes());
    JsonValue refs;
    refs.type = JsonType::Array;
    refs.arr_val.push_back(std::move(ref));
    meta.set("ownerReferences", std::move(refs));

    // kubectl applies data as a strategic merge patch. Replacement also
    // removes fields introduced since this template was recorded.
    auto patch = tmpl;
    patch.set("$patch", text("replace"));
    auto spec = object(), data = object(), result = object();
    spec.set("template", std::move(patch));
    data.set("spec", std::move(spec));
    result.set("kind", text("ControllerRevision"));
    result.set("apiVersion", text("apps/v1"));
    result.set("metadata", std::move(meta));
    result.set("revision", number(revision));
    result.set("data", std::move(data));
    return result;
}

} // namespace

Status record_controller_revision(storage::Store& store, const JsonValue& owner, const std::string& kind,
                                  int64_t history_limit, const std::set<std::string>& in_use, std::string& hash) {
    const auto& meta = *owner.get("metadata");
    const auto uid = meta.get_string("uid");
    const auto& tmpl = *owner.get("spec")->get("template");
    const auto prefix = std::string(models::kControllerRevisions) + meta.get_string("namespace", "default") + "/";
    std::vector<Revision> records;
    int64_t latest = 0, matching = 0;
    bool valid = true;
    auto read = store.visit_versioned(prefix, [&](const std::string& key, const std::string& raw, uint64_t version) {
        if (raw.find(uid) == std::string::npos) return true;
        JsonValue doc;
        std::string why;
        if (!models::parse_json(raw, doc, why)) { valid = false; return false; }
        if (!models::has_owner(doc, kind, uid)) return true;
        const auto* labels = doc.get("metadata")->get("labels");
        auto label = labels ? labels->get_string(models::kRevisionLabel) : "";
        const auto revision = doc.get_int("revision");
        auto* data = doc.get_mut("data");
        auto* spec = data ? data->get_mut("spec") : nullptr;
        auto* saved = spec ? spec->get_mut("template") : nullptr;
        if (!version || label.empty() || revision < 1 || !saved || saved->get_string("$patch") != "replace") {
            valid = false;
            return false;
        }
        saved->remove("$patch");
        if (revision > matching && models::json_equal(tmpl, *saved)) {
            matching = revision;
            hash = label;
        }
        latest = std::max(latest, revision);
        records.push_back({key, std::move(label), version, revision});
        return true;
    });
    if (!read.ok()) return read;
    if (!valid) return Status::InternalError("Cannot read ControllerRevision");
    if (latest >= 9007199254740991LL && matching != latest) return Status::InternalError("Revision number exhausted");

    if (!matching) {
        const auto first = template_revision(tmpl.to_string());
        // A StatefulSet Pod uses the full revision name as a label.
        const size_t max_name = kind == "StatefulSet" ? 63 : 253;
        auto base = meta.get_string("name").substr(0, max_name - 1 - first.size());
        while (!base.empty() && (base.back() == '.' || base.back() == '-')) base.pop_back();
        Status result = Status::AlreadyExists();
        for (unsigned trial = 0; trial < 8; ++trial) {
            const auto suffix = trial ? template_revision(first + uid + std::to_string(trial)) : first;
            const auto name = base + "-" + suffix;
            hash = kind == "StatefulSet" ? name : suffix;
            auto doc = make_revision(meta, kind, tmpl, name, hash, latest + 1);
            result = store.put_extended(prefix + name, doc.to_string(), false, true);
            if (result.code != storage::StatusCode::AlreadyExists) break;
        }
        if (!result.ok()) return result;
    } else if (matching != latest) {
        // A rollback promotes the existing immutable template. Keep its
        // name, UID and Pod label, and advance the rollout number.
        for (const auto& r : records) {
            if (r.hash != hash) continue;
            std::string raw, why;
            uint64_t version = 0;
            auto result = store.get_extended(r.key, raw, &version);
            if (!result.ok()) return result;
            if (version != r.version) return Status::VersionConflict();
            JsonValue doc;
            if (!models::parse_json(raw, doc, why)) return Status::InternalError("Cannot read ControllerRevision");
            doc.set("revision", number(latest + 1));
            result = store.put_extended(r.key, doc.to_string(), true, true, version);
            if (!result.ok()) return result;
            break;
        }
    }

    std::sort(records.begin(), records.end(), [](const Revision& a, const Revision& b) { return a.number > b.number; });
    for (const auto& r : records) {
        if (r.hash == hash) continue;
        if (history_limit > 0) { --history_limit; continue; }
        if (in_use.count(r.hash)) continue;
        const auto result = store.remove(r.key, r.version);
        if (!result.ok() && result.code != storage::StatusCode::NotFound) return result;
    }
    return Status::Ok();
}

void collect_controller_revisions(storage::Store& store, const std::set<std::string>& live_uids) {
    std::vector<std::pair<std::string, uint64_t>> remove;
    auto read = store.visit_versioned(models::kControllerRevisions, [&](const std::string& key, const std::string& raw, uint64_t version) {
        JsonValue refs;
        std::string why;
        auto owners = models::member_view(models::member_view(raw, "metadata"), "ownerReferences");
        if (!version || owners.empty() || !models::parse_json(owners, refs, why)) return true;
        for (const auto& ref : refs.arr_val) {
            const auto kind = ref.get_string("kind");
            if (ref.get_bool("controller") && (kind == "DaemonSet" || kind == "StatefulSet") &&
                !live_uids.count(ref.get_string("uid")))
                remove.emplace_back(key, version);
        }
        return true;
    });
    if (read.ok()) for (const auto& item : remove) store.remove(item.first, item.second);
}

} // namespace kube32::controller
