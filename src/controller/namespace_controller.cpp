#include "controller/namespace_controller.hpp"

#include "models/cronjob.hpp"
#include "models/job.hpp"
#include "models/label_selector.hpp"
#include "models/migration.hpp"
#include "models/volume.hpp"
#include "osal/thread.hpp"

#include <algorithm>
#include <set>

namespace kube32::controller {
namespace {

using models::JsonType;
using models::JsonValue;
using models::str_cat;
using storage::Status;
using storage::StatusCode;
using storage::Store;

constexpr const char* kSystem[] = {"default", "kube-system", "kube-public", "kube-node-lease", "kube32-cluster"};
constexpr const char* kFinalizer = "kubernetes";

// Stop the sources of new Pods first. Retain credentials, network policies
// and volume bindings until the last bound Pod has actually left the store.
enum class Stage { Owners, Pods, Remaining };
struct Collection {
    const char* prefix;
    Stage stage;
};
constexpr Collection kCollections[] = {
    {models::kCronPrefix, Stage::Owners}, {"/registry/jobs/", Stage::Owners},
    {"/registry/daemonsets/", Stage::Owners}, {"/registry/deployments/", Stage::Owners},
    {"/registry/devices/", Stage::Owners}, {models::kCheckpointPrefix, Stage::Owners},
    {"/registry/pods/", Stage::Pods},
    {"/registry/services/", Stage::Remaining}, {"/registry/ingresses/", Stage::Remaining},
    {"/registry/networkpolicies/", Stage::Remaining}, {"/registry/poddisruptionbudgets/", Stage::Remaining},
    {models::kClaimPrefix, Stage::Remaining}, {"/registry/configmaps/", Stage::Remaining},
    {"/registry/secrets/", Stage::Remaining}, {"/registry/leases/", Stage::Remaining},
    {"/registry/events/", Stage::Remaining},
};

std::string_view namespace_of(std::string_view key) {
    for (const auto& c : kCollections) {
        if (key.rfind(c.prefix, 0) != 0) continue;
        key.remove_prefix(std::char_traits<char>::length(c.prefix));
        const auto slash = key.find('/');
        if (slash != std::string_view::npos) return key.substr(0, slash);
        break;
    }
    return {};
}

JsonValue text(const std::string& s) {
    return {JsonType::String, false, 0, s, {}, {}};
}

JsonValue& child(JsonValue& doc, const char* name, JsonType kind = JsonType::Object) {
    auto* field = doc.get_mut(name);
    if (!field || field->type != kind) {
        JsonValue fresh;
        fresh.type = kind;
        doc.set(name, std::move(fresh));
        field = doc.get_mut(name);
    }
    return *field;
}

bool contains(const JsonValue* list, const std::string& value) {
    if (!list) return false;
    for (const auto& item : list->arr_val) if (item.str_val == value) return true;
    return false;
}

bool qualified_finalizer(std::string_view name) {
    const auto slash = name.find('/');
    if (slash == std::string_view::npos || slash > 253) return false;
    auto domain = name.substr(0, slash);
    for (;;) {
        const auto dot = domain.find('.');
        if (!models::valid_namespace_name(domain.substr(0, dot))) return false;
        if (dot == std::string_view::npos) break;
        domain.remove_prefix(dot + 1);
    }
    name.remove_prefix(slash + 1);
    constexpr auto chars = "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789._-";
    constexpr std::string_view punctuation = "._-";
    return !name.empty() && name.size() <= 63 && name.find_first_not_of(chars) == std::string_view::npos &&
           punctuation.find(name.front()) == std::string_view::npos && punctuation.find(name.back()) == std::string_view::npos;
}

std::string validate_finalizers(const JsonValue* list) {
    if (!list || list->is_null()) return {};
    if (!list->is_array()) return "finalizers must be an array";
    for (const auto& f : list->arr_val) {
        const auto& s = f.str_val;
        if (!f.is_string() || (s != kFinalizer && !qualified_finalizer(s)))
            return "expected a qualified finalizer name";
    }
    return {};
}

void mark_deleting(JsonValue& meta, int64_t grace) {
    const auto now = models::now_rfc3339();
    if (!now.empty()) meta.set("deletionTimestamp", text(now));
    JsonValue n;
    n.type = JsonType::Number;
    n.num_val = static_cast<double>(grace);
    meta.set("deletionGracePeriodSeconds", std::move(n));
}

Status ensure_one(Store& store, const std::string& name) {
    const auto key = str_cat({kNamespaceRoot, name});
    std::string json;
    auto found = store.get(key, json);
    if (found.code != StatusCode::NotFound) return found;
    JsonValue doc;
    doc.type = JsonType::Object;
    doc.set("apiVersion", text("v1"));
    doc.set("kind", text("Namespace"));
    auto& meta = child(doc, "metadata");
    meta.set("name", text(name));
    meta.set("uid", text(models::generate_uid()));
    const auto now = models::now_rfc3339();
    if (!now.empty()) meta.set("creationTimestamp", text(now));
    child(meta, "labels").set("kubernetes.io/metadata.name", text(name));
    prepare_namespace(doc);
    auto saved = store.put(key, doc.to_string(), false);
    return saved.code == StatusCode::AlreadyExists ? Status::Ok() : saved;
}

} // namespace

bool protected_namespace(std::string_view name) {
    for (const auto* sys : kSystem) if (name == sys) return true;
    return false;
}

bool terminating_namespace(const JsonValue& doc) {
    const auto* status = doc.get("status");
    const auto* meta = doc.get("metadata");
    return (status && status->get_string("phase") == "Terminating") ||
           (meta && (!meta->get_string("deletionTimestamp").empty() || meta->get("deletionGracePeriodSeconds")));
}

Status admit_namespaced_create(Store& store, const std::string& key) {
    const auto ns = namespace_of(key);
    if (ns.empty()) return Status::Ok();
    std::string json;
    auto found = store.get(str_cat({kNamespaceRoot, ns}), json);
    if (found.code == StatusCode::NotFound) return Status::NotFound(str_cat({"namespaces \"", ns, "\" not found"}));
    if (!found.ok()) return found;
    // No JSON tree on the normal creation path. The API serializes both
    // markers itself. Check the actual fields if a label also mentions one.
    if (json.find("Terminating") == std::string::npos && json.find("deletionTimestamp") == std::string::npos &&
        json.find("deletionGracePeriodSeconds") == std::string::npos) return Status::Ok();
    JsonValue doc;
    std::string error;
    if (!models::parse_json(json, doc, error)) return Status::InternalError("Cannot read Namespace");
    if (terminating_namespace(doc))
        return Status::Forbidden(str_cat({"unable to create new content in namespace ", ns, " because it is being terminated"}));
    return Status::Ok();
}

Status initialize_namespaces(Store& store) {
    // Older releases accepted manifests without a Namespace record. Recover
    // one per distinct namespace before enabling admission. Never infer a
    // name from user-supplied metadata or rewrite an existing Namespace.
    store.set_create_check(admit_namespaced_create);
    for (const auto* name : kSystem) {
        auto seeded = ensure_one(store, name);
        if (!seeded.ok()) return seeded;
    }
    std::set<std::string, std::less<>> names;
    auto read = store.visit("/registry/", [&](const std::string& key, const std::string&) {
        const auto ns = namespace_of(key);
        if (!ns.empty() && !protected_namespace(ns) && !names.count(ns) && models::valid_namespace_name(ns))
            names.emplace(ns);
        return true;
    });
    if (!read.ok()) return read;
    for (const auto& name : names) {
        auto recovered = ensure_one(store, name);
        if (!recovered.ok()) return recovered;
    }
    return Status::Ok();
}

std::string prepare_namespace(JsonValue& doc) {
    if (const auto* spec = doc.get("spec"); spec && !spec->is_null() && !spec->is_object()) return "spec must be an object";
    auto& meta = child(doc, "metadata");
    if (auto error = validate_finalizers(meta.get("finalizers")); !error.empty()) return error;
    meta.remove("namespace");
    meta.remove("deletionTimestamp");
    meta.remove("deletionGracePeriodSeconds");
    auto& spec = child(doc, "spec");
    if (auto error = validate_finalizers(spec.get("finalizers")); !error.empty()) return error;
    auto& list = child(spec, "finalizers", JsonType::Array);
    if (!contains(&list, kFinalizer)) list.arr_val.push_back(text(kFinalizer));
    doc.remove("status");
    child(doc, "status").set("phase", text("Active"));
    return {};
}

void mark_namespace_deleting(JsonValue& doc) {
    mark_deleting(child(doc, "metadata"), 0);
    auto& list = child(child(doc, "spec"), "finalizers", JsonType::Array);
    if (!contains(&list, kFinalizer)) list.arr_val.push_back(text(kFinalizer));
    child(doc, "status").set("phase", text("Terminating"));
}

std::string update_namespace(const JsonValue& old, JsonValue& next, bool finalize) {
    const auto* prior_meta = old.get("metadata");
    const auto* spec = old.get("spec");
    const auto* list = spec ? spec->get("finalizers") : nullptr;
    if (!prior_meta) return "stored Namespace has no metadata";
    if (finalize) {
        const auto* desired = next.get("spec");
        const auto* pending = desired ? desired->get("finalizers") : nullptr;
        if (!desired || !desired->is_object()) return "spec must be an object";
        if (auto error = validate_finalizers(pending); !error.empty()) return error;
        JsonValue kept;
        kept.type = JsonType::Array;
        if (pending && pending->is_array()) kept = *pending;
        for (const auto& f : kept.arr_val)
            if (!contains(list, f.str_val)) return "finalization may only remove finalizers";
        // A client may finish its own cleanup, never skip the content sweep.
        if (contains(list, kFinalizer) && !contains(&kept, kFinalizer)) kept.arr_val.push_back(text(kFinalizer));
        next = old;
        child(next, "spec").set("finalizers", std::move(kept));
        return {};
    }

    auto& meta = child(next, "metadata");
    if (auto error = validate_finalizers(meta.get("finalizers")); !error.empty()) return error;
    if (terminating_namespace(old)) {
        if (const auto* requested = meta.get("finalizers")) {
            for (const auto& f : requested->arr_val)
                if (!contains(prior_meta->get("finalizers"), f.str_val)) return "cannot add finalizers to a terminating Namespace";
        }
    }
    for (const char* field : {"uid", "creationTimestamp", "generation", "deletionTimestamp", "deletionGracePeriodSeconds"}) {
        if (const auto* value = prior_meta->get(field)) meta.set(field, *value);
        else meta.remove(field);
    }
    meta.remove("namespace");
    if (const auto* status = old.get("status")) next.set("status", *status);
    else next.remove("status");
    if (spec) next.set("spec", *spec);
    else next.remove("spec");
    return {};
}

namespace {
constexpr size_t kBatch = 8;
struct Action {
    std::string key;
    uint64_t version;
    int64_t grace;   // -1 removes immediately, otherwise start graceful deletion
};

// Owners are gone before Pod cleanup, so an orphan Job result can no
// longer be consumed. The last Pod goes before PVC protection is released.
bool external_finalizer(const Collection& c, const JsonValue& meta) {
    if (const auto* list = meta.get("finalizers")) {
        for (const auto& f : list->arr_val) {
            if (c.stage == Stage::Pods && f.str_val == models::kJobTracking) continue;
            if (std::string_view(c.prefix) == models::kClaimPrefix && f.str_val == "kubernetes.io/pvc-protection") continue;
            return true;
        }
    }
    return false;
}

struct Sweep {
    std::vector<Action> batch;
    std::string waiting;
    bool finalizers{false};
    bool failed{false};

    void consider(const Collection& c, const std::string& key, const std::string& json, uint64_t version) {
        if (waiting.empty()) waiting = key.substr(sizeof("/registry/") - 1);
        int64_t grace = -1;
        if (c.stage == Stage::Pods || json.find("\"finalizers\"") != std::string::npos) {
            JsonValue doc;
            std::string error;
            if (!version || !models::parse_json(json, doc, error) || !doc.get("metadata")) {
                failed = true;
                return;
            }
            const auto& meta = *doc.get("metadata");
            const bool held = external_finalizer(c, meta);
            if (held) {
                finalizers = true;
                if (meta.get("deletionGracePeriodSeconds") || !meta.get_string("deletionTimestamp").empty()) return;
                grace = 0;
            }
            if (c.stage == Stage::Pods) {
                const auto* spec = doc.get("spec");
                const auto node = spec ? spec->get_string("nodeName") : "";
                const auto* st = doc.get("status");
                const auto phase = st ? st->get_string("phase") : "";
                if (!node.empty() && node != "<none>" && phase != "Failed" && phase != "Succeeded") {
                    if (!meta.get_string("deletionTimestamp").empty()) return;
                    // As on ordinary Pod DELETE, let the kubelet observe
                    // termination and stop the task before it removes the Pod.
                    if (!models::now_rfc3339().empty()) grace = std::max<int64_t>(0, spec->get_int("terminationGracePeriodSeconds", 30));
                }
            }
        }
        if (!version) failed = true;
        else batch.push_back({key, version, grace});
    }

    void collect(Store& store, const std::string& ns) {
        for (Stage stage : {Stage::Owners, Stage::Pods, Stage::Remaining}) {
            for (const auto& c : kCollections) {
                if (c.stage != stage) continue;
                auto result = store.visit_versioned(str_cat({c.prefix, ns, "/"}),
                    [&](const std::string& key, const std::string& json, uint64_t version) {
                        consider(c, key, json, version);
                        return batch.size() < kBatch;
                    });
                if (!result.ok()) failed = true;
                if (failed || batch.size() == kBatch) return;
            }
            if (!waiting.empty()) return;
        }
    }

    void apply(Store& store) {
        for (const auto& item : batch) {
            osal::Thread::yield();
            if (item.grace < 0) {
                auto result = store.remove(item.key, item.version);
                if (!result.ok() && result.code != StatusCode::NotFound && result.code != StatusCode::VersionConflict) failed = true;
                continue;
            }
            std::string json, error;
            uint64_t version = 0;
            JsonValue doc;
            auto found = store.get_extended(item.key, json, &version);
            if (!found.ok() || version != item.version) continue;
            if (!models::parse_json(json, doc, error) || !doc.get("metadata")) {
                failed = true;
                continue;
            }
            mark_deleting(*doc.get_mut("metadata"), item.grace);
            auto result = store.put_extended(item.key, doc.to_string(), true, true, version);
            if (!result.ok() && result.code != StatusCode::VersionConflict) failed = true;
        }
    }
};

void report_wait(Store& store, const std::string& key, uint64_t version, JsonValue& doc, const Sweep& sweep) {
    const char* type = sweep.failed ? "NamespaceDeletionContentFailure" :
                       sweep.finalizers ? "NamespaceFinalizersRemaining" : "NamespaceContentRemaining";
    auto& conditions = child(child(doc, "status"), "conditions", JsonType::Array);
    const std::string message = sweep.waiting.empty() ? "Waiting for namespace finalizers" : "Waiting for " + sweep.waiting;
    if (conditions.arr_val.size() == 1 && conditions.arr_val.front().get_string("type") == type &&
        conditions.arr_val.front().get_string("message") == message) return;
    JsonValue condition;
    condition.type = JsonType::Object;
    condition.set("type", text(type));
    condition.set("status", text("True"));
    condition.set("reason", text(sweep.failed ? "ContentDeletionFailed" :
                                 sweep.finalizers ? "SomeFinalizersRemain" : "SomeResourcesRemain"));
    condition.set("message", text(message));
    const auto now = models::now_rfc3339();
    if (!now.empty()) condition.set("lastTransitionTime", text(now));
    conditions.arr_val.clear();
    conditions.arr_val.push_back(std::move(condition));
    store.put_extended(key, doc.to_string(), true, true, version);
}

void reconcile_one(Store& store, const std::string& key) {
    const std::string ns = key.substr(sizeof(kNamespaceRoot) - 1);
    if (!models::valid_namespace_name(ns) || protected_namespace(ns)) return;
    uint64_t version = 0;
    std::string json, error;
    JsonValue doc;
    if (!store.get_extended(key, json, &version).ok() || !version || !models::parse_json(json, doc, error)) return;
    const auto* meta = doc.get("metadata");
    const auto* status = doc.get("status");
    // The phase alone was writable by clients of earlier releases.
    if (!meta || !meta->get("deletionGracePeriodSeconds") || !status || status->get_string("phase") != "Terminating") return;
    // Persist intent before destroying content, including after a failed
    // API commit. The namespace stays closed to new keys for the whole pass.
    if (!store.commit().ok()) return;
    Sweep sweep;
    sweep.collect(store, ns);
    if (!sweep.failed && !sweep.batch.empty()) sweep.apply(store);
    if (sweep.failed || !sweep.waiting.empty()) {
        // Avoid rewriting Namespace status once for every short batch.
        if (sweep.failed || sweep.batch.empty()) report_wait(store, key, version, doc, sweep);
        store.commit();
        return;
    }

    // A kubelet may have removed the last Pod during the scan. Persist
    // those changes too before the name becomes available for reuse.
    if (!store.commit().ok()) return;
    auto* spec = doc.get_mut("spec");
    auto* list = spec ? spec->get_mut("finalizers") : nullptr;
    const auto* extra = meta->get("finalizers");
    if (list) {
        auto& values = list->arr_val;
        values.erase(std::remove_if(values.begin(), values.end(), [](const JsonValue& f) {
            return f.str_val == kFinalizer;
        }), values.end());
    }
    if ((list && !list->arr_val.empty()) || (extra && !extra->arr_val.empty())) {
        sweep.finalizers = true;
        report_wait(store, key, version, doc, sweep);
    } else {
        store.remove(key, version);
    }
    store.commit();
}
} // namespace

bool reconcile_namespaces(Store& store) {
    std::vector<std::string> pending;
    auto read = store.visit(kNamespaceRoot, [&](const std::string& key, const std::string& json) {
        if (json.find("\"Terminating\"") != std::string::npos && json.find("\"deletionGracePeriodSeconds\"") != std::string::npos)
            pending.push_back(key);
        return true;
    });
    if (!read.ok()) return true;
    for (const auto& key : pending) {
        osal::Thread::yield();
        reconcile_one(store, key);
    }
    return !pending.empty();
}

} // namespace kube32::controller
