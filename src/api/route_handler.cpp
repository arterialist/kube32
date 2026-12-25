#include "api/route_handler.hpp"
#include "api/access_control.hpp"
#include "api/worker_access.hpp"
#include "api/firmware_api.hpp"
#include "models/firmware.hpp"
#include "osal/sha256.hpp"
#include <cstdio>
#include "api/table_serializer.hpp"
#include "api/selectors.hpp"
#include "api/watch_hub.hpp"
#include "api/version_info.hpp"
#include "api/discovery.hpp"
#include "controller/disruption_budget.hpp"
#include "controller/local_volume.hpp"
#include "controller/namespace_controller.hpp"
#include "controller/resource_quota.hpp"
#include "controller/limit_range.hpp"
#include "models/finalizers.hpp"
#include "models/image.hpp"
#include "controller/cronjob_controller.hpp"
#include "models/kube_models.hpp"
#include "models/managed_fields.hpp"
#include "models/device.hpp"
#include "models/deployment.hpp"
#include "models/daemonset.hpp"
#include "models/statefulset.hpp"
#include "models/autoscaler.hpp"
#include "models/job.hpp"
#include "models/probe.hpp"
#include "models/volume.hpp"
#include "models/kube_lease.hpp"
#include "models/migration.hpp"
#include "models/tolerations.hpp"
#include "models/placement.hpp"
#include "models/resources.hpp"
#include "models/label_selector.hpp"
#include "models/service.hpp"
#include "runtime/wasm_runtime.hpp"
#include "net/network_policy.hpp"
#include "runtime/pod_log.hpp"
#include "runtime/pod_snapshot.hpp"
#include "storage/persist_policy.hpp"
#include "api/protobuf_body.hpp"
#include "osal/socket.hpp"
#include "osal/system.hpp"
#include "osal/thread.hpp"

#include <algorithm>
#include <atomic>
#include <cctype>
#include <cstring>
#include <iterator>
#include <map>

namespace kube32::api {

using models::jstr;
using models::jnum;

namespace {

struct ApplyRequest {
    models::ApplyOptions options;
    ResourceInfo info{};
    std::string conflict_field;
    std::string name;
    std::string ns;
    bool absent{false};
};

// Per-request state shared by the handlers of one request on one worker
// thread. Nested requests restore the previous dry-run setting.
struct RequestState {
    bool dry_run{false};
    const Account* account{nullptr};
    const WorkerIdentity* worker{nullptr};
    std::unique_ptr<ApplyRequest> apply;
};
thread_local RequestState* t_request = nullptr;

struct RequestScope {
    RequestState state;
    RequestState* previous;
    RequestScope() : previous(t_request) { t_request = &state; }
    ~RequestScope() { t_request = previous; }
};

bool dry_run() { return t_request && t_request->dry_run; }
ApplyRequest* applying() { return t_request ? t_request->apply.get() : nullptr; }
const WorkerIdentity* worker() { return t_request ? t_request->worker : nullptr; }
HttpResponse worker_denied() {
    return RouteHandler::make_status(403, "Forbidden", "Outside this worker's assignments");
}
StreamGrant stream_grant() { return t_request && t_request->account ? t_request->account->grant : StreamGrant{}; }

bool valid_resource_segment(std::string_view name, size_t limit = 253) {
    if (name.empty() || name.size() > limit || name == "." || name == "..") return false;
    for (unsigned char c : name) {
        if (c <= 32 || c == 127 || c == '/' || c == '%' || c == '?' || c == '#') return false;
    }
    return true;
}

// An omitted field is defaulted from the URL. Reject a conflicting value
// before applying defaults so no object can escape its registry prefix.
bool matches_path(const models::JsonValue& meta, const std::string& name, const std::string& ns) {
    const auto* n = meta.get("name");
    const auto* space = meta.get("namespace");
    return (!n || (n->is_string() && n->string() == name)) &&
           (!space || (space->is_string() && (space->string().empty() || space->string() == ns)));
}

void restore_identity(const models::JsonValue& old, models::JsonValue& meta, const std::string& name, const std::string& ns) {
    meta.set("name", jstr(name));
    if (ns.empty()) meta.remove("namespace");
    else meta.set("namespace", jstr(ns));
    const auto* stored = old.get("metadata");
    for (const char* field : {"uid", "creationTimestamp", "deletionTimestamp", "deletionGracePeriodSeconds"}) {
        const auto* value = stored ? stored->get(field) : nullptr;
        if (value) meta.set(field, *value);
        else meta.remove(field);
    }
}

// The same fields can occur on the object or in DeleteOptions.preconditions.
bool identity_matches(const models::JsonValue* conditions, const std::string& uid, uint64_t version) {
    if (!conditions || conditions->is_null()) return true;
    if (!conditions->is_object()) return false;
    const auto* id = conditions->get("uid");
    if (id && (!id->is_string() || id->string() != uid)) return false;
    const auto* rv = conditions->get("resourceVersion");
    return !rv || (rv->is_string() && rv->string() == std::to_string(version));
}

bool matches_node(const HttpRequest& req, const models::JsonValue& pod) {
    std::string node;
    if (!query_param(req.query_string, "nodeName", node)) return true;
    const auto* spec = pod.get("spec");
    return spec && !node.empty() && spec->get_string("nodeName") == node;
}

// A store write that did not happen, as kube-apiserver reports it: a full
// object store is a 500 with the reason, a lost race on create a 409.
HttpResponse store_failure(const storage::Status& s, const std::string& plural, const std::string& name) {
    if (s.code == storage::StatusCode::NotFound)
        return RouteHandler::make_status(404, "NotFound", s.message, name, plural);
    if (s.code == storage::StatusCode::Forbidden)
        return RouteHandler::make_status(403, "Forbidden", s.message, name, plural);
    if (s.code == storage::StatusCode::InvalidArgument)
        return RouteHandler::make_status(422, "Invalid", s.message, name, plural);
    if (s.code == storage::StatusCode::AlreadyExists) {
        return RouteHandler::make_status(409, "AlreadyExists", plural + " \"" + name + "\" already exists", name, plural);
    }
    if (s.code == storage::StatusCode::VersionConflict) {
        return RouteHandler::make_status(409, "Conflict", "Operation cannot be fulfilled on " + plural + " \"" + name +
                                         "\": the object has been modified; please apply your changes to the latest version and try again",
                                         name, plural);
    }
    return RouteHandler::make_status(500, "InternalError", s.message.empty() ? "the object store refused the write" : s.message, name, plural);
}

// Server-owned fields across an update, as kube-apiserver keeps them: uid
// and creationTimestamp stay, metadata.generation counts spec changes, and
// a main-resource PUT that leaves out status keeps the stored one.
void carry_server_fields(const models::JsonValue& old_doc, models::JsonValue& doc, bool keep_status) {
    const models::JsonValue* om = old_doc.get("metadata");
    models::JsonValue* nm = doc.get_mut("metadata");
    if (!nm || !nm->is_object()) {
        models::JsonValue m(models::JsonType::Object);
        doc.set("metadata", std::move(m));
        nm = doc.get_mut("metadata");
    }
    if (om) {
        if (nm->get_string("uid", "").empty() && !om->get_string("uid", "").empty()) nm->set("uid", jstr(om->get_string("uid", "")));
        if (nm->get_string("creationTimestamp", "").empty() && !om->get_string("creationTimestamp", "").empty())
            nm->set("creationTimestamp", jstr(om->get_string("creationTimestamp", "")));
    }
    const models::JsonValue* os = old_doc.get("spec");
    auto* ns = doc.get_mut("spec");
    if (os || ns) {
        int64_t gen = om ? om->get_int("generation", 1) : 1;
        if (gen < 1) gen = 1;
        // Keep the deployed template's wire order when a client rewrites
        // its keys. The revision label is a hash of the serialized template.
        const auto* prior = os ? os->get("template") : nullptr;
        auto* next = ns ? ns->get_mut("template") : nullptr;
        if (prior && next && models::json_equal(*prior, *next)) *next = *prior;
        if (!os || !ns || !models::json_equal(*os, *ns)) ++gen;
        nm->set("generation", jnum(static_cast<double>(gen)));
    }
    if (keep_status && !doc.get("status")) {
        if (const models::JsonValue* st = old_doc.get("status")) doc.set("status", *st);
    }
}

// A read-modify-write of a stored object writes only if the object is still
// at the version it read: when another write came between (the kubelet's
// status update and kubectl delete, a heartbeat and an annotation patch), it
// reads and modifies the newer object again, as kube-apiserver retries an
// update on a conflict. Neither change is lost.
constexpr int kUpdateAttempts = 64;

bool retry_update(const storage::Status& s, int attempt) {
    if (s.code != storage::StatusCode::VersionConflict || attempt + 1 >= kUpdateAttempts) return false;
    osal::Thread::yield();
    return true;
}

// A writer that keeps losing the race for an object (a delete reading a
// large pod while a kubelet streams status patches) takes the write turn
// after kTurnAfter conflicts: it closes a gate that every other optimistic
// writer waits at before its next attempt, so its own read and write meet
// no other. One atomic load per attempt when nobody holds the turn.
constexpr int kTurnAfter = 8;
std::atomic<bool> g_turn_held{false};
osal::Mutex g_turn;

class WriteTurn {
public:
    WriteTurn() = default;
    WriteTurn(const WriteTurn&) = delete;
    WriteTurn& operator=(const WriteTurn&) = delete;
    ~WriteTurn() {
        if (holding_) {
            g_turn_held.store(false);
            g_turn.unlock();
        }
    }
    // Before reading the object: wait while another writer holds the turn
    void wait() {
        if (!holding_ && g_turn_held.load()) {
            g_turn.lock();
            g_turn.unlock();
        }
    }
    // retry_update, taking the turn once the writer has lost often enough
    bool retry(const storage::Status& s, int attempt) {
        if (!retry_update(s, attempt)) return false;
        if (!holding_ && attempt + 1 >= kTurnAfter) {
            g_turn.lock();
            holding_ = true;
            g_turn_held.store(true);
        }
        return true;
    }

private:
    bool holding_{false};
};

// Controllers write status while clients change desired state. Read each
// attempt afresh, but bind the request to the first incarnation we saw.
// A successful read supplies the version for the conditional write below.
class ObjectWrite {
public:
    bool read(storage::Store& store, const std::string& key, const std::string& plural, const std::string& name,
              models::JsonValue& doc, HttpResponse& failure) {
        turn_.wait();
        std::string stored, err;
        auto s = store.get_extended(key, stored, &version);
        if (!s.ok()) {
            if (!attempt_ && s.code == storage::StatusCode::NotFound && applying()) applying()->absent = true;
            failure = s.code == storage::StatusCode::NotFound
                ? RouteHandler::make_status(404, "NotFound", plural + " \"" + name + "\" not found", name, plural)
                : store_failure(s, plural, name);
            return false;
        }
        if (!models::parse_json(stored, doc, err) || !doc.get("metadata")) {
            failure = RouteHandler::make_status(500, "InternalError", "Cannot parse stored object");
            return false;
        }
        auto current = doc.get("metadata")->get_string("uid");
        if (!attempt_) uid = std::move(current);
        else if (uid.empty() || uid != current) {
            failure = store_failure(storage::Status::VersionConflict(), plural, name);
            return false;
        }
        return true;
    }
    bool first_attempt() const { return !attempt_; }
    bool retry(const storage::Status& s) {
        if (!turn_.retry(s, attempt_)) return false;
        ++attempt_;
        return true;
    }

    std::string uid;
    uint64_t version{0};
private:
    WriteTurn turn_;
    int attempt_{0};
};

// A finalizer release and the resulting removal are one conditional
// operation. A racing edit or a same-name replacement wins the CAS.
storage::Status save_or_finalize(storage::Store& store, const std::string& key,
                                 const models::JsonValue& doc, const models::FinalizerGuard& guard,
                                 const std::string& json, uint64_t version, uint64_t* written,
                                 bool can_finalize = true) {
    const auto* meta = doc.get("metadata");
    if (auto why = guard.validate(meta); !why.empty()) return storage::Status::InvalidArgument(why);
    if (can_finalize && guard.released(meta)) {
        *written = version;
        return store.remove(key, version);
    }
    return store.put_extended(key, json, true, true, version, written);
}

HttpResponse protected_revision() {
    return RouteHandler::make_status(405, "MethodNotAllowed", "Change the owning Deployment to modify this ReplicaSet");
}

HttpResponse delete_object(storage::Store& store, const HttpRequest& req, const std::string& key,
                           const std::string& plural, const std::string& name) {
    models::JsonValue opts;
    std::string err;
    if (!req.body.empty() && (!models::parse_json(req.body, opts, err) || !opts.is_object()))
        return RouteHandler::make_status(400, "BadRequest", "Expected a DeleteOptions object");
    ObjectWrite write;
    for (;;) {
        models::JsonValue doc;
        HttpResponse failure;
        if (!write.read(store, key, plural, name, doc, failure)) return failure;
        if (key.rfind(models::kReplicaSets, 0) == 0 && models::managed_replica_set(doc)) return protected_revision();
        if (!identity_matches(opts.get("preconditions"), write.uid, write.version))
            return store_failure(storage::Status::VersionConflict(), plural, name);
        if (plural == "namespaces") {
            if (controller::protected_namespace(name))
                return RouteHandler::make_status(403, "Forbidden", "cannot delete system namespace " + name, name, plural);
            if (!controller::terminating_namespace(doc) || !doc.get("metadata")->get("deletionGracePeriodSeconds")) {
                controller::mark_namespace_deleting(doc);
                auto ps = store.put_extended(key, doc.to_string(), true, true, write.version, &write.version);
                if (write.retry(ps)) continue;
                if (!ps.ok()) return store_failure(ps, plural, name);
            }
            HttpResponse resp;
            resp.status_code = 202;
            resp.body = storage::inject_resource_version(doc.to_string(), write.version);
            return resp;
        }
        auto* meta = doc.get_mut("metadata");
        if (key.rfind(models::kReplicaSets, 0) == 0) {
            if (auto why = models::prepare_replica_set_deletion(*meta, opts); !why.empty())
                return RouteHandler::make_status(422, "Invalid", why);
        }
        const bool claim = plural == "persistentvolumeclaims";
        const bool in_use = claim && controller::claim_in_use(store, doc);
        if (in_use || models::has_finalizers(meta, claim ? models::kClaimProtection : "")) {
            const bool released = claim && !in_use && models::release_finalizer(*meta, models::kClaimProtection);
            const bool pending = models::deleting(meta);
            if (!pending || released) {
                if (!pending) models::mark_deleting(*meta, 0);
                auto ps = store.put_extended(key, doc.to_string(), true, true, write.version, &write.version);
                if (write.retry(ps)) continue;
                if (!ps.ok()) return store_failure(ps, plural, name);
            }
            HttpResponse resp;
            resp.status_code = 202;
            resp.body = storage::inject_resource_version(doc.to_string(), write.version);
            return resp;
        }
        auto removed = store.remove(key, write.version);
        if (write.retry(removed)) continue;
        if (!removed.ok()) return store_failure(removed, plural, name);
        return RouteHandler::make_status(200, "Success", plural + " \"" + name + "\" deleted", name, plural);
    }
}

// Objects whose writes may carry inline images: Pods and the workloads that
// hold a pod template (status and scale subresources do not)
bool carries_pod_template(RouteCategory c) {
    switch (c) {
        case RouteCategory::PodsNsCollection:
        case RouteCategory::PodItem:
        case RouteCategory::DeploymentsNsCollection:
        case RouteCategory::DeploymentItem:
        case RouteCategory::ReplicaSetsNsCollection:
        case RouteCategory::ReplicaSetItem:
        case RouteCategory::DaemonSetsNsCollection:
        case RouteCategory::DaemonSetItem:
        case RouteCategory::StatefulSetsNsCollection:
        case RouteCategory::StatefulSetItem:
        case RouteCategory::JobsNsCollection:
        case RouteCategory::JobItem:
        case RouteCategory::CronJobsNsCollection:
        case RouteCategory::CronJobItem:
            return true;
        default:
            return false;
    }
}

const char* status_reason(int code) {
    switch (code) {
        case 400: return "BadRequest";
        case 403: return "Forbidden";
        case 404: return "NotFound";
        case 409: return "Conflict";
        case 413: return "RequestEntityTooLarge";
        case 422: return "Invalid";
        default: return "InternalError";
    }
}

// The answer for a patch that does not apply: 400 for a malformed JSON patch,
// 422 for an operation that fails
HttpResponse patch_failure(int status, const std::string& message) { return RouteHandler::make_status(status, status_reason(status), message); }

// Only primary, durable resources accept Apply. Ephemeral heartbeats,
// status, calculated resources and the worker registry have separate writers.
bool apply_supported(const RouteMatch& match, ResourceInfo& info) {
    if (match.resource_name.empty() || !match.subresource.empty() ||
        !RouteHandler::resource_info(match.category, info) ||
        (info.namespaced && match.namespace_name.empty())) return false;
    switch (match.category) {
        case RouteCategory::PodItem: case RouteCategory::DeploymentItem:
        case RouteCategory::ReplicaSetItem: case RouteCategory::DaemonSetItem:
        case RouteCategory::StatefulSetItem: case RouteCategory::JobItem:
        case RouteCategory::CronJobItem: case RouteCategory::NamespaceItem:
        case RouteCategory::ConfigMapItem: case RouteCategory::SecretItem:
        case RouteCategory::ServiceItem: case RouteCategory::IngressItem:
        case RouteCategory::NetworkPolicyItem: case RouteCategory::ServiceAccountItem:
        case RouteCategory::RoleItem: case RouteCategory::RoleBindingItem:
        case RouteCategory::QuotaItem: case RouteCategory::LimitRangeItem:
        case RouteCategory::ClaimItem: case RouteCategory::AutoscalerItem:
        case RouteCategory::PodDisruptionBudgetItem: case RouteCategory::DeviceItem:
        case RouteCategory::CheckpointItem: case RouteCategory::FirmwareRolloutItem:
            return true;
        default: return false;
    }
}

int apply_resource(models::JsonValue& draft, const models::JsonValue& intent, uint64_t version, std::string& error) {
    auto& req = *applying();
    const auto* meta = intent.get("metadata");
    if (intent.get_string("apiVersion") != req.info.api_version || intent.get_string("kind") != req.info.kind ||
        (meta && (!meta->is_object() || !matches_path(*meta, req.name, req.ns)))) {
        error = "Apply requires the apiVersion, kind and identity of the requested resource";
        return 400;
    }
    if (meta && meta->get("managedFields")) {
        error = "metadata.managedFields must be omitted from an Apply configuration";
        return 400;
    }
    if (req.absent) {
        if (meta && (meta->get("uid") || meta->get("resourceVersion"))) {
            error = "Cannot create an object with a UID or resourceVersion precondition";
            return 409;
        }
        models::JsonValue identity(models::JsonType::Object);
        identity.set("name", jstr(req.name));
        if (!req.ns.empty()) identity.set("namespace", jstr(req.ns));
        draft.set("apiVersion", jstr(req.info.api_version));
        draft.set("kind", jstr(req.info.kind));
        draft.set("metadata", std::move(identity));
    } else if (!draft.get("metadata") ||
               !identity_matches(meta, draft.get("metadata")->get_string("uid"), version)) {
        error = "Apply UID or resourceVersion does not match the stored object";
        return 409;
    }
    return models::apply_fields(draft, intent, req.options, error, req.conflict_field);
}

// Compute ownership before admission injects defaults. A normal create
// must not be able to pre-populate the server's field index.
int prepare_create(models::JsonValue& doc, std::string& error) {
    if (!applying()) {
        if (auto* meta = doc.get_mut("metadata")) meta->remove("managedFields");
        return 0;
    }
    models::JsonValue intent = std::move(doc);
    doc.reset(models::JsonType::Object);
    return apply_resource(doc, intent, 0, error);
}

int patch_resource(const HttpRequest& req, models::JsonValue& draft, const models::JsonValue& input,
                   uint64_t version, std::string& error) {
    if (applying()) return apply_resource(draft, input, version, error);
    return models::apply_patch(draft, input, req.content_type, &error);
}

std::string update_manager(const HttpRequest& req, const char* fallback = "kube32") {
    std::string manager;
    return query_param(req.query_string, "fieldManager", manager) && !manager.empty() ? manager : fallback;
}

int track_update(const HttpRequest& req, const models::JsonValue& before, models::JsonValue& draft, std::string& error) {
    if (applying()) return 0;
    return models::update_fields(before, draft, update_manager(req), error);
}

HttpResponse unchanged_apply(const std::string& json, uint64_t version) {
    HttpResponse resp;
    resp.status_code = 200;
    resp.content_type = "application/json";
    resp.body = storage::inject_resource_version(json, version);
    return resp;
}

// The store as the handlers see it. With ?dryRun=All a write is checked
// (existence, resourceVersion preconditions) and then dropped: nothing is
// stored, no watch event fires, nothing reaches flash.
class DryRunView : public storage::Store {
public:
    explicit DryRunView(storage::Store& real) : real_(real) {}
    void set_write_check(WriteCheck check) override { real_.set_write_check(check); }
    storage::Status get(const std::string& key, std::string& out) override { return real_.get(key, out); }
    storage::Status put(const std::string& key, const std::string& json, bool overwrite) override {
        if (dry_run()) return check_put(key, json, overwrite, 0, nullptr);
        return real_.put(key, json, overwrite);
    }
    storage::Status remove(const std::string& key, uint64_t expected_version = 0) override {
        if (dry_run()) {
            std::string existing;
            uint64_t version = 0;
            auto status = real_.get_extended(key, existing, &version);
            if (status.ok() && expected_version && expected_version != version) return storage::Status::VersionConflict();
            return status;
        }
        return real_.remove(key, expected_version);
    }
    storage::Status list(const std::string& prefix, std::vector<std::string>& out) override { return real_.list(prefix, out); }
    storage::Status persist() override { return real_.persist(); }
    storage::Status recover() override { return real_.recover(); }
    storage::Status get_extended(const std::string& key, std::string& out, uint64_t* version) override {
        return real_.get_extended(key, out, version);
    }
    storage::Status put_extended(const std::string& key, const std::string& json, bool overwrite, bool persist_to_flash,
                                 uint64_t expected_version, uint64_t* out_version) override {
        if (dry_run()) return check_put(key, json, overwrite, expected_version, out_version);
        return real_.put_extended(key, json, overwrite, persist_to_flash, expected_version, out_version);
    }
    storage::Status list_extended(const std::string& prefix, std::vector<std::string>& out, std::vector<std::string>* keys) override {
        return real_.list_extended(prefix, out, keys);
    }
    storage::Status visit(const std::string& prefix, storage::Visitor fn) override { return real_.visit(prefix, fn); }
    storage::Status visit_versioned(const std::string& prefix, storage::VersionedVisitor fn) override {
        return real_.visit_versioned(prefix, fn);
    }
    storage::Status visit_snapshot(const std::string& prefix, storage::SnapshotVisitor fn, uint64_t& version) override {
        return real_.visit_snapshot(prefix, fn, version);
    }
    uint32_t observe_revisions(const std::string& prefix, storage::RevisionCallback cb, uint64_t& version) override {
        return real_.observe_revisions(prefix, std::move(cb), version);
    }
    uint32_t watch(const std::string& prefix, storage::WatchCallback cb) override { return real_.watch(prefix, std::move(cb)); }
    void unwatch(uint32_t id) override { real_.unwatch(id); }
    uint64_t current_version() const override { return real_.current_version(); }
    storage::Status flush(bool all) override { return real_.flush(all); }
    storage::Status commit() override { return real_.commit(); }
    storage::JournalState journal_state() const override { return real_.journal_state(); }
    bool persistence_stats(storage::PersistenceStats& out) const override { return real_.persistence_stats(out); }

private:
    storage::Store& real_;
    storage::Status check_put(const std::string& key, const std::string& json, bool overwrite, uint64_t expected, uint64_t* out_version) {
        std::string existing;
        uint64_t version = 0;
        bool exists = real_.get_extended(key, existing, &version).ok();
        if (expected && (!exists || version != expected)) return storage::Status::VersionConflict();
        if (exists && !overwrite) return storage::Status::AlreadyExists();
        auto admission = controller::admit_namespaced_write(real_, key, json, exists);
        if (!admission.ok()) return admission;
        if (out_version) *out_version = real_.current_version() + 1;
        return storage::Status::Ok();
    }
};

// ListWindow encodes the snapshot revision, selector scope and last key
// in an opaque, unpadded base64url token.
const char kB64[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789-_";

std::string base64url_encode(const std::string& in) {
    std::string out;
    size_t i = 0;
    while (i + 2 < in.size()) {
        uint32_t v = (static_cast<uint8_t>(in[i]) << 16) | (static_cast<uint8_t>(in[i + 1]) << 8) | static_cast<uint8_t>(in[i + 2]);
        out += kB64[(v >> 18) & 63]; out += kB64[(v >> 12) & 63]; out += kB64[(v >> 6) & 63]; out += kB64[v & 63];
        i += 3;
    }
    if (i + 1 == in.size()) {
        uint32_t v = static_cast<uint8_t>(in[i]) << 16;
        out += kB64[(v >> 18) & 63]; out += kB64[(v >> 12) & 63];
    } else if (i + 2 == in.size()) {
        uint32_t v = (static_cast<uint8_t>(in[i]) << 16) | (static_cast<uint8_t>(in[i + 1]) << 8);
        out += kB64[(v >> 18) & 63]; out += kB64[(v >> 12) & 63]; out += kB64[(v >> 6) & 63];
    }
    return out;
}

bool base64url_decode(const std::string& in, std::string& out) {
    out.clear();
    uint32_t acc = 0;
    int bits = 0;
    for (char c : in) {
        if (c == '=') break;
        const char* p = std::strchr(kB64, c == '+' ? '-' : (c == '/' ? '_' : c));
        if (!p || !*p) return false;
        acc = (acc << 6) | static_cast<uint32_t>(p - kB64);
        bits += 6;
        if (bits >= 8) {
            bits -= 8;
            out += static_cast<char>((acc >> bits) & 0xFF);
        }
    }
    return true;
}

// Sort key of a listed object: "<namespace>/<name>", the order of the keys
// under one store prefix.
std::string list_order_key(const std::string& json) {
    models::JsonValue doc;
    std::string err;
    if (!models::parse_json(json, doc, err) || !doc.is_object()) return std::string();
    const models::JsonValue* meta = doc.get("metadata");
    if (!meta) return std::string();
    return meta->get_string("namespace", "") + "/" + meta->get_string("name", "");
}

} // namespace

RouteHandler::RouteHandler(storage::Store& store, scheduler::Scheduler* scheduler, std::shared_ptr<MetricsRegistry> metrics)
    : dry_run_view_(std::make_unique<DryRunView>(store)), store_(*dry_run_view_), scheduler_(scheduler),
      events_(*dry_run_view_, 64), metrics_(metrics ? std::move(metrics) : std::make_shared<MetricsRegistry>()),
      images_(std::make_unique<InlineImages>(store)) {
    if (auto result = controller::initialize_namespaces(store); !result.ok())
        printf("[NAMESPACE] initialization failed: %s\n", result.message.c_str());
    // Objects stored with their module inline give it to the image store
    images_->migrate();
    // Controller garbage collection, evictions and direct deletes all go
    // through the store. Keep the RAM tail for followers already draining.
    pod_watch_ = store_.watch("/registry/pods/", [this](const storage::WatchEvent& ev) {
        if (ev.type != storage::WatchEventType::Deleted) return;
        try {
            const auto id = ev.key.substr(sizeof("/registry/pods/") - 1);
            const auto sep = id.find('/');
            if (sep != std::string::npos) metrics_->forget_pod(id.substr(0, sep), id.substr(sep + 1));
            auto& logs = runtime::PodLogStore::apiserver();
            if (!logs.persistence_enabled()) return;
            models::JsonValue doc;
            std::string err;
            if (models::parse_json(ev.json, doc, err) && doc.get("metadata"))
                logs.remove_persisted(id, doc.get("metadata")->get_string("uid"));
        } catch (const std::bad_alloc&) {
            // The delete already committed. UID checks still isolate the files.
        }
    });
    // A sweep removes templates and Pods directly through the store. Run
    // once at namespace completion, outside the registry write lock.
    namespace_watch_ = store_.watch(controller::kNamespaceRoot, [this](const storage::WatchEvent& ev) {
        if (ev.type != storage::WatchEventType::Deleted) return;
        try {
            images_->collect_garbage();
        } catch (const std::bad_alloc&) {
            // The next collection or boot can finish reclaiming images.
        }
    });
}

RouteHandler::~RouteHandler() {
    store_.unwatch(namespace_watch_);
    store_.unwatch(pod_watch_);
}

RouteMatch RouteHandler::match_route(std::string_view path) {
    RouteMatch match;

    // Fast prefix-first dispatch: most control-plane traffic hits /api/v1/ or /apis/.
    if (path.rfind("/api/v1/", 0) == 0) {
        std::string_view v1 = path.substr(8);
        if (v1.rfind("namespaces/", 0) == 0) {
            std::string_view sub = v1.substr(11);
            size_t slash1 = sub.find('/');
            if (slash1 == std::string_view::npos) {
                match.category = RouteCategory::NamespaceItem;
                match.resource_name = sub;
                return match;
            }
            match.namespace_name = sub.substr(0, slash1);
            std::string_view rest = sub.substr(slash1 + 1);

            if (rest == "pods") {
                match.category = RouteCategory::PodsNsCollection;
                return match;
            } else if (rest.rfind("pods/", 0) == 0) {
                std::string_view pod_rest = rest.substr(5);
                size_t slash2 = pod_rest.find('/');
                if (slash2 == std::string_view::npos) {
                    match.category = RouteCategory::PodItem;
                    match.resource_name = pod_rest;
                    return match;
                } else if (pod_rest.substr(slash2 + 1) == "status") {
                    match.category = RouteCategory::PodStatus;
                    match.resource_name = pod_rest.substr(0, slash2);
                    match.subresource = "status";
                    return match;
                } else if (pod_rest.substr(slash2 + 1) == "log") {
                    match.category = RouteCategory::PodLog;
                    match.resource_name = pod_rest.substr(0, slash2);
                    match.subresource = "log";
                    return match;
                } else if (pod_rest.substr(slash2 + 1) == "eviction") {
                    match.category = RouteCategory::PodEviction;
                    match.resource_name = pod_rest.substr(0, slash2);
                    match.subresource = "eviction";
                    return match;
                }
            } else if (rest == "finalize") {
                match.category = RouteCategory::NamespaceFinalize;
                match.resource_name = match.namespace_name;
                match.namespace_name = {};
                return match;
            } else if (rest == "events") {
                match.category = RouteCategory::EventsCollection;
                return match;
            } else if (rest.rfind("events/", 0) == 0) {
                match.category = RouteCategory::EventItem;
                match.resource_name = rest.substr(7);
                return match;
            } else if (rest == "limitranges") {
                match.category = RouteCategory::LimitRangesCollection;
                return match;
            } else if (rest.rfind("limitranges/", 0) == 0) {
                match.category = RouteCategory::LimitRangeItem;
                match.resource_name = rest.substr(sizeof("limitranges/") - 1);
                return match;
            } else if (rest == "resourcequotas") {
                match.category = RouteCategory::QuotasCollection;
                return match;
            } else if (rest.rfind("resourcequotas/", 0) == 0) {
                const auto item = rest.substr(sizeof("resourcequotas/") - 1);
                const auto slash = item.find('/');
                match.resource_name = item.substr(0, slash);
                if (slash == std::string_view::npos) match.category = RouteCategory::QuotaItem;
                else if (item.substr(slash) == "/status") match.category = RouteCategory::QuotaStatus;
                return match;
            } else if (rest == "persistentvolumeclaims") {
                match.category = RouteCategory::ClaimsCollection;
                return match;
            } else if (rest.rfind("persistentvolumeclaims/", 0) == 0) {
                auto item = rest.substr(sizeof("persistentvolumeclaims/") - 1);
                auto slash = item.find('/');
                match.resource_name = item.substr(0, slash);
                if (slash == std::string_view::npos) match.category = RouteCategory::ClaimItem;
                else if (item.substr(slash) == "/status") match.category = RouteCategory::ClaimStatus;
                return match;
            } else if (rest == "serviceaccounts" || rest.rfind("serviceaccounts/", 0) == 0) {
                if (!models::valid_namespace_name(match.namespace_name)) return match;
                if (rest == "serviceaccounts") {
                    match.category = RouteCategory::ServiceAccountsCollection;
                    return match;
                }
                auto item = rest.substr(sizeof("serviceaccounts/") - 1);
                auto slash = item.find('/');
                if (!valid_resource_segment(item.substr(0, slash))) return match;
                if (slash == std::string_view::npos) match.category = RouteCategory::ServiceAccountItem;
                else if (item.substr(slash) == "/token") match.category = RouteCategory::ServiceAccountToken;
                else return match;
                match.resource_name = item.substr(0, slash);
                return match;
            } else if (rest == "configmaps") {
                match.category = RouteCategory::ConfigMapsCollection;
                return match;
            } else if (rest.rfind("configmaps/", 0) == 0) {
                match.category = RouteCategory::ConfigMapItem;
                match.resource_name = rest.substr(11);
                return match;
            } else if (rest == "secrets") {
                match.category = RouteCategory::SecretsCollection;
                return match;
            } else if (rest.rfind("secrets/", 0) == 0) {
                match.category = RouteCategory::SecretItem;
                match.resource_name = rest.substr(8);
                return match;
            } else if (rest == "endpoints") {
                match.category = RouteCategory::EndpointsCollection;
                return match;
            } else if (rest.rfind("endpoints/", 0) == 0 && rest.size() > 10 && rest.find('/', 10) == std::string_view::npos) {
                match.category = RouteCategory::EndpointsItem;
                match.resource_name = rest.substr(10);
                return match;
            } else if (rest == "services") {
                match.category = RouteCategory::ServicesNsCollection;
                return match;
            } else if (rest.rfind("services/", 0) == 0) {
                match.category = RouteCategory::ServiceItem;
                match.resource_name = rest.substr(9);
                return match;
            }
            return match;
        }
        if (v1 == "nodes") { match.category = RouteCategory::NodesCollection; return match; }
        if (v1.rfind("nodes/", 0) == 0) {
            std::string_view sub = v1.substr(6);
            if (!sub.empty()) {
                size_t slash = sub.find('/');
                if (slash == std::string_view::npos) {
                    match.category = RouteCategory::NodeItem;
                    match.resource_name = sub;
                    return match;
                } else if (sub.substr(slash + 1) == "status") {
                    match.category = RouteCategory::NodeStatus;
                    match.resource_name = sub.substr(0, slash);
                    match.subresource = "status";
                    return match;
                }
            }
            return match;
        }
        if (v1 == "pods") { match.category = RouteCategory::PodsClusterCollection; return match; }
        if (v1 == "events") { match.category = RouteCategory::EventsCollection; return match; }
        if (v1 == "services") { match.category = RouteCategory::ServicesNsCollection; return match; }
        if (v1 == "namespaces") { match.category = RouteCategory::NamespacesCollection; return match; }
        if (v1 == "endpoints") { match.category = RouteCategory::EndpointsCollection; return match; }
        if (v1 == "configmaps") { match.category = RouteCategory::ConfigMapsCollection; return match; }
        if (v1 == "secrets") { match.category = RouteCategory::SecretsCollection; return match; }
        if (v1 == "serviceaccounts") { match.category = RouteCategory::ServiceAccountsCollection; return match; }
        if (v1 == "resourcequotas") { match.category = RouteCategory::QuotasCollection; return match; }
        if (v1 == "limitranges") { match.category = RouteCategory::LimitRangesCollection; return match; }
        if (v1 == "persistentvolumeclaims") { match.category = RouteCategory::ClaimsCollection; return match; }
        return match;
    }

    if (path.rfind("/apis/", 0) == 0) {
        match.category = group_discovery_route(path);
        if (match.category != RouteCategory::NotFound) return match;

        static constexpr std::string_view kCoordNsPrefix = "/apis/coordination.k8s.io/v1/namespaces/";
        if (path.rfind(kCoordNsPrefix, 0) == 0) {
            std::string_view sub = path.substr(kCoordNsPrefix.length());
            size_t slash1 = sub.find('/');
            if (slash1 != std::string_view::npos) {
                match.namespace_name = sub.substr(0, slash1);
                std::string_view rest = sub.substr(slash1 + 1);
                if (rest == "leases") {
                    match.category = RouteCategory::LeasesNsCollection;
                    return match;
                } else if (rest.rfind("leases/", 0) == 0) {
                    std::string_view lease_rest = rest.substr(7);
                    size_t slash2 = lease_rest.find('/');
                    if (slash2 == std::string_view::npos) {
                        match.category = RouteCategory::LeaseItem;
                        match.resource_name = lease_rest;
                        return match;
                    }
                }
            }
            return match;
        }
        if (path == "/apis/coordination.k8s.io/v1/leases") {
            match.category = RouteCategory::LeasesNsCollection;
            return match;
        }

        if (path.rfind("/apis/apps/v1/", 0) == 0) {
            std::string_view apps = path.substr(14);
            if (apps.rfind("namespaces/", 0) == 0) {
                std::string_view sub = apps.substr(11);
                size_t slash1 = sub.find('/');
                if (slash1 != std::string_view::npos) {
                    match.namespace_name = sub.substr(0, slash1);
                    std::string_view rest = sub.substr(slash1 + 1);
                    if (rest == "deployments") {
                        match.category = RouteCategory::DeploymentsNsCollection;
                        return match;
                    } else if (rest.rfind("deployments/", 0) == 0) {
                        std::string_view dep_rest = rest.substr(12);
                        size_t slash2 = dep_rest.find('/');
                        if (slash2 == std::string_view::npos) {
                            match.category = RouteCategory::DeploymentItem;
                            match.resource_name = dep_rest;
                            return match;
                        } else {
                            std::string_view subres = dep_rest.substr(slash2 + 1);
                            if (subres == "status") {
                                match.category = RouteCategory::DeploymentStatus;
                                match.resource_name = dep_rest.substr(0, slash2);
                                match.subresource = "status";
                                return match;
                            } else if (subres == "scale") {
                                match.category = RouteCategory::DeploymentScale;
                                match.resource_name = dep_rest.substr(0, slash2);
                                match.subresource = "scale";
                                return match;
                            }
                        }
                    } else if (rest == "statefulsets" || rest.rfind("statefulsets/", 0) == 0) {
                        if (!valid_resource_segment(match.namespace_name, 63)) return match;
                        if (rest == "statefulsets") {
                            match.category = RouteCategory::StatefulSetsNsCollection;
                            return match;
                        }
                        const auto item = rest.substr(sizeof("statefulsets/") - 1);
                        const auto slash = item.find('/');
                        if (!valid_resource_segment(item.substr(0, slash), 63)) return match;
                        if (slash == std::string_view::npos) match.category = RouteCategory::StatefulSetItem;
                        else if (item.substr(slash) == "/status") match.category = RouteCategory::StatefulSetStatus;
                        else if (item.substr(slash) == "/scale") match.category = RouteCategory::StatefulSetScale;
                        else return match;
                        if (slash != std::string_view::npos) match.subresource = item.substr(slash + 1);
                        match.resource_name = item.substr(0, slash);
                        return match;
                    } else if (rest == "replicasets" || rest.rfind("replicasets/", 0) == 0) {
                        if (!valid_resource_segment(match.namespace_name, 63)) return match;
                        if (rest == "replicasets") {
                            match.category = RouteCategory::ReplicaSetsNsCollection;
                            return match;
                        }
                        const auto item = rest.substr(12);
                        const auto slash = item.find('/');
                        if (!valid_resource_segment(item.substr(0, slash))) return match;
                        if (slash == std::string_view::npos) match.category = RouteCategory::ReplicaSetItem;
                        else if (item.substr(slash) == "/status") match.category = RouteCategory::ReplicaSetStatus;
                        else if (item.substr(slash) == "/scale") match.category = RouteCategory::ReplicaSetScale;
                        else return match;
                        if (slash != std::string_view::npos) match.subresource = item.substr(slash + 1);
                        match.resource_name = item.substr(0, slash);
                        return match;
                    } else if (rest == "controllerrevisions" || rest.rfind("controllerrevisions/", 0) == 0) {
                        if (!valid_resource_segment(match.namespace_name, 63)) return match;
                        if (rest == "controllerrevisions") {
                            match.category = RouteCategory::ControllerRevisionsNsCollection;
                        } else {
                            const auto item = rest.substr(sizeof("controllerrevisions/") - 1);
                            if (!valid_resource_segment(item)) return match;
                            match.category = RouteCategory::ControllerRevisionItem;
                            match.resource_name = item;
                        }
                        return match;
                    } else if (rest == "daemonsets") {
                        match.category = RouteCategory::DaemonSetsNsCollection;
                        return match;
                    } else if (rest.rfind("daemonsets/", 0) == 0) {
                        const auto item = rest.substr(11);
                        const auto slash = item.find('/');
                        if (!valid_resource_segment(item.substr(0, slash)) || !valid_resource_segment(match.namespace_name, 63)) return match;
                        if (slash == std::string_view::npos) match.category = RouteCategory::DaemonSetItem;
                        else if (item.substr(slash) == "/status") match.category = RouteCategory::DaemonSetStatus;
                        else return match;
                        match.resource_name = item.substr(0, slash);
                        return match;
                    }
                }
                return match;
            }
            if (apps == "deployments") { match.category = RouteCategory::DeploymentsNsCollection; return match; }
            if (apps == "statefulsets") { match.category = RouteCategory::StatefulSetsNsCollection; return match; }
            if (apps == "controllerrevisions") { match.category = RouteCategory::ControllerRevisionsNsCollection; return match; }
            if (apps == "replicasets") { match.category = RouteCategory::ReplicaSetsNsCollection; return match; }
            if (apps == "daemonsets") { match.category = RouteCategory::DaemonSetsNsCollection; return match; }
            return match;
        }

        static constexpr std::string_view kMetricsPrefix = "/apis/metrics.k8s.io/v1beta1/";
        if (path.rfind(kMetricsPrefix, 0) == 0) {
            std::string_view rest = path.substr(kMetricsPrefix.size());
            match.api_group = "metrics.k8s.io";
            if (rest == "nodes") { match.category = RouteCategory::MetricsNodes; return match; }
            if (rest.rfind("nodes/", 0) == 0) {
                match.category = RouteCategory::MetricsNodeItem;
                match.resource_name = rest.substr(6);
                return match;
            }
            if (rest == "pods") { match.category = RouteCategory::MetricsPods; return match; }
            if (rest.rfind("namespaces/", 0) == 0) {
                std::string_view sub = rest.substr(11);
                size_t sl = sub.find('/');
                if (sl != std::string_view::npos) {
                    match.namespace_name = sub.substr(0, sl);
                    std::string_view r2 = sub.substr(sl + 1);
                    if (r2 == "pods") { match.category = RouteCategory::MetricsPods; return match; }
                    if (r2.rfind("pods/", 0) == 0) {
                        match.category = RouteCategory::MetricsPodItem;
                        match.resource_name = r2.substr(5);
                        return match;
                    }
                }
            }
            return match;
        }

        if (path == "/apis/events.k8s.io/v1/events") {
            match.category = RouteCategory::EventsCollection;
            match.api_group = "events.k8s.io";
            return match;
        }
        static constexpr std::string_view kEventsNsPrefix = "/apis/events.k8s.io/v1/namespaces/";
        if (path.rfind(kEventsNsPrefix, 0) == 0) {
            std::string_view sub = path.substr(kEventsNsPrefix.size());
            size_t sl = sub.find('/');
            if (sl != std::string_view::npos) {
                match.namespace_name = sub.substr(0, sl);
                match.api_group = "events.k8s.io";
                std::string_view rest = sub.substr(sl + 1);
                if (rest == "events") { match.category = RouteCategory::EventsCollection; return match; }
                if (rest.rfind("events/", 0) == 0) {
                    match.category = RouteCategory::EventItem;
                    match.resource_name = rest.substr(7);
                    return match;
                }
            }
            return match;
        }

        static constexpr std::string_view kRbac = "/apis/rbac.authorization.k8s.io/v1/";
        if (path.rfind(kRbac, 0) == 0) {
            auto rest = path.substr(kRbac.size());
            if (rest.rfind("namespaces/", 0) == 0) {
                rest.remove_prefix(11);
                auto slash = rest.find('/');
                if (slash == std::string_view::npos || !models::valid_namespace_name(rest.substr(0, slash))) return match;
                match.namespace_name = rest.substr(0, slash);
                rest.remove_prefix(slash + 1);
            }
            const auto slash = rest.find('/');
            const auto resource = rest.substr(0, slash);
            if (slash != std::string_view::npos) {
                if (match.namespace_name.empty() || !valid_resource_segment(rest.substr(slash + 1))) return match;
                match.resource_name = rest.substr(slash + 1);
            }
            if (resource == "roles") match.category = match.resource_name.empty() ? RouteCategory::RolesCollection : RouteCategory::RoleItem;
            if (resource == "rolebindings") match.category = match.resource_name.empty() ? RouteCategory::RoleBindingsCollection : RouteCategory::RoleBindingItem;
            return match;
        }

        if (path == "/apis/authentication.k8s.io/v1/selfsubjectreviews") {
            match.category = RouteCategory::SelfSubjectReviews;
            return match;
        }
        if (path == "/apis/authorization.k8s.io/v1/selfsubjectaccessreviews") {
            match.category = RouteCategory::SelfSubjectAccessReviews;
            return match;
        }
        if (path == "/apis/authorization.k8s.io/v1/selfsubjectrulesreviews") {
            match.category = RouteCategory::SelfSubjectRulesReviews;
            return match;
        }

        if (path == "/apis/discovery.k8s.io/v1/endpointslices") {
            match.category = RouteCategory::EndpointSlicesCollection;
            match.api_group = "discovery.k8s.io";
            return match;
        }
        static constexpr std::string_view kSlicesNsPrefix = "/apis/discovery.k8s.io/v1/namespaces/";
        if (path.rfind(kSlicesNsPrefix, 0) == 0) {
            std::string_view sub = path.substr(kSlicesNsPrefix.size());
            size_t sl = sub.find('/');
            if (sl != std::string_view::npos) {
                match.namespace_name = sub.substr(0, sl);
                match.api_group = "discovery.k8s.io";
                std::string_view rest = sub.substr(sl + 1);
                if (rest == "endpointslices") { match.category = RouteCategory::EndpointSlicesCollection; return match; }
                if (rest.rfind("endpointslices/", 0) == 0 && rest.size() > 15 && rest.find('/', 15) == std::string_view::npos) {
                    match.category = RouteCategory::EndpointSliceItem;
                    match.resource_name = rest.substr(15);
                    return match;
                }
            }
            return match;
        }

        if (path.rfind("/apis/batch/v1/", 0) == 0) {
            std::string_view batch = path.substr(15);
            if (batch == "jobs") { match.category = RouteCategory::JobsNsCollection; return match; }
            if (batch == "cronjobs") { match.category = RouteCategory::CronJobsNsCollection; return match; }
            if (batch.rfind("namespaces/", 0) == 0) {
                std::string_view sub = batch.substr(11);
                size_t slash1 = sub.find('/');
                if (slash1 != std::string_view::npos && valid_resource_segment(sub.substr(0, slash1), 63)) {
                    match.namespace_name = sub.substr(0, slash1);
                    std::string_view rest = sub.substr(slash1 + 1);
                    const bool cron = rest == "cronjobs" || rest.rfind("cronjobs/", 0) == 0;
                    if (rest == "jobs" || rest == "cronjobs") {
                        match.category = cron ? RouteCategory::CronJobsNsCollection : RouteCategory::JobsNsCollection;
                        return match;
                    } else if (cron || rest.rfind("jobs/", 0) == 0) {
                        std::string_view job_rest = rest.substr(cron ? 9 : 5);
                        size_t slash2 = job_rest.find('/');
                        if (!valid_resource_segment(job_rest.substr(0, slash2), 63)) return match;
                        if (slash2 == std::string_view::npos) match.category = cron ? RouteCategory::CronJobItem : RouteCategory::JobItem;
                        else if (job_rest.substr(slash2) == "/status") match.category = cron ? RouteCategory::CronJobStatus : RouteCategory::JobStatus;
                        else return match;
                        match.resource_name = job_rest.substr(0, slash2);
                        return match;
                    }
                }
            }
            return match;
        }

        if (path.rfind("/apis/kube32.io/v1/", 0) == 0) {
            std::string_view k32 = path.substr(19);
            match.api_group = "kube32.io";
            if (k32.rfind("namespaces/", 0) == 0) {
                std::string_view sub = k32.substr(11);
                size_t sl = sub.find('/');
                if (sl != std::string_view::npos && sl > 0) {
                    match.namespace_name = sub.substr(0, sl);
                    std::string_view rest = sub.substr(sl + 1);
                    if (rest == "devices") { match.category = RouteCategory::DevicesCollection; return match; }
                    if (rest == "checkpoints") { match.category = RouteCategory::CheckpointsCollection; return match; }
                    if (rest.rfind("checkpoints/", 0) == 0 && rest.size() > 12) {
                        std::string_view item = rest.substr(12);
                        size_t sl2 = item.find('/');
                        if (sl2 == std::string_view::npos) {
                            match.category = RouteCategory::CheckpointItem;
                            match.resource_name = item;
                            return match;
                        }
                        if (item.substr(sl2 + 1) == "status" && sl2 > 0) {
                            match.category = RouteCategory::CheckpointStatus;
                            match.resource_name = item.substr(0, sl2);
                            match.subresource = "status";
                            return match;
                        }
                    }
                    if (rest.rfind("devices/", 0) == 0 && rest.size() > 8) {
                        std::string_view item = rest.substr(8);
                        size_t sl2 = item.find('/');
                        if (sl2 == std::string_view::npos) {
                            match.category = RouteCategory::DeviceItem;
                            match.resource_name = item;
                            return match;
                        }
                        if (item.substr(sl2 + 1) == "status" && sl2 > 0) {
                            match.category = RouteCategory::DeviceStatus;
                            match.resource_name = item.substr(0, sl2);
                            match.subresource = "status";
                            return match;
                        }
                        if (item.substr(sl2 + 1) == "activate" && sl2 > 0) {
                            match.category = RouteCategory::DeviceActivate;
                            match.resource_name = item.substr(0, sl2);
                            match.subresource = "activate";
                            return match;
                        }
                    }
                }
                return match;
            }
            if (k32.rfind("workercredentials", 0) == 0) {
                const auto rest = k32.substr(17);
                if (rest.empty()) match.category = RouteCategory::WorkerCredentialsCollection;
                else if (rest.size() > 1 && rest.front() == '/' && rest.find('/', 1) == std::string_view::npos) {
                    match.category = RouteCategory::WorkerCredentialItem;
                    match.resource_name = rest.substr(1);
                }
                return match;
            }
            if (k32.rfind("firmwarerollouts", 0) == 0) {
                const auto rest = k32.substr(16);
                if (rest.empty()) {
                    match.category = RouteCategory::FirmwareRolloutsCollection;
                    return match;
                }
                if (rest.size() > 1 && rest[0] == '/' && rest.find('/', 1) == std::string_view::npos) {
                    match.category = RouteCategory::FirmwareRolloutItem;
                    match.resource_name = rest.substr(1);
                    return match;
                }
                return match;
            }
            if (k32.rfind("images/", 0) == 0 && k32.size() > 7 && k32.find('/', 7) == std::string_view::npos) {
                match.category = RouteCategory::WasmImage;
                match.resource_name = k32.substr(7);
                return match;
            }
            if (k32 == "devices") { match.category = RouteCategory::DevicesCollection; return match; }
            if (k32 == "checkpoints") { match.category = RouteCategory::CheckpointsCollection; return match; }
            return match;
        }

        struct StatusResource {
            std::string_view prefix, group, plural;
            RouteCategory collection, item, status;
        };
        static constexpr StatusResource resources[] = {
            {"/apis/policy/v1/", "policy", "poddisruptionbudgets", RouteCategory::PodDisruptionBudgetsCollection,
             RouteCategory::PodDisruptionBudgetItem, RouteCategory::PodDisruptionBudgetStatus},
            {"/apis/autoscaling/v2/", "autoscaling", "horizontalpodautoscalers", RouteCategory::AutoscalersCollection,
             RouteCategory::AutoscalerItem, RouteCategory::AutoscalerStatus},
        };
        for (const auto& resource : resources) {
            if (path.rfind(resource.prefix, 0) != 0) continue;
            auto rest = path.substr(resource.prefix.size());
            match.api_group = resource.group;
            if (rest == resource.plural) {
                match.category = resource.collection;
                return match;
            }
            if (rest.rfind("namespaces/", 0) != 0) return match;
            rest.remove_prefix(sizeof("namespaces/") - 1);
            const auto slash = rest.find('/');
            if (slash == std::string_view::npos || !valid_resource_segment(rest.substr(0, slash), 63)) return match;
            match.namespace_name = rest.substr(0, slash);
            rest.remove_prefix(slash + 1);
            if (rest == resource.plural) match.category = resource.collection;
            else if (rest.substr(0, rest.find('/')) == resource.plural) {
                rest.remove_prefix(resource.plural.size() + 1);
                const auto sep = rest.find('/');
                if (!valid_resource_segment(rest.substr(0, sep))) return match;
                match.resource_name = rest.substr(0, sep);
                if (sep == std::string_view::npos) match.category = resource.item;
                else if (rest.substr(sep) == "/status") {
                    match.category = resource.status;
                    match.subresource = "status";
                }
            }
            return match;
        }

        if (path.rfind("/apis/networking.k8s.io/v1/", 0) == 0) {
            std::string_view net = path.substr(27);
            match.api_group = "networking.k8s.io";
            if (net == "ingresses") { match.category = RouteCategory::IngressesCollection; return match; }
            if (net == "networkpolicies") { match.category = RouteCategory::NetworkPoliciesCollection; return match; }
            if (net.rfind("namespaces/", 0) == 0) {
                std::string_view sub = net.substr(11);
                size_t sl = sub.find('/');
                if (sl != std::string_view::npos) {
                    match.namespace_name = sub.substr(0, sl);
                    std::string_view rest = sub.substr(sl + 1);
                    if (rest == "ingresses") { match.category = RouteCategory::IngressesCollection; return match; }
                    if (rest.rfind("ingresses/", 0) == 0 && rest.find('/', 10) == std::string_view::npos && rest.size() > 10) {
                        match.category = RouteCategory::IngressItem;
                        match.resource_name = rest.substr(10);
                        return match;
                    }
                    if (rest == "networkpolicies") { match.category = RouteCategory::NetworkPoliciesCollection; return match; }
                    if (rest.rfind("networkpolicies/", 0) == 0 && rest.find('/', 16) == std::string_view::npos && rest.size() > 16) {
                        match.category = RouteCategory::NetworkPolicyItem;
                        match.resource_name = rest.substr(16);
                        return match;
                    }
                }
            }
            return match;
        }

        return match;
    }

    if (path == "/healthz" || path == "/livez" || path == "/readyz" || path.rfind("/healthz/", 0) == 0 ||
        path.rfind("/livez/", 0) == 0 || path.rfind("/readyz/", 0) == 0) {
        match.category = RouteCategory::Health;
        return match;
    }
    if (path == "/metrics") { match.category = RouteCategory::Prometheus; return match; }
    if (path == "/version") { match.category = RouteCategory::DiscoveryVersion; return match; }
    if (path == "/api") { match.category = RouteCategory::DiscoveryApi; return match; }
    if (path == "/apis") { match.category = RouteCategory::DiscoveryApis; return match; }
    if (path == "/api/v1") { match.category = RouteCategory::DiscoveryApiV1; return match; }
    if (path == "/openapi/v3" || path.rfind("/openapi/v3/", 0) == 0) {
        match.category = RouteCategory::DiscoveryOpenApiV3;
        return match;
    }

    match.category = RouteCategory::NotFound;
    return match;
}

static std::string escape_json(std::string_view input) {
    std::string out;
    out.reserve(input.size() + 8);
    for (char c : input) {
        switch (c) {
            case '"': out += "\\\""; break;
            case '\\': out += "\\\\"; break;
            case '\b': out += "\\b"; break;
            case '\f': out += "\\f"; break;
            case '\n': out += "\\n"; break;
            case '\r': out += "\\r"; break;
            case '\t': out += "\\t"; break;
            default:
                if (static_cast<unsigned char>(c) < 0x20) {
                    char buf[8];
                    snprintf(buf, sizeof(buf), "\\u%04x", static_cast<unsigned char>(c));
                    out += buf;
                } else {
                    out += c;
                }
                break;
        }
    }
    return out;
}

// Scale carries the desired and observed counts and the Pod selector.
static std::string scale_json(const std::string& name, const std::string& ns, const std::string& uid, int64_t replicas, int64_t observed,
                              const std::string& selector) {
    return "{\"kind\":\"Scale\",\"apiVersion\":\"autoscaling/v1\","
           "\"metadata\":{\"name\":\"" + escape_json(name) + "\",\"namespace\":\"" + escape_json(ns) + "\",\"uid\":\"" + escape_json(uid) + "\"},"
           "\"spec\":{\"replicas\":" + std::to_string(replicas) + "},"
           "\"status\":{\"replicas\":" + std::to_string(observed) +
           ",\"selector\":\"" + escape_json(selector) + "\"}}";
}

// On both transports stream one chunk at a time. Only an in-process
// caller without a socket needs the entire serialized response in RAM.
static HttpResponse list_response(const HttpRequest& req, const ResourceInfo& info, JsonRows jsons,
                                  const ListMetadata& meta, osal::Socket* sock = nullptr) {
    const std::string_view kind(info.kind);
    const bool table = req.as_table && (kind == "Node" || kind == "Pod" || kind == "Deployment" ||
                                        TableSerializer::has_generic_table(kind));
    HttpResponse resp;
    resp.status_code = 200;
    resp.content_type = table ? "application/json;as=Table;v=v1;g=meta.k8s.io" : "application/json";
    resp.vary_accept = true;
    if (req.method == HttpMethod::Head) return resp;

    auto write = [&](ChunkedStreamWriter& writer) {
        if (!table) return TableSerializer::serialize_list(writer, info.list_kind, info.api_version, jsons, meta);
        if (kind == "Node") return TableSerializer::serialize_nodes_table_from_json(writer, jsons, meta);
        if (kind == "Pod") return TableSerializer::serialize_pods_table_from_json(writer, jsons, meta);
        if (kind == "Deployment") return TableSerializer::serialize_deployments_table_from_json(writer, jsons, meta);
        return TableSerializer::serialize_generic_table(writer, kind, jsons, meta);
    };
    if (sock) {
        resp.is_chunked = true;
        try {
            const bool keep_alive = sock->is_tls() && req.keep_alive;
            ChunkedStreamWriter writer(*sock, keep_alive, resp.vary_accept);
            if (write(writer)) resp.chunk_keep_alive = keep_alive;
            else resp.status_code = 503;
        } catch (const std::bad_alloc&) {
            // Every serializer writes its headers before parsing any rows.
            // Close an incomplete chunked response without a second status line.
            resp.status_code = 503;
        }
    } else {
        // The exact payload lengths are known for a plain list. Reserve the
        // body once so growing it never needs two large contiguous blocks.
        if (!table) {
            size_t bytes = 96 + std::strlen(info.list_kind) + std::strlen(info.api_version) + jsons.size();
            if (!meta.continue_token.empty()) bytes += 64 + meta.continue_token.size();
            for (size_t i = 0; i < jsons.size(); ++i) bytes += jsons[i].size();
            resp.body.reserve(bytes);
        }
        ChunkedStreamWriter writer(resp.body);
        if (!write(writer)) return RouteHandler::make_status(503, "ServiceUnavailable", "Cannot serialize collection");
    }
    return resp;
}

HttpResponse RouteHandler::make_status(int status_code, 
                                      std::string_view reason, 
                                      std::string_view message, 
                                      std::string_view name, 
                                      std::string_view kind) {
    HttpResponse resp;
    resp.status_code = status_code;
    resp.content_type = "application/json";

    std::string is_failure = (status_code >= 400) ? "Failure" : "Success";
    std::string details_str = "{}";
    if (!name.empty() || !kind.empty()) {
        details_str = "{\"name\":\"" + escape_json(name) + "\",\"kind\":\"" + escape_json(kind) + "\"}";
    }
    if (status_code == 429) details_str.insert(1, details_str.size() > 2 ? "\"retryAfterSeconds\":1," : "\"retryAfterSeconds\":1");
    if (status_code == 409 && applying() && !applying()->conflict_field.empty()) {
        details_str = "{\"name\":\"" + escape_json(applying()->name) + "\",\"kind\":\"" +
            applying()->info.kind + "\",\"causes\":[{\"reason\":\"FieldManagerConflict\",\"field\":\"" +
            escape_json(applying()->conflict_field) + "\",\"message\":\"" + escape_json(message) + "\"}]}";
    }

    resp.body = "{\"kind\":\"Status\",\"apiVersion\":\"v1\",\"metadata\":{},"
                "\"status\":\"" + is_failure + "\","
                "\"message\":\"" + escape_json(message) + "\","
                "\"reason\":\"" + escape_json(reason) + "\","
                "\"details\":" + details_str + ","
                "\"code\":" + std::to_string(status_code) + "}";
    return resp;
}

void RouteHandler::set_bearer_token(std::string token) {
    access_ = token.empty() ? nullptr : std::make_unique<AccessControl>(store_);
    bearer_token_ = std::move(token);
}

bool RouteHandler::authenticated(const HttpRequest& req) const {
    if (req.impersonating) return false;
    if (bearer_token_.empty()) return true;
    const auto h = bearer_value(req);
    // Constant time in the token's length
    unsigned diff = static_cast<unsigned>(h.size() ^ bearer_token_.size());
    for (size_t i = 0; i < bearer_token_.size(); ++i) {
        diff |= static_cast<unsigned>(static_cast<unsigned char>(bearer_token_[i]) ^ (i < h.size() ? static_cast<unsigned char>(h[i]) : 0));
    }
    return diff == 0;
}

HttpResponse RouteHandler::handle_request(const HttpRequest& req, mem::MonotonicArena& arena, osal::Socket* client_sock) {
    RouteMatch match = match_route(req.path);

    // Probes answer without credentials, as kube-apiserver's do
    if (match.category == RouteCategory::Health)
        return diagnostics_.probe(req, store_.journal_state(), osal::System::get_uptime_ms());
    std::unique_ptr<Account> account;
    std::unique_ptr<WorkerIdentity> node;
    if (req.impersonating) return make_status(403, "Forbidden", "Impersonation is not enabled");
    if (!authenticated(req) && match.category != RouteCategory::DiscoveryVersion) {
        if (!access_ || !req.tls) return make_status(401, "Unauthorized", "Unauthorized");
        if (bearer_value(req).substr(0, kWorkerTokenPrefix.size()) == kWorkerTokenPrefix) {
            node = std::make_unique<WorkerIdentity>();
            if (!node->authenticate(store_, req)) return make_status(401, "Unauthorized", "Unauthorized");
            if (!node->permits(store_, req, match)) return worker_denied();
        } else {
            account = std::make_unique<Account>();
            if (!access_->authenticate(req, *account)) return make_status(401, "Unauthorized", "Unauthorized");
            if (!access_->permits(*account, req, match)) {
                return make_status(403, "Forbidden", "ServiceAccount " + account->ns + "/" + account->name +
                                   " lacks permission for " + http_method_str(req.method) + " " + req.path);
            }
        }
    }
    if (match.category == RouteCategory::Prometheus)
        return diagnostics_.metrics(req, store_, watch_hub_ ? watch_hub_->active_streams() : 0, osal::System::get_uptime_ms());
    if (store_.journal_state() == storage::JournalState::Unrecovered && match.category != RouteCategory::DiscoveryVersion)
        return make_status(503, "ServiceUnavailable", "The object store journal could not be recovered");

    // Decode before looking for a DeleteOptions dryRun. A typed client
    // carries both the preview flag and UID preconditions in that body.
    HttpRequest converted;
    const HttpRequest* effective = &req;
    const bool review = match.category == RouteCategory::SelfSubjectAccessReviews ||
                        match.category == RouteCategory::SelfSubjectRulesReviews ||
                        match.category == RouteCategory::SelfSubjectReviews;
    if (!req.body.empty() && req.content_type.rfind("application/vnd.kubernetes.protobuf", 0) == 0) {
        std::string json, why, kind;
        if (!protobuf_body_to_json(req.body, json, why, &kind))
            return make_status(415, "UnsupportedMediaType", "the body could not be decoded: " + why);
        if ((req.method == HttpMethod::Delete) != (kind == "DeleteOptions"))
            return make_status(400, "BadRequest", "DeleteOptions must accompany a DELETE request");
        converted = req;
        converted.body = std::move(json);
        converted.content_type = "application/json";
        effective = &converted;
    }

    RequestScope scope;
    scope.state.account = account.get();
    scope.state.worker = node.get();
    if (node && (match.category == RouteCategory::PodsNsCollection || match.category == RouteCategory::NamespaceItem))
        return node->network_peer(store_, req, match);
    std::string dry;
    if (query_param(req.query_string, "dryRun", dry)) {
        if (dry != "All") {
            return make_status(400, "BadRequest", "dryRun: Unsupported value: \"" + dry + "\": supported values: \"All\"");
        }
        scope.state.dry_run = (req.method == HttpMethod::Post || req.method == HttpMethod::Put ||
                               req.method == HttpMethod::Patch || req.method == HttpMethod::Delete);
    }
    if (req.method == HttpMethod::Delete && !effective->body.empty()) {
        // kubectl delete --dry-run=server sends DeleteOptions {"dryRun":["All"]}
        models::JsonValue opts;
        std::string err;
        if (!models::parse_json(effective->body, opts, err) || !opts.is_object() ||
            opts.get_string("kind", "DeleteOptions") != "DeleteOptions")
            return make_status(400, "BadRequest", "Expected a DeleteOptions object");
        if (const auto* d = opts.get("dryRun"); d && !d->is_null()) {
            if (!d->is_array()) return make_status(400, "BadRequest", "dryRun must be an array");
            for (const auto& v : d->items()) {
                if (!v.is_string() || v.string() != "All")
                    return make_status(400, "BadRequest", "dryRun: Unsupported value: supported values: \"All\"");
                scope.state.dry_run = true;
            }
        }
    }

    if (review) return AccessControl::review(*effective, match.category, access_.get(), account.get());
    if (match.category == RouteCategory::ServiceAccountToken) {
        if (!access_) return make_status(403, "Forbidden", "Configure the board administrator token first");
        return access_->issue(*effective, match, dry_run());
    }

    // Inline images go to the image store and the object keeps their digest
    // (api/inline_images.hpp). A body the HTTP server read has been through
    // the filter already: it carries references only.
    const bool writes = req.method == HttpMethod::Post || req.method == HttpMethod::Put || req.method == HttpMethod::Patch;
    if (writes && !match.namespace_name.empty() && !models::valid_namespace_name(match.namespace_name))
        return make_status(422, "Invalid", "Invalid namespace name");
    if (req.method == HttpMethod::Patch && req.content_type.rfind("application/apply-patch", 0) == 0) {
        if (worker()) return worker_denied();
        auto& apply = scope.state.apply;
        apply = std::make_unique<ApplyRequest>();
        const auto type = std::string_view(req.content_type).substr(0, req.content_type.find(';'));
        if (type != "application/apply-patch+yaml" || !apply_supported(match, apply->info))
            return make_status(415, "UnsupportedMediaType", "Use application/apply-patch+yaml on a supported primary resource");
        apply->name = match.resource_name;
        apply->ns = match.namespace_name;
        if (!valid_resource_segment(apply->name)) return make_status(422, "Invalid", "Invalid resource name");
        if (!query_param(req.query_string, "fieldManager", apply->options.manager) ||
            !models::valid_field_manager(apply->options.manager))
            return make_status(400, "BadRequest", "Apply requires a fieldManager of 1 to 128 printable bytes");
        std::string force;
        if (query_param(req.query_string, "force", force)) {
            if (force != "true" && force != "false" && force != "1" && force != "0")
                return make_status(400, "BadRequest", "force must be a boolean");
            apply->options.force = force == "true" || force == "1";
        }
    }
    // Check API creates before admitting inline modules. The store repeats
    // this under its write lock, including for controller-created children.
    if (req.method == HttpMethod::Post && !match.namespace_name.empty() && match.resource_name.empty()) {
        ResourceInfo info;
        if (resource_info(match.category, info) && info.namespaced) {
            const auto admission = controller::check_namespace(store_, match.namespace_name);
            if (!admission.ok()) return store_failure(admission, "namespaces", std::string(match.namespace_name));
        }
    }
    if (writes && carries_pod_template(match.category) &&
        (InlineImages::mentions_image(effective->body) || InlineImages::carries_module(effective->body))) {
        std::string admitted, why;
        int status = 0;
        if (!images_->admit(effective->body, scope.state.dry_run, admitted, status, why)) {
            return make_status(status, status_reason(status), why);
        }
        if (effective != &converted) converted = req;
        converted.body = std::move(admitted);
        effective = &converted;
    }

    HttpResponse resp = dispatch(*effective, match, arena, client_sock);
    if (resp.status_code == 404 && applying() && applying()->absent) {
        // Only a miss on the original read can become a create. A racing
        // delete during optimistic retry must not resurrect the old UID.
        // Reuse the collection's normal create checks and conditional put.
        if (effective != &converted) converted = *effective;
        converted.method = HttpMethod::Post;
        converted.path.resize(converted.path.rfind('/'));
        const auto collection = match_route(converted.path);
        if (account && !access_->permits(*account, converted, collection))
            return make_status(403, "Forbidden", "Creating by Apply requires create permission on the collection");
        if (!collection.namespace_name.empty()) {
            const auto status = controller::check_namespace(store_, collection.namespace_name);
            if (!status.ok()) return store_failure(status, "namespaces", std::string(collection.namespace_name));
        }
        resp = dispatch(converted, collection, arena, client_sock);
    }

    // A change is in the journal before the client hears it was made, so a
    // crash right after the answer keeps it. Requests that end at the same
    // time share one journal write.
    const bool mutation = req.method == HttpMethod::Post || req.method == HttpMethod::Put ||
                          req.method == HttpMethod::Patch || req.method == HttpMethod::Delete;
    if (mutation && !scope.state.dry_run && resp.status_code >= 200 && resp.status_code < 300) {
        storage::Status durable = store_.commit();
        if (!durable.ok()) {
            // Out of memory passes: a 503 tells the client to try again
            if (durable.code == storage::StatusCode::OutOfMemory) {
                return make_status(503, "ServiceUnavailable", "node is out of memory: the change could not be written to the object store journal yet");
            }
            return make_status(500, "InternalError", "the change could not be written to the object store journal: " + durable.message);
        }
        // An image the deleted object was the last to refer to goes with it
        if (req.method == HttpMethod::Delete && carries_pod_template(match.category)) images_->collect_garbage();
    }

    return resp;
}

HttpResponse RouteHandler::dispatch(const HttpRequest& req, const RouteMatch& match, mem::MonotonicArena& arena, osal::Socket* client_sock) {
    if (match.category == RouteCategory::WorkerCredentialsCollection || match.category == RouteCategory::WorkerCredentialItem) {
        if (!access_ || !authenticated(req))
            return make_status(403, "Forbidden", "Worker credentials require the board administrator");
        return worker_credentials(store_, req, match, dry_run());
    }
    // fieldValidation=Strict (what kubectl apply/create send by default, see
    // openapi_v3_document): reject unknown top-level and metadata fields, as
    // kube-apiserver does. Nested fields are not checked.
    if ((req.method == HttpMethod::Post || req.method == HttpMethod::Put || req.method == HttpMethod::Patch) && !req.body.empty()) {
        std::string fv;
        if (query_param(req.query_string, "fieldValidation", fv) && fv == "Strict") {
            std::string unknown;
            if (!strict_fields_ok(match.category, match.api_group, req.body, unknown)) {
                return make_status(400, "BadRequest", "strict decoding error: unknown field \"" + unknown + "\"");
            }
        }
    }

    // ?watch=true on any collection becomes a long-lived stream owned by the hub
    if (req.method == HttpMethod::Get && match.category != RouteCategory::NamespaceFinalize && query_flag(req.query_string, "watch")) {
        ResourceInfo info;
        if (resource_info(match.category, info)) {
            return handle_watch(req, match, client_sock);
        }
    }

    switch (match.category) {
        case RouteCategory::DiscoveryVersion:
        case RouteCategory::DiscoveryApi:
        case RouteCategory::DiscoveryApis:
        case RouteCategory::DiscoveryApiV1:
        case RouteCategory::DiscoveryGroup:
        case RouteCategory::DiscoveryGroupVersion:
        case RouteCategory::DiscoveryOpenApiV3:
            return handle_discovery(req, match.category, client_sock);

        case RouteCategory::ClaimsCollection:
        case RouteCategory::ClaimItem:
        case RouteCategory::ClaimStatus: {
            if (!match.namespace_name.empty() && !models::valid_namespace_name(match.namespace_name))
                return make_status(422, "Invalid", "Invalid volume claim namespace");
            ResourceInfo info;
            resource_info(match.category, info);
            if (req.method == HttpMethod::Get || req.method == HttpMethod::Head)
                return handle_generic(req, match, info, client_sock);
            if (match.category == RouteCategory::ClaimStatus)
                return make_status(405, "MethodNotAllowed", "The scheduler owns PersistentVolumeClaim status");
            osal::LockGuard lock(controller::volume_mutex());
            return handle_generic(req, match, info, client_sock);
        }
        case RouteCategory::AutoscalerStatus:
            if (req.method != HttpMethod::Get && req.method != HttpMethod::Head)
                return make_status(405, "MethodNotAllowed", "The autoscaler owns HorizontalPodAutoscaler status");
            [[fallthrough]];
        case RouteCategory::AutoscalersCollection:
        case RouteCategory::AutoscalerItem: {
            ResourceInfo info;
            resource_info(match.category, info);
            return handle_generic(req, match, info, client_sock);
        }
        case RouteCategory::PodDisruptionBudgetsCollection:
        case RouteCategory::PodDisruptionBudgetItem:
        case RouteCategory::PodDisruptionBudgetStatus: {
            ResourceInfo info;
            resource_info(match.category, info);
            if (req.method == HttpMethod::Get || req.method == HttpMethod::Head) return handle_generic(req, match, info, client_sock);
            if (match.category == RouteCategory::PodDisruptionBudgetStatus)
                return make_status(405, "MethodNotAllowed", "The disruption controller owns PodDisruptionBudget status");
            osal::LockGuard<osal::Mutex> guard(controller::disruption_mutex());
            return handle_generic(req, match, info, client_sock);
        }

        case RouteCategory::NamespacesCollection:
        case RouteCategory::NamespaceItem:
        case RouteCategory::NamespaceFinalize:
        case RouteCategory::QuotasCollection:
        case RouteCategory::QuotaItem:
        case RouteCategory::QuotaStatus:
        case RouteCategory::LimitRangesCollection:
        case RouteCategory::LimitRangeItem:
        case RouteCategory::LeasesNsCollection:
        case RouteCategory::LeaseItem:
        case RouteCategory::ConfigMapsCollection:
        case RouteCategory::ConfigMapItem:
        case RouteCategory::ServiceAccountsCollection:
        case RouteCategory::ServiceAccountItem:
        case RouteCategory::RolesCollection:
        case RouteCategory::RoleItem:
        case RouteCategory::RoleBindingsCollection:
        case RouteCategory::RoleBindingItem:
        case RouteCategory::SecretsCollection:
        case RouteCategory::SecretItem:
        case RouteCategory::ServicesNsCollection:
        case RouteCategory::ServiceItem:
        case RouteCategory::IngressesCollection:
        case RouteCategory::IngressItem:
        case RouteCategory::NetworkPoliciesCollection:
        case RouteCategory::NetworkPolicyItem: {
            ResourceInfo info;
            resource_info(match.category, info);
            return handle_generic(req, match, info, client_sock);
        }

        // Created by kube32-cli firmware rollout (or kubectl); the firmware
        // rollout controller writes their status
        case RouteCategory::FirmwareRolloutsCollection:
        case RouteCategory::FirmwareRolloutItem: {
            ResourceInfo info;
            resource_info(match.category, info);
            if (req.method == HttpMethod::Get || req.method == HttpMethod::Head) return handle_generic(req, match, info, client_sock);
            osal::LockGuard<osal::Mutex> guard(controller::disruption_mutex());
            return handle_generic(req, match, info, client_sock);
        }

        // Validated and defaulted in handle_generic; the Device controller
        // writes their status
        case RouteCategory::DevicesCollection:
        case RouteCategory::DeviceItem:
        case RouteCategory::DeviceStatus:
        case RouteCategory::CheckpointsCollection:
        case RouteCategory::CheckpointItem:
        case RouteCategory::CheckpointStatus: {
            ResourceInfo info;
            resource_info(match.category, info);
            return handle_generic(req, match, info, client_sock);
        }

        case RouteCategory::EventsCollection:
        case RouteCategory::EventItem:
            return handle_events(req, match, client_sock);

        case RouteCategory::PodLog:
            return handle_pod_log(req, match, client_sock);

        case RouteCategory::PodEviction: {
            osal::LockGuard<osal::Mutex> guard(controller::disruption_mutex());
            return handle_pod_eviction(req, match);
        }

        case RouteCategory::DeviceActivate:
            return handle_device_activate(req, match);

        case RouteCategory::MetricsNodes:
        case RouteCategory::MetricsNodeItem:
        case RouteCategory::MetricsPods:
        case RouteCategory::MetricsPodItem:
            return handle_metrics(req, match);

        // Stored like any object; the workload controller creates their pods
        case RouteCategory::ReplicaSetsNsCollection:
        case RouteCategory::ReplicaSetItem:
        case RouteCategory::ReplicaSetStatus:
        case RouteCategory::ControllerRevisionsNsCollection:
        case RouteCategory::ControllerRevisionItem:
        case RouteCategory::DaemonSetsNsCollection:
        case RouteCategory::DaemonSetItem:
        case RouteCategory::DaemonSetStatus:
        case RouteCategory::StatefulSetsNsCollection:
        case RouteCategory::StatefulSetItem:
        case RouteCategory::StatefulSetStatus:
        case RouteCategory::JobsNsCollection:
        case RouteCategory::JobStatus:
        case RouteCategory::CronJobsNsCollection:
        case RouteCategory::CronJobItem:
        case RouteCategory::CronJobStatus:
        case RouteCategory::JobItem: {
            ResourceInfo info;
            resource_info(match.category, info);
            if (info.root == std::string_view(models::kControllerRevisions) &&
                req.method != HttpMethod::Get && req.method != HttpMethod::Head)
                return make_status(405, "MethodNotAllowed", "ControllerRevisions are managed by their controller");
            if ((match.category == RouteCategory::JobStatus || match.category == RouteCategory::DaemonSetStatus ||
                 match.category == RouteCategory::StatefulSetStatus || match.category == RouteCategory::ReplicaSetStatus ||
                 match.category == RouteCategory::CronJobStatus) &&
                req.method != HttpMethod::Get && req.method != HttpMethod::Head)
                return make_status(405, "MethodNotAllowed", "The workload controller owns status");
            osal::UniqueLock<osal::Mutex> lock;
            if ((match.category == RouteCategory::CronJobsNsCollection || match.category == RouteCategory::CronJobItem) &&
                req.method != HttpMethod::Get && req.method != HttpMethod::Head)
                lock = osal::UniqueLock<osal::Mutex>(controller::cronjob_mutex());
            return handle_generic(req, match, info, client_sock);
        }

        case RouteCategory::NodesCollection:
        case RouteCategory::NodeItem:
        case RouteCategory::NodeStatus:
            return handle_nodes(req, match, arena, client_sock);

        case RouteCategory::PodsClusterCollection:
        case RouteCategory::PodsNsCollection:
        case RouteCategory::PodItem:
        case RouteCategory::PodStatus:
            return handle_pods(req, match, arena, client_sock);

        case RouteCategory::DeploymentsNsCollection:
        case RouteCategory::DeploymentItem:
        case RouteCategory::DeploymentStatus:
            return handle_deployments(req, match, arena, client_sock);
        case RouteCategory::DeploymentScale:
        case RouteCategory::ReplicaSetScale:
        case RouteCategory::StatefulSetScale:
            return handle_scale(req, match);

        case RouteCategory::EndpointsCollection:
        case RouteCategory::EndpointsItem:
        case RouteCategory::EndpointSlicesCollection:
        case RouteCategory::EndpointSliceItem:
            return handle_endpoints(req, match, client_sock);

        case RouteCategory::WasmImage:
            return handle_image(req, match, client_sock);

        case RouteCategory::NotFound:
        default:
            return make_status(404, "NotFound", "Endpoint not found: " + std::string(req.path));
    }
}

HttpResponse RouteHandler::handle_discovery(const HttpRequest& req, RouteCategory category, osal::Socket* socket) {
    if (req.method != HttpMethod::Get && req.method != HttpMethod::Head)
        return make_status(405, "MethodNotAllowed",
                           std::string(http_method_str(req.method)) + " not allowed on discovery endpoint " + req.path);
    HttpResponse resp;
    if (category == RouteCategory::DiscoveryVersion) {
        if (req.method != HttpMethod::Head) resp.body = version_json();
    } else if (category == RouteCategory::DiscoveryOpenApiV3) {
        resp.body = openapi_v3_document(req.path);
        if (resp.body.empty()) return make_status(404, "NotFound", "no OpenAPI document for " + req.path);
        if (req.method == HttpMethod::Head) resp.body.clear();
    } else {
        return serve_discovery(req, category, socket);
    }
    return resp;
}

// A running Wasm instance retains its admitted budget. Do not let an API
// edit silently change the reservation while the kubelet runs the old one.
using CpuResources = std::vector<std::pair<uint64_t, uint64_t>>;
static CpuResources container_cpus(const models::JsonValue* spec) {
    CpuResources values;
    const auto* containers = spec ? spec->get("containers") : nullptr;
    if (containers) {
        size_t i = 0;
        for (const auto& c : containers->items()) {
            const auto cpu = models::container_cpu(c);
            if (cpu.request || cpu.limit) {
                values.resize(i + 1);
                values[i] = {cpu.request, cpu.limit};
            }
            ++i;
        }
    }
    return values;
}

static std::string pod_spec_error(const models::JsonValue& object, bool is_template = false,
                                  const std::shared_ptr<const models::ProbePlan>* previous = nullptr,
                                  const models::PodVolume* old_volume = nullptr, std::string_view claim_template = {}) {
    const auto* spec = object.get("spec");
    const auto* pod = is_template ? (spec ? spec->get("template") : nullptr) : &object;
    int32_t cost = 0;
    if (pod && !models::deletion_cost(pod->get("metadata"), cost))
        return "controller.kubernetes.io/pod-deletion-cost must be a signed 32-bit decimal string";
    if (spec && is_template) {
        const auto* tmpl = spec->get("template");
        if (tmpl && models::deleting(tmpl->get("metadata")))
            return "spec.template.metadata: cannot create a terminating Pod";
        if (auto* m = tmpl ? tmpl->get("metadata") : nullptr) {
            if (auto why = models::validate_finalizers(m->get("finalizers")); !why.empty())
                return "spec.template.metadata." + why;
            if (models::has_finalizer(m, models::kJobTracking))
                return "spec.template.metadata.finalizers: Job result tracking is managed by the controller";
        }
        spec = tmpl ? tmpl->get("spec") : nullptr;
    }
    if (!spec) {
        if (old_volume && !old_volume->claim.empty()) return "spec with a volume cannot be removed";
        return previous && *previous ? "spec with health probes cannot be removed" : "";
    }
    auto why = models::validate_pod_placement(*spec);
    if (const auto* grace = spec->get("terminationGracePeriodSeconds"); grace && !grace->is_null()) {
        if (!grace->is_number() || grace->number() != models::pod_grace_period(spec))
            why = "terminationGracePeriodSeconds must be a non-negative integer in range";
    }
    models::PodVolume volume;
    if (why.empty()) why = models::parse_volume(*spec, volume, claim_template);
    if (why.empty() && !old_volume && volume.managed() && !spec->get_string("nodeName").empty())
        why = "nodeName bypasses local volume binding. Use nodeSelector instead";
    if (why.empty() && !models::required_image(*pod).valid)
        why = "containers[0].image must use embedded/<name>[:tag] with an optional @sha256: followed by 64 lowercase hex digits";
    if (why.empty() && !old_volume && models::volume_binding(*pod) != models::VolumeBinding{})
        why = "volume binding annotations are owned by the scheduler";
    if (why.empty() && old_volume && !(volume == *old_volume))
        why = "volumes and volume mounts are immutable. Replace the Pod to change its volume";
    std::shared_ptr<const models::ProbePlan> probes;
    if (why.empty()) why = models::parse_probes(*spec, probes);
    if (why.empty() && previous && !models::same_probes(previous->get(), probes.get()))
        why = "containers[0] probes are immutable. Replace the Pod to change its checks";
    if (why.empty()) return {};
    return (is_template ? "spec.template.spec." : "spec.") + why;
}

static std::string node_placement_error(const models::JsonValue& node) {
    const auto* spec = node.get("spec");
    return spec ? models::validate_node_placement(*spec) : std::string{};
}

HttpResponse RouteHandler::handle_nodes(const HttpRequest& req, const RouteMatch& match, mem::MonotonicArena& arena, osal::Socket* client_sock) {
    (void)arena;
    std::string name(match.resource_name);

    if (match.category == RouteCategory::NodesCollection) {
        if (req.method == HttpMethod::Head) {
            HttpResponse resp;
            resp.status_code = 200;
            resp.content_type = req.as_table ? "application/json;as=Table;v=v1;g=meta.k8s.io" : "application/json";
            resp.body = "";
            resp.is_chunked = false;
            return resp;
        } else if (req.method == HttpMethod::Get) {
            std::vector<storage::StoredValue> node_jsons;
            HttpResponse sel_err;
            ListMetadata rv;
            if (!select_list(req, "/registry/nodes/", node_jsons, rv, sel_err)) return sel_err;
            ResourceInfo info;
            resource_info(match.category, info);
            return list_response(req, info, node_jsons, rv, client_sock);
        } else if (req.method == HttpMethod::Post) {
            if (req.body.empty()) {
                return make_status(400, "BadRequest", "Failed to parse request body: empty body");
            }
            models::JsonValue doc;
            std::string err;
            if (!models::parse_json(req.body, doc, err) || !doc.is_object()) {
                return make_status(400, "BadRequest", "Failed to parse request body: " + err);
            }
            if (worker() && !worker()->admit_node(doc, nullptr)) return worker_denied();
            const models::JsonValue* meta = doc.get("metadata");
            std::string node_name = meta ? meta->get_string("name", "") : "";
            if (node_name.empty()) {
                return make_status(400, "BadRequest", "Node is invalid: metadata.name is required");
            }

            if (!valid_resource_segment(node_name)) return make_status(422, "Invalid", "Invalid Node metadata.name");
            if (auto why = models::validate_finalizers(meta->get("finalizers")); !why.empty())
                return make_status(422, "Invalid", why);
            if (auto why = node_placement_error(doc); !why.empty()) return make_status(422, "Invalid", "spec." + why);
            const std::string key = "/registry/nodes/" + node_name;

            std::string existing;
            if (store_.get(key, existing).ok()) {
                return make_status(409, "AlreadyExists", "nodes \"" + node_name + "\" already exists", node_name, "nodes");
            }

            ResourceInfo ninfo;
            resource_info(RouteCategory::NodesCollection, ninfo);
            doc.get_mut("metadata")->remove("deletionTimestamp");
            doc.get_mut("metadata")->remove("deletionGracePeriodSeconds");
            stamp_new_object(doc, "", ninfo);
            if (const models::JsonValue* sent = models::node_conditions(doc)) {
                const models::JsonValue conditions = *sent;
                models::settle_node_condition_times(doc, nullptr, &conditions, osal::System::get_unix_time_ms());
            }
            std::string node_json = doc.to_string();
            if (storage::Status ps = store_.put(key, node_json, false); !ps.ok()) return store_failure(ps, "nodes", node_name);
            {
                EventSpec ev;
                ev.involved.kind = "Node";
                ev.involved.name = node_name;
                ev.involved.uid = doc.get("metadata") ? doc.get("metadata")->get_string("uid", "") : "";
                ev.reason = "RegisteredNode";
                ev.message = "Node " + node_name + " event: Registered Node " + node_name + " in Controller";
                ev.component = "node-controller";
                events_.record(ev);
            }
            HttpResponse resp;
            resp.status_code = 201;
            resp.content_type = "application/json";
            if (!req.return_minimal) resp.body = std::move(node_json);
            return resp;
        } else if (req.method == HttpMethod::Put) {
            return make_status(405, "MethodNotAllowed", "PUT not allowed on collection endpoint " + req.path);
        } else {
            return make_status(405, "MethodNotAllowed", std::string(http_method_str(req.method)) + " not allowed on collection endpoint " + req.path);
        }
    }

    // NodeItem or NodeStatus
    if (req.method == HttpMethod::Post) {
        return make_status(405, "MethodNotAllowed", "POST not allowed on resource instance " + req.path);
    }

    if (!valid_resource_segment(name)) return make_status(422, "Invalid", "Invalid Node name");
    const std::string key = "/registry/nodes/" + name;

    if (req.method == HttpMethod::Put) {
        if (req.body.empty()) {
            return make_status(400, "BadRequest", "Failed to parse request body: empty body");
        }
        models::JsonValue doc;
        std::string err;
        if (!models::parse_json(req.body, doc, err) || !doc.is_object()) {
            return make_status(400, "BadRequest", "Failed to parse request body: " + err);
        }
        std::string existing_json;
        uint64_t version = 0;
        if (!store_.get_extended(key, existing_json, &version).ok()) {
            return make_status(404, "NotFound", "nodes \"" + name + "\" not found", name, "nodes");
        }
        models::JsonValue old_doc;
        if (!models::parse_json(existing_json, old_doc, err) || !old_doc.get("metadata"))
            return make_status(500, "InternalError", "Failed to parse existing Node");
        if (!identity_matches(doc.get("metadata"), old_doc.get("metadata")->get_string("uid"), version))
            return store_failure(storage::Status::VersionConflict(), "nodes", name);
        if (match.category == RouteCategory::NodeStatus) {
            const auto* sent = doc.get("status");
            models::JsonValue status = sent ? *sent : models::JsonValue{};
            doc = old_doc;
            if (status.is_null()) doc.remove("status");
            else doc.set("status", std::move(status));
        } else {
            carry_server_fields(old_doc, doc, true);
            if (doc.get("metadata")->get_string("name") != name) return make_status(422, "Invalid", "Node name is immutable");
            restore_identity(old_doc, *doc.get_mut("metadata"), name, "");
        }
        if (auto why = node_placement_error(doc); !why.empty()) return make_status(422, "Invalid", "spec." + why);
        if (const models::JsonValue* sent = models::node_conditions(doc)) {
            const models::JsonValue conditions = *sent;
            models::settle_node_condition_times(doc, models::node_conditions(old_doc), &conditions, osal::System::get_unix_time_ms());
        }
        const std::string updated = doc.to_string();
        uint64_t written = 0;
        const models::FinalizerGuard guard(old_doc.get("metadata"));
        if (auto ps = save_or_finalize(store_, key, doc, guard, updated, version, &written); !ps.ok())
            return store_failure(ps, "nodes", name);
        HttpResponse resp;
        resp.status_code = 200;
        resp.content_type = "application/json";
        resp.body = storage::inject_resource_version(updated, dry_run() ? version : written);
        return resp;
    } else if (req.method == HttpMethod::Patch) {
        if (req.body.empty()) {
            return make_status(400, "BadRequest", "Failed to parse request body: empty body");
        }
        models::JsonValue patch_doc;
        std::string err;
        if (!models::parse_json(req.body, patch_doc, err)) {
            return make_status(400, "BadRequest", "Failed to parse request body: " + err);
        }
        std::string updated_json;
        WriteTurn turn;
        for (int attempt = 0;; ++attempt) {
            turn.wait();
            std::string existing_json;
            uint64_t version = 0;
            if (!store_.get_extended(key, existing_json, &version).ok()) {
                return make_status(404, "NotFound", "nodes \"" + name + "\" not found", name, "nodes");
            }
            models::JsonValue target_doc;
            if (!models::parse_json(existing_json, target_doc, err)) {
                return make_status(500, "InternalError", "Failed to parse existing resource");
            }
            if (worker()) {
                // A full registration adds the credential binding to the
                // patch. Validate the original input again on CAS retry.
                if (attempt && !models::parse_json(req.body, patch_doc, err)) return worker_denied();
                if (!worker()->admit_node(patch_doc, &target_doc)) return worker_denied();
            }
            const auto* meta = target_doc.get("metadata");
            const auto uid = meta ? meta->get_string("uid") : "";
            const bool status_only = match.category == RouteCategory::NodeStatus;
            const models::FinalizerGuard guard(meta);
            models::JsonValue saved;
            if (status_only) saved = target_doc;
            const models::JsonValue* stored = models::node_conditions(target_doc);
            const models::JsonValue stored_conditions = stored ? *stored : models::JsonValue{};
            if (int code = models::apply_patch(target_doc, patch_doc, req.content_type, &err)) return patch_failure(code, err);
            const auto* updated_meta = target_doc.get("metadata");
            if (!updated_meta || updated_meta->get_string("name") != name || updated_meta->get_string("uid") != uid)
                return make_status(422, "Invalid", "Node name and UID are immutable");
            if (!identity_matches(updated_meta, uid, version)) return store_failure(storage::Status::VersionConflict(), "nodes", name);
            if (status_only) {
                if (const auto* status = target_doc.get("status")) saved.set("status", *status);
                else saved.remove("status");
                target_doc = std::move(saved);
            }
            if (auto why = node_placement_error(target_doc); !why.empty()) return make_status(422, "Invalid", "spec." + why);
            models::settle_node_condition_times(target_doc, stored ? &stored_conditions : nullptr, models::node_conditions(patch_doc),
                                                osal::System::get_unix_time_ms());
            updated_json = target_doc.to_string();
            uint64_t written = 0;
            auto ps = save_or_finalize(store_, key, target_doc, guard, updated_json, version, &written);
            if (turn.retry(ps, attempt)) continue;
            if (!ps.ok()) return store_failure(ps, "nodes", name);
            if (!req.return_minimal && !dry_run()) updated_json = storage::inject_resource_version(updated_json, written);
            break;
        }

        HttpResponse resp;
        resp.status_code = 200;
        resp.content_type = "application/json";
        if (!req.return_minimal) resp.body = std::move(updated_json);
        return resp;
    }

    std::string existing_json;
    storage::Status get_s = store_.get(key, existing_json);
    if (!get_s.ok()) {
        return make_status(404, "NotFound", "nodes \"" + name + "\" not found", name, "nodes");
    }

    if (req.method == HttpMethod::Head) {
        HttpResponse resp;
        resp.status_code = 200;
        resp.content_type = "application/json";
        resp.body = "";
        resp.is_chunked = false;
        return resp;
    } else if (req.method == HttpMethod::Get) {
        HttpResponse resp;
        resp.status_code = 200;
        // kubectl get <kind> <name> asks for a Table; answer with one row
        std::string annotation;
        if (req.as_table) {
            resp.content_type = "application/json;as=Table;v=v1;g=meta.k8s.io";
            resp.body = TableSerializer::build_nodes_table_json(std::vector<std::string>{existing_json}, store_.current_version());
        } else if (query_param(req.query_string, "kube32Annotation", annotation)) {
            // Firmware polling should not transmit a Node's telemetry,
            // inventory and labels when the worker only needs one key.
            if (annotation.empty()) return make_status(400, "BadRequest", "kube32Annotation requires a key");
            std::string field;
            // Normally there is no target. Stored Nodes use canonical
            // JSON, so in this case we can also skip building their DOM.
            const auto quoted = jstr(annotation).to_string();
            if (existing_json.find(quoted) != std::string::npos) {
                models::JsonValue doc;
                std::string err;
                if (!models::parse_json(existing_json, doc, err) || !doc.get("metadata"))
                    return make_status(500, "InternalError", "Cannot parse stored Node");
                const auto* annotations = doc.get("metadata")->get("annotations");
                const auto* value = annotations ? annotations->get(annotation) : nullptr;
                if (value) field = quoted + ":" + value->to_string();
            }
            resp.body = R"({"apiVersion":"meta.k8s.io/v1","kind":"PartialObjectMetadata","metadata":{"name":)" +
                        jstr(name).to_string() + R"(,"annotations":{)" + field + "}}}";
        } else {
            resp.content_type = "application/json";
            resp.body = std::move(existing_json);
        }
        return resp;
    } else if (req.method == HttpMethod::Delete) {
        if (match.category == RouteCategory::NodeStatus)
            return make_status(405, "MethodNotAllowed", "Cannot delete Node status");
        return delete_object(store_, req, key, "nodes", name);
    }

    return make_status(405, "MethodNotAllowed", std::string(http_method_str(req.method)) + " not allowed on " + req.path);
}

// ?inlineImages=omit (kubelets): the value of each kube32.io/wasm-base64
// annotation is left empty, so a list stays small on nodes with little RAM;
// the kubelet reads the module with the pod when it starts it.
static void omit_inline_images(const HttpRequest& req, std::vector<storage::StoredValue>& pod_jsons) {
    std::string v;
    if (!query_param(req.query_string, "inlineImages", v) || v != "omit") return;
    static const std::string kKey = "\"kube32.io/wasm-base64\":\"";
    for (auto& value : pod_jsons) {
        const auto& j = storage::value_text(value);
        size_t at = j.find(kKey);
        if (at == std::string::npos) continue;
        size_t start = at + kKey.size();
        size_t end = start;
        while (end < j.size() && j[end] != '"') end += (j[end] == '\\') ? 2 : 1;
        if (end < j.size() && end > start) {
            std::string stripped;
            stripped.reserve(j.size() - (end - start));
            stripped.append(j, 0, start).append(j, end, std::string::npos);
            value = std::make_shared<const std::string>(std::move(stripped));
        }
    }
}

// The kubelet also reports hardware requests here. Ownership, labels and
// the Pod's binding belong to the main resource. A JSON Patch move writes
// its source too, whereas a test may read any field.
static bool pod_status_patch(const models::JsonValue& input) {
    if (input.is_array()) {
        const auto allowed = [](std::string_view path) {
            return path == "/status" || path.substr(0, 8) == "/status/" || path == "/metadata/annotations/kube32.io~1needs";
        };
        for (const auto& op : input.items()) {
            const auto verb = op.get_string("op");
            if (verb != "test" && !allowed(op.get_string("path"))) return false;
            if (verb == "move" && !allowed(op.get_string("from"))) return false;
        }
        return true;
    }
    if (!input.is_object()) return false;
    for (const auto& [key, value] : input.members()) {
        if (key == "status" || (key == "kind" && value.string() == "Pod") ||
            (key == "apiVersion" && value.string() == "v1")) continue;
        if (key != "metadata" || !value.is_object()) return false;
        for (const auto& [field, v] : value.members()) {
            if (field == "uid" || field == "resourceVersion" || field == "name" || field == "namespace") continue;
            if (field != "annotations" || !v.is_object()) return false;
            for (const auto& [annotation, data] : v.members()) {
                if (annotation != models::kAnnotationNeeds || (!data.is_string() && !data.is_null())) return false;
            }
        }
    }
    return true;
}

// A probe can fail and recover between two controller passes. Retain the
// transition across status retries and stamp each new window on the API
// clock, even when the worker has yet to sync its own clock.
struct PodReadyWindow {
    std::string state;
    std::string since;

    void read(const models::JsonValue& pod) {
        if (const auto* conditions = models::node_conditions(pod)) {
            for (const auto& c : conditions->items()) {
                if (c.get_string("type") != "Ready") continue;
                state = c.get_string("status");
                since = c.get_string("lastTransitionTime");
                break;
            }
        }
    }
    void stamp(models::JsonValue& pod) const {
        auto* status = pod.get_mut("status");
        auto* conditions = status ? status->get_mut("conditions") : nullptr;
        if (!conditions || !conditions->is_array()) return;
        for (auto& c : conditions->mutable_items()) {
            if (c.get_string("type") != "Ready") continue;
            if (!since.empty() && c.get_string("status") == state) {
                c.set("lastTransitionTime", jstr(since));
            } else if (const auto ms = osal::System::get_unix_time_ms()) {
                auto now = models::format_rfc3339(ms);
                char fractional[6];
                std::snprintf(fractional, sizeof fractional, ".%03uZ", static_cast<unsigned>(ms % 1000));
                now.replace(now.size() - 1, 1, fractional);
                c.set("lastTransitionTime", jstr(now));
            } else {
                c.remove("lastTransitionTime");
            }
            break;
        }
    }
};

HttpResponse RouteHandler::handle_pods(const HttpRequest& req, const RouteMatch& match, mem::MonotonicArena& arena, osal::Socket* client_sock) {
    (void)arena;
    if (match.category == RouteCategory::PodsClusterCollection) {
        if (req.method == HttpMethod::Head) {
            HttpResponse resp;
            resp.status_code = 200;
            resp.content_type = req.as_table ? "application/json;as=Table;v=v1;g=meta.k8s.io" : "application/json";
            resp.body = "";
            resp.is_chunked = false;
            return resp;
        } else if (req.method == HttpMethod::Get) {
            std::vector<storage::StoredValue> pod_jsons;
            // fieldSelector (kubelets: spec.nodeName=<node>) and labelSelector
            HttpResponse sel_err;
            ListMetadata rv;
            if (!select_list(req, "/registry/pods/", pod_jsons, rv, sel_err)) return sel_err;
            omit_inline_images(req, pod_jsons);
            ResourceInfo info;
            resource_info(match.category, info);
            return list_response(req, info, pod_jsons, rv, client_sock);
        } else {
            return make_status(405, "MethodNotAllowed", std::string(http_method_str(req.method)) + " not allowed on collection endpoint " + req.path);
        }
    }

    std::string ns = match.namespace_name.empty() ? "default" : std::string(match.namespace_name);
    if (!valid_resource_segment(ns, 63)) return make_status(422, "Invalid", "Invalid Pod namespace");

    if (match.category == RouteCategory::PodsNsCollection) {
        if (req.method == HttpMethod::Head) {
            HttpResponse resp;
            resp.status_code = 200;
            resp.content_type = req.as_table ? "application/json;as=Table;v=v1;g=meta.k8s.io" : "application/json";
            resp.body = "";
            resp.is_chunked = false;
            return resp;
        } else if (req.method == HttpMethod::Get) {
            std::vector<storage::StoredValue> pod_jsons;
            HttpResponse sel_err;
            ListMetadata rv;
            if (!select_list(req, "/registry/pods/" + ns + "/", pod_jsons, rv, sel_err)) return sel_err;
            omit_inline_images(req, pod_jsons);
            ResourceInfo info;
            resource_info(match.category, info);
            return list_response(req, info, pod_jsons, rv, client_sock);
        } else if (req.method == HttpMethod::Post) {
            if (req.body.empty()) {
                return make_status(400, "BadRequest", "Failed to parse request body: empty body");
            }
            models::JsonValue doc;
            std::string err;
            if (!models::parse_json(req.body, doc, err) || !doc.is_object()) {
                return make_status(400, "BadRequest", "Failed to parse request body: " + err);
            }

            if (int code = prepare_create(doc, err)) return patch_failure(code, err);
            const models::JsonValue* meta = doc.get("metadata");
            std::string pod_name = meta ? meta->get_string("name", "") : "";
            if (pod_name.empty()) {
                return make_status(400, "BadRequest", "Pod is invalid: metadata.name is required");
            }

            const models::JsonValue* spec = doc.get("spec");
            if (!spec || !spec->is_object()) {
                return make_status(400, "BadRequest", "Pod is invalid: spec.containers: Required value");
            }
            const models::JsonValue* containers = spec->get("containers");
            if (!containers || !containers->is_array()) {
                return make_status(400, "BadRequest", "Pod is invalid: spec.containers: Required value");
            }

            if (auto why = pod_spec_error(doc); !why.empty()) return make_status(422, "Invalid", why);
            if (auto why = models::validate_finalizers(meta->get("finalizers")); !why.empty())
                return make_status(422, "Invalid", why);
            if (models::has_finalizer(meta, models::kJobTracking))
                return make_status(422, "Invalid", "Job result tracking is managed by the controller");
            if (!valid_resource_segment(pod_name) ||
                (!meta->get_string("namespace", "").empty() && meta->get_string("namespace", "") != ns))
                return make_status(422, "Invalid", "Pod metadata must match the request path");
            const std::string key = "/registry/pods/" + ns + "/" + pod_name;

            std::string existing;
            if (store_.get(key, existing).ok()) {
                return make_status(409, "AlreadyExists", "pods \"" + pod_name + "\" already exists", pod_name, "pods");
            }

            // Read before stamping: adding top-level fields can move doc's
            // members and leave meta, spec and containers dangling
            const std::string explicit_node = spec->get_string("nodeName", "");

            // Namespace, uid and creationTimestamp are the API server's to set
            ResourceInfo pinfo;
            resource_info(RouteCategory::PodsNsCollection, pinfo);
            auto* new_meta = doc.get_mut("metadata");
            for (const char* field : {"uid", "generation", "creationTimestamp", "resourceVersion",
                                      "deletionTimestamp", "deletionGracePeriodSeconds"}) new_meta->remove(field);
            stamp_new_object(doc, ns, pinfo);
            models::JsonValue st(models::JsonType::Object);
            st.set("phase", jstr("Pending"));
            doc.set("status", std::move(st));
            // DefaultTolerationSeconds admission: 300 s on a not-ready or
            // unreachable node unless the pod sets its own toleration
            models::add_default_tolerations(*doc.get_mut("spec"));
            std::string pod_json;
            uint64_t version = 0;
            const bool schedule = explicit_node.empty() || explicit_node == "<none>";
            auto ps = controller::create_admitted_pod(store_, dry_run() ? nullptr : scheduler_, key, std::move(doc),
                                                      &pod_json, &version, schedule);
            if (!ps.ok()) return store_failure(ps, "pods", pod_name);

            HttpResponse resp;
            resp.status_code = 201;
            resp.content_type = "application/json";
            resp.body = dry_run() ? std::move(pod_json) : storage::inject_resource_version(pod_json, version);
            return resp;
        } else if (req.method == HttpMethod::Put) {
            return make_status(405, "MethodNotAllowed", "PUT not allowed on collection endpoint " + req.path);
        } else {
            return make_status(405, "MethodNotAllowed", std::string(http_method_str(req.method)) + " not allowed on collection endpoint " + req.path);
        }
    }

    // PodItem or PodStatus
    if (req.method == HttpMethod::Post) {
        return make_status(405, "MethodNotAllowed", "POST not allowed on resource instance " + req.path);
    }

    std::string name(match.resource_name);
    if (!valid_resource_segment(name)) return make_status(422, "Invalid", "Invalid Pod name");
    const std::string key = "/registry/pods/" + ns + "/" + name;

    if (req.method == HttpMethod::Put || req.method == HttpMethod::Patch) {
        const bool patch = req.method == HttpMethod::Patch;
        const bool status_only = match.category == RouteCategory::PodStatus;
        models::JsonValue input;
        std::string err;
        if (!models::parse_json(req.body, input, err) || (!patch && !input.is_object())) {
            return make_status(400, "BadRequest", "Failed to parse request body: " + err);
        }

        if (patch && status_only && !pod_status_patch(input))
            return make_status(422, "Invalid", "Pod status patches may change only status and kube32.io/needs");
        if (worker() && !worker()->admit_status(input)) return worker_denied();
        WriteTurn turn;
        std::string original_uid;
        for (int attempt = 0;; ++attempt) {
            turn.wait();
            std::string existing_json;
            uint64_t version = 0;
            auto read = store_.get_extended(key, existing_json, &version);
            if (!read.ok()) {
                if (read.code != storage::StatusCode::NotFound) return store_failure(read, "pods", name);
                if (!attempt && applying()) applying()->absent = true;
                return make_status(404, "NotFound", "pods \"" + name + "\" not found", name, "pods");
            }
            models::JsonValue target;
            if (!models::parse_json(existing_json, target, err)) return make_status(500, "InternalError", "Cannot parse stored Pod");
            if (worker() && !worker()->assigned(target)) return worker_denied();
            const auto* meta = target.get("metadata");
            const bool tracked = meta && meta->get("managedFields");
            const std::string uid = meta ? meta->get_string("uid") : "";
            if (!attempt) original_uid = uid;
            if (original_uid != uid || !identity_matches(input.get("metadata"), uid, version) ||
                (status_only && !matches_node(req, target))) {
                return store_failure(storage::Status::VersionConflict(), "pods", name);
            }
            const bool deleting = models::deleting(meta);
            if (deleting && status_only && models::pod_stopped(target))
                return store_failure(storage::Status::VersionConflict(), "pods", name);
            const auto assigned = deleting && target.get("spec") ? target.get("spec")->get_string("nodeName") : "";
            const models::FinalizerGuard guard(meta, true);
            std::shared_ptr<const models::ProbePlan> before_probes;
            models::PodVolume before_volume;
            CpuResources before_cpu;
            bool bound = false;
            const auto ordinal = status_only ? std::vector<std::string>{} : models::stateful_identity(target);
            models::VolumeBinding binding;
            std::string volume_node;
            if (!status_only && target.get("spec")) {
                const auto node = target.get("spec")->get_string("nodeName");
                bound = !node.empty() && node != "<none>";
                if (bound) before_cpu = container_cpus(target.get("spec"));
                models::parse_probes(*target.get("spec"), before_probes);
                models::parse_volume(*target.get("spec"), before_volume);
                binding = models::volume_binding(target);
                if (before_volume.managed()) volume_node = target.get("spec")->get_string("nodeName");
            }
            PodReadyWindow window;
            models::JsonValue saved_status;
            const bool had_status = target.get("status") != nullptr;
            if (status_only) window.read(target);
            else if (auto* status = target.get_mut("status")) {
                // JSON Patch may test status, so only that path needs a copy.
                if (patch && input.is_array()) saved_status = *status;
                else saved_status = std::move(*status);
            }
            if (patch) {
                if (int code = patch_resource(req, target, input, version, err)) return patch_failure(code, err);
            } else if (status_only) {
                if (const auto* status = input.get("status")) target.set("status", *status);
            } else {
                auto replacement = input;
                carry_server_fields(target, replacement, false);
                if (meta) {
                    auto* dest = replacement.get_mut("metadata");
                    for (const char* field : {"name", "namespace", "creationTimestamp", "deletionTimestamp", "deletionGracePeriodSeconds"}) {
                        if (!dest->get(field) && meta->get(field)) dest->set(field, *meta->get(field));
                    }
                }
                target = std::move(replacement);
            }
            const auto* updated_meta = target.get("metadata");
            if (!updated_meta || updated_meta->get_string("name") != name || updated_meta->get_string("namespace", ns) != ns ||
                (deleting && (!target.get("spec") || target.get("spec")->get_string("nodeName") != assigned))) {
                return make_status(422, "Invalid", "Pod name, namespace and terminating Pod binding are immutable");
            }
            if (updated_meta->get_string("uid") != uid || !identity_matches(updated_meta, uid, version))
                return store_failure(storage::Status::VersionConflict(), "pods", name);
            if (status_only) {
                window.stamp(target);
            } else {
                if (had_status) target.set("status", std::move(saved_status));
                else target.remove("status");
                if (auto why = pod_spec_error(target, false, &before_probes, &before_volume); !why.empty())
                    return make_status(422, "Invalid", why);
                if (bound && before_cpu != container_cpus(target.get("spec")))
                    return make_status(422, "Invalid", "Replace the bound Pod to change its CPU request or limit");
                if (ordinal != models::stateful_identity(target))
                    return make_status(422, "Invalid", "The StatefulSet Pod identity and binding are immutable");
                if (binding != models::volume_binding(target) ||
                    (before_volume.managed() && volume_node != target.get("spec")->get_string("nodeName")))
                    return make_status(422, "Invalid", "The scheduler owns local volume binding");
                if (auto* pspec = target.get_mut("spec"); pspec && pspec->is_object()) models::add_default_tolerations(*pspec);
                controller::set_admitted_overhead(store_, target);
                if (!applying() && (tracked || target.get("metadata")->get("managedFields"))) {
                    // The Pod path edits its draft in place to conserve RAM.
                    // Only tracked Pod writes need the old fields as well.
                    models::JsonValue before;
                    if (!models::parse_json(existing_json, before, err)) return make_status(500, "InternalError", err);
                    if (int code = track_update(req, before, target, err)) return patch_failure(code, err);
                }
            }
            const std::string updated = target.to_string();
            if (applying() && updated == existing_json) return unchanged_apply(updated, version);
            uint64_t written = 0;
            auto ps = save_or_finalize(store_, key, target, guard, updated, version, &written, models::pod_stopped(target));
            if (turn.retry(ps, attempt)) continue;
            if (!ps.ok()) return store_failure(ps, "pods", name);

            HttpResponse resp;
            resp.status_code = 200;
            resp.content_type = "application/json";
            if (!req.return_minimal) resp.body = storage::inject_resource_version(updated, dry_run() ? version : written);
            return resp;
        }
    }

    std::string existing_json;
    uint64_t existing_version = 0;
    storage::Status get_s = store_.get_extended(key, existing_json, &existing_version);
    if (!get_s.ok()) {
        return make_status(404, "NotFound", "pods \"" + name + "\" not found", name, "pods");
    }
    if (worker()) {
        models::JsonValue pod;
        std::string error;
        if (!models::parse_json(existing_json, pod, error) || !worker()->assigned(pod)) return worker_denied();
    }

    if (req.method == HttpMethod::Head) {
        HttpResponse resp;
        resp.status_code = 200;
        resp.content_type = "application/json";
        resp.body = "";
        resp.is_chunked = false;
        return resp;
    } else if (req.method == HttpMethod::Get) {
        HttpResponse resp;
        resp.status_code = 200;
        // kubectl get <kind> <name> asks for a Table; answer with one row
        if (req.as_table) {
            resp.content_type = "application/json;as=Table;v=v1;g=meta.k8s.io";
            resp.body = TableSerializer::build_pods_table_json(std::vector<std::string>{existing_json}, store_.current_version());
        } else {
            resp.content_type = "application/json";
            resp.body = existing_json;
        }
        return resp;
    } else if (req.method == HttpMethod::Delete) {
        if (match.category == RouteCategory::PodStatus) return make_status(405, "MethodNotAllowed", "Cannot delete Pod status");
        // Values on the wire are uint32_t. Keep an omitted override
        // distinct from a zero-grace DELETE and use the stored Pod's spec.
        uint64_t grace = UINT64_MAX;
        models::JsonValue opts;
        std::string error;
        if (!req.body.empty() && (!models::parse_json(req.body, opts, error) || !opts.is_object()))
            return make_status(400, "BadRequest", "Expected a DeleteOptions object");
        std::string requested;
        if (query_param(req.query_string, "gracePeriodSeconds", requested)) {
            if (!decimal_uint(requested, grace) || grace > UINT32_MAX)
                return make_status(422, "Invalid", "Expected non-negative integer gracePeriodSeconds in range");
        } else {
            if (const auto* seconds = opts.get("gracePeriodSeconds"); seconds && !seconds->is_null()) {
                if (!seconds->is_number() || seconds->number() < 0 || seconds->number() > UINT32_MAX ||
                    seconds->number() != static_cast<double>(opts.get_int("gracePeriodSeconds", -1)))
                    return make_status(422, "Invalid", "Expected non-negative integer gracePeriodSeconds");
                grace = static_cast<uint64_t>(opts.get_int("gracePeriodSeconds"));
            }
        }
        std::string node;
        if (query_param(req.query_string, "nodeName", node) &&
            (node.empty() || grace || !opts.get("preconditions") || opts.get("preconditions")->get_string("uid").empty()))
            return make_status(422, "Invalid", "A kubelet deletion acknowledgment requires nodeName, zero grace and the Pod UID");
        return delete_pod(name, key, std::move(existing_json), existing_version, grace, opts.get("preconditions"), node);
    }

    return make_status(405, "MethodNotAllowed", std::string(http_method_str(req.method)) + " not allowed on " + req.path);
}

// A bound Pod remains visible until its kubelet has stopped the container.
// The grace field alone carries the intent if the board has no wall clock.
HttpResponse RouteHandler::delete_pod(const std::string& name, const std::string& key, std::string existing_json,
                                      uint64_t existing_version, uint64_t requested_grace, const models::JsonValue* preconditions,
                                      std::string_view stopping_node, bool eviction) {
    const std::string now = models::now_rfc3339();
    WriteTurn turn;
    std::string original_uid;
    for (int attempt = 0;; ++attempt) {
        turn.wait();
        models::JsonValue pdoc;
        std::string perr;
        if (!models::parse_json(existing_json, pdoc, perr) || !pdoc.get("metadata"))
            return make_status(500, "InternalError", "Cannot parse stored Pod");
        auto* meta = pdoc.get_mut("metadata");
        const auto uid = meta->get_string("uid");
        if (attempt == 0) original_uid = uid;
        if (uid != original_uid || !identity_matches(preconditions, uid, existing_version))
            return store_failure(storage::Status::VersionConflict(), "pods", name);
        const auto* spec = pdoc.get("spec");
        const auto grace = requested_grace == UINT64_MAX ? models::pod_grace_period(spec) : requested_grace;
        const auto node_name = spec ? spec->get_string("nodeName") : "";
        if (!stopping_node.empty() && (node_name != stopping_node || !models::deleting(meta)))
            return store_failure(storage::Status::VersionConflict(), "pods", name);
        const auto* status = pdoc.get("status");
        const auto phase = status ? status->get_string("phase") : "";
        const bool finished = phase == "Succeeded" || phase == "Failed";
        // Even a zero-grace DELETE cannot erase a result the Job has yet
        // to count. On a board without UTC the zero grace field carries
        // the pending deletion until the controller releases the finalizer.
        const bool tracking = finished && models::job_tracking(*meta);
        const bool held = models::has_finalizers(meta, models::kJobTracking);
        const bool stopped = models::pod_stopped(pdoc);
        // Zero terminationGracePeriodSeconds means stop immediately.
        // Only an explicit zero-grace DELETE (or kubelet acknowledgement)
        // may release a bound ordinal without a terminal status.
        const bool force = !grace && ((!eviction && requested_grace == 0) || !models::has_owner(pdoc, "StatefulSet"));
        const bool remove = !tracking && !held && (stopped || force);
        const bool acknowledge = !stopping_node.empty() && held && !stopped;
        uint64_t written = 0;
        std::string updated;
        storage::Status ps;
        if (remove) {
            ps = store_.remove(key, existing_version);
        } else if (models::deleting(meta) && !acknowledge) {
            // A retried graceful DELETE must not finalize a running Pod.
            HttpResponse resp;
            resp.status_code = held ? 202 : 200;
            resp.body = std::move(existing_json);
            return resp;
        } else {
            if (acknowledge) {
                models::mark_pod_stopped(pdoc, "Terminated");
            } else {
                if (stopped && !finished) models::release_finalizer(*meta, models::kJobTracking);
                models::mark_deleting(*meta, stopped ? 0 : grace, now);
            }
            updated = pdoc.to_string();
            ps = store_.put_extended(key, updated, true, true, existing_version, &written);
        }
        if (turn.retry(ps, attempt)) {
            // Written meanwhile (a status update): mark the newer pod
            if (!store_.get_extended(key, existing_json, &existing_version).ok()) {
                return make_status(404, "NotFound", "pods \"" + name + "\" not found", name, "pods");
            }
            continue;
        }
        if (ps.code == storage::StatusCode::NotFound) return make_status(404, "NotFound", "Pod already deleted", name, "pods");
        if (!ps.ok()) return store_failure(ps, "pods", name);
        if (remove) break;
        HttpResponse resp;
        resp.status_code = held ? 202 : 200;
        resp.content_type = "application/json";
        resp.body = storage::inject_resource_version(updated, dry_run() ? existing_version : written);
        return resp;
    }
    return make_status(200, "Success", "pods \"" + name + "\" deleted");
}

// Revision numbers are assigned by the Deployment controller. Neither a
// restored manifest nor an annotation replacement may roll the counter back.
static void preserve_revision(models::JsonValue& meta, const models::JsonValue* previous = nullptr) {
    const auto* prior = previous ? previous->get("annotations") : nullptr;
    const auto* value = prior ? prior->get(models::kDeploymentRevision) : nullptr;
    auto* annotations = meta.get_mut("annotations");
    if (!value) {
        if (annotations) annotations->remove(models::kDeploymentRevision);
        return;
    }
    if (!annotations || !annotations->is_object()) {
        models::JsonValue empty(models::JsonType::Object);
        meta.set("annotations", std::move(empty));
        annotations = meta.get_mut("annotations");
    }
    annotations->set(models::kDeploymentRevision, *value);
}

HttpResponse RouteHandler::handle_scale(const HttpRequest& req, const RouteMatch& match) {
    ResourceInfo info;
    if (!resource_info(match.category, info) || match.resource_name.empty())
        return make_status(404, "NotFound", "No such scale subresource");
    if (req.method != HttpMethod::Get && req.method != HttpMethod::Head &&
        req.method != HttpMethod::Patch && req.method != HttpMethod::Put)
        return make_status(405, "MethodNotAllowed", "Unsupported scale method");
    const std::string name(match.resource_name);
    const std::string ns(match.namespace_name);
    const std::string key = info.root + ns + "/" + name;
    const std::string plural = std::string(info.plural) + ".apps";
    ObjectWrite write;
    // Only mutate spec.replicas, without copying the whole Pod template.
    for (;;) {
        models::JsonValue doc;
        HttpResponse failure;
        if (!write.read(store_, key, plural, name, doc, failure)) return failure;
        int64_t replicas = 1;
        const models::JsonValue* spec = doc.get("spec");
        if (spec && spec->is_object()) replicas = spec->get_int("replicas", 1);
        auto selector = models::format_label_selector(spec ? spec->get("selector") : nullptr);
        if (selector == "<none>") selector.clear();
        const models::JsonValue* dstatus = doc.get("status");
        int64_t observed = (dstatus && dstatus->is_object()) ? dstatus->get_int("replicas", 0) : 0;

        if (req.method == HttpMethod::Put || req.method == HttpMethod::Patch) {
            // kubectl scale: the desired count lands in spec.replicas; the
            // workload controller does the rest
            if (match.category == RouteCategory::ReplicaSetScale && models::managed_replica_set(doc))
                return protected_revision();
            models::JsonValue in;
            std::string perr;
            const bool json_patch = req.method == HttpMethod::Patch && models::is_json_patch(req.content_type);
            if (req.body.empty() || !models::parse_json(req.body, in, perr) || !(in.is_object() || json_patch)) {
                return make_status(400, "BadRequest", "Failed to parse request body: " + perr);
            }
            if (json_patch) {
                // A JSON patch addresses the Scale object the client reads
                models::JsonValue scale;
                auto json = scale_json(name, ns, write.uid, replicas, observed, selector);
                if (!models::parse_json(storage::inject_resource_version(json, write.version), scale, perr)) {
                    return make_status(500, "InternalError", "Failed to build the Scale object");
                }
                if (int code = models::apply_patch(scale, in, req.content_type, &perr)) return patch_failure(code, perr);
                in = std::move(scale);
            }
            const models::JsonValue* in_spec = in.get("spec");
            if (!in_spec || !in_spec->get("replicas")) {
                return make_status(422, "Invalid", "Scale.spec.replicas: Required value");
            }
            if (!models::valid_replica_count(*in_spec->get("replicas")))
                return make_status(422, "Invalid", "Scale.spec.replicas: expected a non-negative integer");
            if (!identity_matches(in.get("metadata"), write.uid, write.version))
                return store_failure(storage::Status::VersionConflict(), plural, name);
            replicas = in_spec->get_int("replicas", replicas);
            if (int code = models::set_workload_scale(doc, static_cast<int32_t>(replicas),
                                                       match.category == RouteCategory::StatefulSetScale,
                                                       update_manager(req, "scale"), perr))
                return patch_failure(code, perr);
            auto ps = store_.put_extended(key, doc.to_string(), true, true, write.version, &write.version);
            if (write.retry(ps)) continue;
            if (!ps.ok()) return store_failure(ps, plural, name);
        }

        HttpResponse resp;
        resp.status_code = 200;
        resp.content_type = "application/json";
        if (req.method == HttpMethod::Head) {
            resp.body = "";
        } else {
            resp.body = storage::inject_resource_version(scale_json(name, ns, write.uid, replicas, observed, selector), write.version);
        }
        return resp;
    }
}

HttpResponse RouteHandler::handle_deployments(const HttpRequest& req, const RouteMatch& match, mem::MonotonicArena& arena, osal::Socket* client_sock) {
    // Empty namespace on the collection means the cluster-wide listing
    const bool cluster_wide = match.namespace_name.empty() && match.category == RouteCategory::DeploymentsNsCollection;
    std::string ns = match.namespace_name.empty() ? "default" : std::string(match.namespace_name);

    if (match.category == RouteCategory::DeploymentsNsCollection) {
        if (req.method == HttpMethod::Head) {
            HttpResponse resp;
            resp.status_code = 200;
            resp.content_type = req.as_table ? "application/json;as=Table;v=v1;g=meta.k8s.io" : "application/json";
            resp.body = "";
            resp.is_chunked = false;
            return resp;
        } else if (req.method == HttpMethod::Get) {
            std::vector<storage::StoredValue> dep_jsons;
            HttpResponse sel_err;
            ListMetadata rv;
            if (!select_list(req, cluster_wide ? std::string("/registry/deployments/") : "/registry/deployments/" + ns + "/", dep_jsons, rv, sel_err)) {
                return sel_err;
            }
            ResourceInfo info;
            resource_info(match.category, info);
            return list_response(req, info, dep_jsons, rv, client_sock);
        } else if (req.method == HttpMethod::Post) {
            if (req.body.empty()) {
                return make_status(400, "BadRequest", "Failed to parse request body: empty body");
            }
            models::JsonValue doc;
            std::string err;
            if (!models::parse_json(req.body, doc, err) || !doc.is_object()) {
                return make_status(400, "BadRequest", "Failed to parse request body: " + err);
            }

            if (int code = prepare_create(doc, err)) return patch_failure(code, err);
            const models::JsonValue* meta = doc.get("metadata");
            std::string dep_name = meta ? meta->get_string("name", "") : "";
            if (dep_name.empty()) {
                return make_status(400, "BadRequest", "Deployment is invalid: metadata.name is required");
            }
            if (dep_name == "." || dep_name == ".." || dep_name.find_first_of("/%") != std::string::npos ||
                (meta->get("namespace") && !meta->get_string("namespace", "").empty() && meta->get_string("namespace", "") != ns))
                return make_status(422, "Invalid", "Deployment metadata must match the request path");

            if (auto why = pod_spec_error(doc, true); !why.empty()) return make_status(422, "Invalid", why);
            models::DeploymentPolicy policy;
            if (auto why = models::deployment_policy(doc, policy); !why.empty()) return make_status(422, "Invalid", why);
            const auto& spec = *doc.get("spec");
            if (auto why = models::workload_selector(spec, spec.get("template")->get("metadata"), nullptr, "pod-template-hash"); !why.empty())
                return make_status(422, "Invalid", why);
            const std::string key = "/registry/deployments/" + ns + "/" + dep_name;

            std::string existing;
            if (store_.get(key, existing).ok()) {
                return make_status(409, "AlreadyExists", "deployments.apps \"" + dep_name + "\" already exists", dep_name, "deployments");
            }

            ResourceInfo dinfo;
            resource_info(RouteCategory::DeploymentsNsCollection, dinfo);
            // A restored manifest must never adopt another controller's
            // pods by copying its UID or observed generation.
            auto* new_meta = doc.get_mut("metadata");
            preserve_revision(*new_meta);
            if (auto why = models::validate_finalizers(new_meta->get("finalizers")); !why.empty())
                return make_status(422, "Invalid", why);
            for (const char* field : {"uid", "generation", "creationTimestamp", "resourceVersion",
                                      "deletionTimestamp", "deletionGracePeriodSeconds"}) new_meta->remove(field);
            stamp_new_object(doc, ns, dinfo);

            // No pods exist yet: status reflects that until the deployment
            // controller observes real pods (never the requested count).
            {
                models::JsonValue st(models::JsonType::Object);
                st.set("observedGeneration", jnum(0));
                st.set("replicas", jnum(0));
                st.set("readyReplicas", jnum(0));
                st.set("availableReplicas", jnum(0));
                st.set("updatedReplicas", jnum(0));
                doc.set("status", std::move(st));
            }

            std::string dep_json = doc.to_string();
            uint64_t version = 0;
            auto ps = store_.put_extended(key, dep_json, false, true, 0, &version);
            if (!ps.ok()) return store_failure(ps, "deployments.apps", dep_name);

            HttpResponse resp;
            resp.status_code = 201;
            resp.content_type = "application/json";
            resp.body = storage::inject_resource_version(dep_json, version);
            return resp;
        } else if (req.method == HttpMethod::Put) {
            return make_status(405, "MethodNotAllowed", "PUT not allowed on collection endpoint " + req.path);
        } else {
            return make_status(405, "MethodNotAllowed", std::string(http_method_str(req.method)) + " not allowed on collection endpoint " + req.path);
        }
    }

    if (req.method == HttpMethod::Post) {
        return make_status(405, "MethodNotAllowed", "POST not allowed on resource instance " + req.path);
    }

    std::string name(match.resource_name);
    const std::string key = "/registry/deployments/" + ns + "/" + name;
    if (req.method == HttpMethod::Delete) {
        if (match.category != RouteCategory::DeploymentItem)
            return make_status(405, "MethodNotAllowed", "DELETE not allowed on " + req.path);
        return delete_object(store_, req, key, "deployments.apps", name);
    }
    if (req.method == HttpMethod::Head || req.method == HttpMethod::Get) {
        std::string existing_json;
        auto lookup = store_.get(key, existing_json);
        if (lookup.code == storage::StatusCode::NotFound)
            return make_status(404, "NotFound", "deployments.apps \"" + name + "\" not found", name, "deployments");
        if (!lookup.ok()) return store_failure(lookup, "deployments.apps", name);
        HttpResponse resp;
        resp.status_code = 200;
        // kubectl get <kind> <name> asks for a Table; answer with one row
        if (req.method == HttpMethod::Head) return resp;
        if (req.as_table) {
            resp.content_type = "application/json;as=Table;v=v1;g=meta.k8s.io";
            resp.body = TableSerializer::build_deployments_table_json(std::vector<std::string>{existing_json}, store_.current_version());
        } else {
            resp.content_type = "application/json";
            resp.body = existing_json;
        }
        return resp;
    }

    ObjectWrite write;

    if (req.method != HttpMethod::Put && req.method != HttpMethod::Patch)
        return make_status(405, "MethodNotAllowed", std::string(http_method_str(req.method)) + " not allowed on " + req.path);

    models::JsonValue input;
    std::string err;
    if (req.body.empty() || !models::parse_json(req.body, input, err) || (req.method == HttpMethod::Put && !input.is_object()))
        return make_status(400, "BadRequest", "Failed to parse request body: " + err);

    for (;;) {
        models::JsonValue old_doc;
        HttpResponse failure;
        if (!write.read(store_, key, "deployments.apps", name, old_doc, failure)) return failure;
        const models::FinalizerGuard guard(old_doc.get("metadata"));
        models::JsonValue doc;
        if (req.method == HttpMethod::Patch) {
            doc = old_doc;
            if (int code = patch_resource(req, doc, input, write.version, err)) return patch_failure(code, err);
        } else {
            doc = input;
        }
        if (!identity_matches(doc.get("metadata"), write.uid, write.version))
            return store_failure(storage::Status::VersionConflict(), "deployments.apps", name);
        if (match.category == RouteCategory::DeploymentStatus) {
            // The status endpoint cannot replace the template or scale a deployment.
            if (const auto* status = doc.get("status")) old_doc.set("status", *status);
            doc = std::move(old_doc);
        } else {
            if (auto why = pod_spec_error(doc, true); !why.empty()) return make_status(422, "Invalid", why);
            models::DeploymentPolicy policy;
            if (auto why = models::deployment_policy(doc, policy); !why.empty()) return make_status(422, "Invalid", why);
            const auto& spec = *doc.get("spec");
            if (auto why = models::workload_selector(spec, spec.get("template")->get("metadata"), &old_doc, "pod-template-hash"); !why.empty())
                return make_status(422, "Invalid", why);
            carry_server_fields(old_doc, doc, true);
            if (const auto* st = old_doc.get("status")) doc.set("status", *st);
            auto* meta = doc.get_mut("metadata");
            if (meta->get_string("name", name) != name || meta->get_string("namespace", ns) != ns)
                return make_status(422, "Invalid", "Deployment metadata must match the request path");
            restore_identity(old_doc, *meta, name, ns);
            preserve_revision(*meta, old_doc.get("metadata"));
            if (int code = track_update(req, old_doc, doc, err)) return patch_failure(code, err);
        }
        const std::string updated = doc.to_string();
        if (applying() && models::json_equal(old_doc, doc)) return unchanged_apply(updated, write.version);
        auto ps = save_or_finalize(store_, key, doc, guard, updated, write.version, &write.version);
        if (write.retry(ps)) continue;
        if (!ps.ok()) return store_failure(ps, "deployments.apps", name);
        HttpResponse resp;
        resp.status_code = 200;
        resp.content_type = "application/json";
        resp.body = storage::inject_resource_version(updated, write.version);
        return resp;
    }
}

// A kubelet without a wall clock renews its lease without renewTime; the
// control plane stamps the renewal on arrival when its own clock is set.
static void fill_renew_time(models::JsonValue& lease) {
    models::JsonValue* spec = lease.get_mut("spec");
    if (!spec || !spec->is_object() || !spec->get_string("renewTime", "").empty()) return;
    std::string now = models::now_micro_time();
    if (!now.empty()) spec->set("renewTime", jstr(now));
}

// =============================================================================
// Shared resource plumbing: descriptions, lists, selectors, stamping
// =============================================================================
bool RouteHandler::resource_info(RouteCategory c, ResourceInfo& out) {
    switch (c) {
        case RouteCategory::NodesCollection: case RouteCategory::NodeItem: case RouteCategory::NodeStatus:
            out = {"Node", "v1", "NodeList", "nodes", "/registry/nodes/", false}; return true;
        case RouteCategory::PodsClusterCollection: case RouteCategory::PodsNsCollection:
        case RouteCategory::PodItem: case RouteCategory::PodStatus: case RouteCategory::PodLog:
            out = {"Pod", "v1", "PodList", "pods", "/registry/pods/", true}; return true;
        case RouteCategory::DeploymentsNsCollection: case RouteCategory::DeploymentItem:
        case RouteCategory::DeploymentStatus: case RouteCategory::DeploymentScale:
            out = {"Deployment", "apps/v1", "DeploymentList", "deployments", "/registry/deployments/", true}; return true;
        case RouteCategory::NamespacesCollection: case RouteCategory::NamespaceItem: case RouteCategory::NamespaceFinalize:
            out = {"Namespace", "v1", "NamespaceList", "namespaces", controller::kNamespaceRoot, false}; return true;
        case RouteCategory::LeasesNsCollection: case RouteCategory::LeaseItem:
            out = {"Lease", "coordination.k8s.io/v1", "LeaseList", "leases", "/registry/leases/", true}; return true;
        case RouteCategory::ServicesNsCollection: case RouteCategory::ServiceItem:
            out = {"Service", "v1", "ServiceList", "services", "/registry/services/", true}; return true;
        case RouteCategory::DaemonSetsNsCollection: case RouteCategory::DaemonSetItem: case RouteCategory::DaemonSetStatus:
            out = {"DaemonSet", "apps/v1", "DaemonSetList", "daemonsets", "/registry/daemonsets/", true}; return true;
        case RouteCategory::StatefulSetsNsCollection: case RouteCategory::StatefulSetItem:
        case RouteCategory::StatefulSetStatus: case RouteCategory::StatefulSetScale:
            out = {"StatefulSet", "apps/v1", "StatefulSetList", "statefulsets", models::kStatefulSets, true}; return true;
        case RouteCategory::ReplicaSetsNsCollection: case RouteCategory::ReplicaSetItem: case RouteCategory::ReplicaSetStatus:
        case RouteCategory::ReplicaSetScale:
            out = {"ReplicaSet", "apps/v1", "ReplicaSetList", "replicasets", models::kReplicaSets, true}; return true;
        case RouteCategory::ControllerRevisionsNsCollection: case RouteCategory::ControllerRevisionItem:
            out = {"ControllerRevision", "apps/v1", "ControllerRevisionList", "controllerrevisions", models::kControllerRevisions, true}; return true;
        case RouteCategory::JobsNsCollection: case RouteCategory::JobItem: case RouteCategory::JobStatus:
            out = {"Job", "batch/v1", "JobList", "jobs", "/registry/jobs/", true}; return true;
        case RouteCategory::CronJobsNsCollection: case RouteCategory::CronJobItem: case RouteCategory::CronJobStatus:
            out = {"CronJob", "batch/v1", "CronJobList", "cronjobs", models::kCronPrefix, true}; return true;
        case RouteCategory::EventsCollection: case RouteCategory::EventItem:
            out = {"Event", "v1", "EventList", "events", "/registry/events/", true}; return true;
        case RouteCategory::ConfigMapsCollection: case RouteCategory::ConfigMapItem:
            out = {"ConfigMap", "v1", "ConfigMapList", "configmaps", "/registry/configmaps/", true}; return true;
        case RouteCategory::ServiceAccountsCollection: case RouteCategory::ServiceAccountItem:
            out = {"ServiceAccount", "v1", "ServiceAccountList", "serviceaccounts", models::kServiceAccounts, true}; return true;
        case RouteCategory::RolesCollection: case RouteCategory::RoleItem:
            out = {"Role", "rbac.authorization.k8s.io/v1", "RoleList", "roles", models::kRoles, true}; return true;
        case RouteCategory::RoleBindingsCollection: case RouteCategory::RoleBindingItem:
            out = {"RoleBinding", "rbac.authorization.k8s.io/v1", "RoleBindingList", "rolebindings", models::kRoleBindings, true}; return true;
        case RouteCategory::QuotasCollection: case RouteCategory::QuotaItem: case RouteCategory::QuotaStatus:
            out = {"ResourceQuota", "v1", "ResourceQuotaList", "resourcequotas", controller::kQuotaRoot, true}; return true;
        case RouteCategory::LimitRangesCollection: case RouteCategory::LimitRangeItem:
            out = {"LimitRange", "v1", "LimitRangeList", "limitranges", controller::kLimitRangeRoot, true}; return true;
        case RouteCategory::ClaimsCollection: case RouteCategory::ClaimItem: case RouteCategory::ClaimStatus:
            out = {"PersistentVolumeClaim", "v1", "PersistentVolumeClaimList", "persistentvolumeclaims", models::kClaimPrefix, true}; return true;
        case RouteCategory::SecretsCollection: case RouteCategory::SecretItem:
            out = {"Secret", "v1", "SecretList", "secrets", "/registry/secrets/", true}; return true;
        case RouteCategory::IngressesCollection: case RouteCategory::IngressItem:
            out = {"Ingress", "networking.k8s.io/v1", "IngressList", "ingresses", "/registry/ingresses/", true}; return true;
        case RouteCategory::NetworkPoliciesCollection: case RouteCategory::NetworkPolicyItem:
            out = {"NetworkPolicy", "networking.k8s.io/v1", "NetworkPolicyList", "networkpolicies", "/registry/networkpolicies/", true}; return true;
        case RouteCategory::AutoscalersCollection: case RouteCategory::AutoscalerItem: case RouteCategory::AutoscalerStatus:
            out = {models::kHpaKind, models::kHpaVersion, "HorizontalPodAutoscalerList", "horizontalpodautoscalers", models::kAutoscalers, true}; return true;
        case RouteCategory::PodDisruptionBudgetsCollection: case RouteCategory::PodDisruptionBudgetItem: case RouteCategory::PodDisruptionBudgetStatus:
            out = {"PodDisruptionBudget", "policy/v1", "PodDisruptionBudgetList", "poddisruptionbudgets", controller::kBudgetPrefix, true}; return true;
        case RouteCategory::FirmwareRolloutsCollection: case RouteCategory::FirmwareRolloutItem:
            out = {"FirmwareRollout", "kube32.io/v1", "FirmwareRolloutList", "firmwarerollouts", "/registry/firmwarerollouts/", false}; return true;
        case RouteCategory::DevicesCollection: case RouteCategory::DeviceItem: case RouteCategory::DeviceStatus:
            out = {"Device", "kube32.io/v1", "DeviceList", "devices", "/registry/devices/", true}; return true;
        case RouteCategory::CheckpointsCollection: case RouteCategory::CheckpointItem: case RouteCategory::CheckpointStatus:
            out = {"Checkpoint", "kube32.io/v1", "CheckpointList", "checkpoints", "/registry/checkpoints/", true}; return true;
        default:
            return false;
    }
}

// Minimal OpenAPI v3 for kubectl. kubectl apply/create validate with
// fieldValidation=Strict when the group's OpenAPI document lists that query
// parameter on the kind's PATCH operation; otherwise they need a full schema
// for client-side validation (which kube32 does not serve). The documents
// list exactly the kinds this server stores and the parameter it honours.
std::string RouteHandler::openapi_v3_document(const std::string& path) const {
    struct Kind { const char* gv_path; const char* group; const char* version; const char* kind; const char* plural; bool namespaced; };
    static const Kind kKinds[] = {
        {"api/v1", "", "v1", "Pod", "pods", true},
        {"api/v1", "", "v1", "Node", "nodes", false},
        {"api/v1", "", "v1", "Namespace", "namespaces", false},
        {"api/v1", "", "v1", "Service", "services", true},
        {"api/v1", "", "v1", "ConfigMap", "configmaps", true},
        {"api/v1", "", "v1", "ServiceAccount", "serviceaccounts", true},
        {"api/v1", "", "v1", "ResourceQuota", "resourcequotas", true},
        {"api/v1", "", "v1", "LimitRange", "limitranges", true},
        {"api/v1", "", "v1", "PersistentVolumeClaim", "persistentvolumeclaims", true},
        {"api/v1", "", "v1", "Secret", "secrets", true},
        {"api/v1", "", "v1", "Event", "events", true},
        {"apis/rbac.authorization.k8s.io/v1", models::kRbacGroup, "v1", "Role", "roles", true},
        {"apis/rbac.authorization.k8s.io/v1", models::kRbacGroup, "v1", "RoleBinding", "rolebindings", true},
        {"apis/apps/v1", "apps", "v1", "Deployment", "deployments", true},
        {"apis/apps/v1", "apps", "v1", "DaemonSet", "daemonsets", true},
        {"apis/apps/v1", "apps", "v1", "StatefulSet", "statefulsets", true},
        {"apis/apps/v1", "apps", "v1", "ReplicaSet", "replicasets", true},
        {"apis/apps/v1", "apps", "v1", "ControllerRevision", "controllerrevisions", true},
        {"apis/batch/v1", "batch", "v1", "Job", "jobs", true},
        {"apis/batch/v1", "batch", "v1", "CronJob", "cronjobs", true},
        {"apis/autoscaling/v2", "autoscaling", "v2", models::kHpaKind, "horizontalpodautoscalers", true},
        {"apis/policy/v1", "policy", "v1", "PodDisruptionBudget", "poddisruptionbudgets", true},
        {"apis/coordination.k8s.io/v1", "coordination.k8s.io", "v1", "Lease", "leases", true},
        {"apis/networking.k8s.io/v1", "networking.k8s.io", "v1", "Ingress", "ingresses", true},
        {"apis/networking.k8s.io/v1", "networking.k8s.io", "v1", "NetworkPolicy", "networkpolicies", true},
        {"apis/kube32.io/v1", "kube32.io", "v1", "FirmwareRollout", "firmwarerollouts", false},
        {"apis/kube32.io/v1", "kube32.io", "v1", "Device", "devices", true},
        {"apis/kube32.io/v1", "kube32.io", "v1", "Checkpoint", "checkpoints", true},
    };
    if (path == "/openapi/v3") {
        std::string out = "{\"paths\":{";
        std::string last;
        bool first = true;
        for (const auto& k : kKinds) {
            if (last == k.gv_path) continue;
            last = k.gv_path;
            if (!first) out += ",";
            first = false;
            out += std::string("\"") + k.gv_path + "\":{\"serverRelativeURL\":\"/openapi/v3/" + k.gv_path + "\"}";
        }
        out += "}}";
        return out;
    }
    std::string gv = path.substr(std::string("/openapi/v3/").size());
    std::string out = "{\"openapi\":\"3.0.0\",\"info\":{\"title\":\"kube32\",\"version\":\"v1.33.0-kube32\"},\"paths\":{";
    bool any = false;
    for (const auto& k : kKinds) {
        if (gv != k.gv_path) continue;
        if (any) out += ",";
        any = true;
        std::string item = std::string("/") + k.gv_path + (k.namespaced ? "/namespaces/{namespace}/" : "/") + k.plural + "/{name}";
        out += "\"" + item + "\":{\"patch\":{\"x-kubernetes-group-version-kind\":{\"group\":\"" + k.group + "\",\"version\":\"" +
               k.version + "\",\"kind\":\"" + k.kind + "\"},\"parameters\":[{\"name\":\"fieldValidation\",\"in\":\"query\",\"schema\":{\"type\":\"string\"}}]}}";
    }
    if (!any) return std::string();
    out += "}}";
    return out;
}

namespace {

// Zero-allocation scanner for top-level keys of a JSON object. Calls `on_key`
// for each unescaped member name (and optionally inspects the value slice).
// Returns false if the slice is malformed or contains escaped keys so the
// caller can fall back to full parsing (which preserves exact 400 behavior).
template <class Fn>
bool scan_object_keys(std::string_view s, Fn&& on_key) {
    size_t i = 0;
    auto skip_ws = [&] {
        while (i < s.size() && (s[i] == ' ' || s[i] == '\t' || s[i] == '\r' || s[i] == '\n')) ++i;
    };
    auto skip_string = [&]() -> bool {
        if (i >= s.size() || s[i] != '"') return false;
        ++i;
        while (i < s.size()) {
            const char c = s[i++];
            if (c == '"') return true;
            if (c == '\\') {
                if (i >= s.size()) return false;
                ++i;
            } else if (static_cast<unsigned char>(c) < 0x20) {
                return false;
            }
        }
        return false;
    };
    auto skip_value = [&](size_t& val_start, size_t& val_end) -> bool {
        skip_ws();
        if (i >= s.size()) return false;
        val_start = i;
        const char c = s[i];
        if (c == '"') {
            if (!skip_string()) return false;
            val_end = i;
            return true;
        }
        if (c == '{' || c == '[') {
            int depth = 0;
            while (i < s.size()) {
                const char ch = s[i];
                if (ch == '"') {
                    if (!skip_string()) return false;
                    continue;
                }
                if (ch == '{' || ch == '[') {
                    if (++depth > 32) return false;
                } else if (ch == '}' || ch == ']') {
                    if (--depth == 0) {
                        ++i;
                        val_end = i;
                        return true;
                    }
                }
                ++i;
            }
            return false;
        }
        while (i < s.size()) {
            const char ch = s[i];
            if (ch == ',' || ch == '}' || ch == ']' || ch == ' ' || ch == '\t' || ch == '\r' || ch == '\n') break;
            ++i;
        }
        val_end = i;
        return val_end > val_start;
    };

    skip_ws();
    if (i >= s.size() || s[i] != '{') return false;
    ++i;
    skip_ws();
    if (i < s.size() && s[i] == '}') {
        ++i;
        skip_ws();
        return i == s.size();
    }
    while (i < s.size()) {
        skip_ws();
        if (i >= s.size() || s[i] != '"') return false;
        const size_t key_start = i + 1;
        if (!skip_string()) return false;
        const size_t key_end = i - 1;
        const std::string_view key = s.substr(key_start, key_end - key_start);
        if (key.find('\\') != std::string_view::npos) return false;
        skip_ws();
        if (i >= s.size() || s[i] != ':') return false;
        ++i;
        size_t val_start = 0, val_end = 0;
        if (!skip_value(val_start, val_end)) return false;
        if (!on_key(key, s.substr(val_start, val_end - val_start))) return true;
        skip_ws();
        if (i < s.size() && s[i] == '}') {
            ++i;
            skip_ws();
            return i == s.size();
        }
        if (i >= s.size() || s[i] != ',') return false;
        ++i;
    }
    return false;
}

} // namespace

bool RouteHandler::strict_fields_ok(RouteCategory category, std::string_view api_group, const std::string& body, std::string& out_unknown) const {
    ResourceInfo info;
    if (!resource_info(category, info)) return true;   // not a stored kind: nothing to check here
    static const char* const kCommon[] = {"apiVersion", "kind", "metadata"};
    static const char* const kSpecStatus[] = {"spec", "status"};
    static const char* const kConfigMap[] = {"data", "binaryData", "immutable"};
    static const char* const kSecret[] = {"data", "stringData", "type", "immutable"};
    static const char* const kEvent[] = {"involvedObject", "reason", "message", "source", "firstTimestamp", "lastTimestamp", "count",
                                         "type", "eventTime", "series", "action", "related", "reportingComponent", "reportingInstance"};
    static const char* const kEventV1[] = {"regarding", "related", "note", "reason", "type", "action", "reportingController",
                                           "reportingInstance", "eventTime", "series", "deprecatedSource",
                                           "deprecatedFirstTimestamp", "deprecatedLastTimestamp", "deprecatedCount"};
    static const char* const kLease[] = {"spec"};
    static const char* const kMeta[] = {"name", "generateName", "namespace", "uid", "resourceVersion", "generation", "creationTimestamp",
                                        "deletionTimestamp", "deletionGracePeriodSeconds", "labels", "annotations", "ownerReferences",
                                        "finalizers", "managedFields", "selfLink"};
    auto in = [](std::string_view key, const char* const* list, size_t n) {
        for (size_t i = 0; i < n; ++i) if (key == list[i]) return true;
        return false;
    };
    const std::string_view kind = info.kind;
    auto check_top_key = [&](std::string_view key) -> bool {
        if (in(key, kCommon, 3)) return true;
        if (kind == "ConfigMap") return in(key, kConfigMap, 3);
        if (kind == "ServiceAccount") return key == "secrets" || key == "imagePullSecrets" || key == "automountServiceAccountToken";
        if (kind == "Role") return key == "rules";
        if (kind == "RoleBinding") return key == "subjects" || key == "roleRef";
        if (kind == "Secret") return in(key, kSecret, 4);
        if (kind == "Event" && api_group == "events.k8s.io") return in(key, kEventV1, sizeof(kEventV1) / sizeof(kEventV1[0]));
        if (kind == "Event") return in(key, kEvent, sizeof(kEvent) / sizeof(kEvent[0]));
        if (kind == "Lease") return in(key, kLease, 1);
        return in(key, kSpecStatus, 2);
    };

    // Fast path: scan top-level and metadata keys without building a DOM.
    // On any suspected unknown key or escape, confirm with strict parse_json
    // so malformed JSON always falls through to the handler's 400 parse error.
    bool saw_unknown = false;
    std::string_view meta_slice;
    const bool scanned_top = scan_object_keys(body, [&](std::string_view key, std::string_view val) {
        if (!check_top_key(key)) {
            out_unknown.assign(key);
            saw_unknown = true;
            return false;
        }
        if (key == "metadata") meta_slice = val;
        return true;
    });
    if (scanned_top && !saw_unknown) {
        if (meta_slice.empty() || meta_slice.front() != '{') return true;
        bool meta_unknown = false;
        const bool scanned_meta = scan_object_keys(meta_slice, [&](std::string_view key, std::string_view) {
            if (!in(key, kMeta, sizeof(kMeta) / sizeof(kMeta[0]))) {
                out_unknown = "metadata." + std::string(key);
                meta_unknown = true;
                return false;
            }
            return true;
        });
        if (scanned_meta && !meta_unknown) return true;
    }

    models::JsonValue doc;
    std::string err;
    if (!models::parse_json(body, doc, err) || !doc.is_object()) return true;   // the handler reports parse errors
    for (const auto& kv : doc.members()) {
        if (!check_top_key(kv.first)) { out_unknown = kv.first; return false; }
    }
    if (const models::JsonValue* meta = doc.get("metadata")) {
        if (meta->is_object()) {
            for (const auto& kv : meta->members()) {
                if (!in(kv.first, kMeta, sizeof(kMeta) / sizeof(kMeta[0]))) { out_unknown = "metadata." + kv.first; return false; }
            }
        }
    }
    return true;
}

namespace {

// A continuation carries the first page's revision, scope and last key.
// The radix tree visits in branch order. Keep the smallest requested keys
// so limit=1 holds one object even in a namespace with hundreds of Pods.
template <class Row>
struct ListWindow {
    uint64_t limit{0}, requested{0}, matches{0};
    bool exact{false};
    std::string start;
    std::map<std::string, Row> page;

    static std::string scope(const HttpRequest& req) {
        std::string fields, labels;
        query_param(req.query_string, "fieldSelector", fields);
        query_param(req.query_string, "labelSelector", labels);
        return req.path + "\n" + fields + "\n" + labels;
    }

    std::string parse(const HttpRequest& req) {
        std::string value, match, token;
        if (query_param(req.query_string, "limit", value) && !decimal_uint(value, limit))
            return "limit must be an unsigned integer";
        value.clear();
        if (query_param(req.query_string, "resourceVersion", value) && !value.empty() && !decimal_uint(value, requested))
            return "invalid resourceVersion";
        query_param(req.query_string, "resourceVersionMatch", match);
        query_param(req.query_string, "continue", token);
        if (!token.empty()) {
            if (requested || !match.empty()) return "continue cannot be combined with resourceVersion or resourceVersionMatch";
            std::string raw, err;
            models::JsonValue doc;
            if (!base64url_decode(token, raw) || !models::parse_json(raw, doc, err) ||
                !decimal_uint(doc.get_string("rv"), requested) || doc.get_string("scope") != scope(req) ||
                (start = doc.get_string("start")).empty()) return "continue key is not valid for this list";
            exact = true;
            return {};
        }
        if (!match.empty() && (value.empty() || (match != "NotOlderThan" && match != "Exact")))
            return "resourceVersionMatch requires a resourceVersion and must be Exact or NotOlderThan";
        if (match == "Exact" && !requested) return "Exact needs a positive resourceVersion";
        exact = match == "Exact" || (match.empty() && requested && limit);
        return {};
    }

    bool paged() const { return limit || !start.empty(); }

    void add(const std::string& key, const Row& json) {
        if (key <= start) return;
        ++matches;
        if (limit && page.size() == limit) {
            auto last = std::prev(page.end());
            if (key >= last->first) return;
            page.erase(last);
        }
        page.emplace(key, json);
    }

    void finish(const HttpRequest& req, ListMetadata& meta, std::vector<Row>& out) {
        if (matches > page.size()) {
            const uint64_t version = meta.version;
            const std::string raw = "{\"rv\":\"" + std::to_string(version) + "\",\"scope\":\"" +
                escape_json(scope(req)) + "\",\"start\":\"" + escape_json(page.rbegin()->first) + "\"}";
            meta.continue_token = base64url_encode(raw);
            meta.remaining = matches - page.size();
        }
        out.reserve(page.size());
        for (auto& item : page) out.push_back(std::move(item.second));
    }
};

HttpResponse missing_revision(uint64_t requested, uint64_t current) {
    if (requested > current)
        return RouteHandler::make_status(504, "Timeout", "The requested resourceVersion is newer than the store");
    return RouteHandler::make_status(410, "Expired", "The requested snapshot has expired. List again without a continue token.");
}

} // namespace

bool RouteHandler::select_list(const HttpRequest& req, const std::string& prefix, std::vector<storage::StoredValue>& jsons,
                               ListMetadata& meta, HttpResponse& err_out) const {
    uint64_t& version = meta.version;
    ListSelector sel;
    ListWindow<storage::StoredValue> window;
    auto err = window.parse(req);
    if (!err.empty() || !ListSelector::from_query(req.query_string, sel, err)) {
        err_out = make_status(400, "BadRequest", err);
        return false;
    }

    // Exact metadata.name=<exact> prefix narrowing when prefix already scopes
    // to a single namespace or cluster-scoped resource (keys are <prefix><name>).
    std::string scan_prefix = prefix;
    bool exact_key_only = false;
    {
        auto is_scoped_prefix = [](std::string_view p) {
            if (p == "/registry/nodes/" || p == controller::kNamespaceRoot || p == "/registry/firmwarerollouts/") return true;
            // Namespaced single-namespace prefix has 4 slashes: /registry/<kind>/<ns>/
            size_t slashes = 0;
            for (char c : p) if (c == '/') ++slashes;
            return slashes == 4 && !p.empty() && p.back() == '/';
        };
        if (is_scoped_prefix(prefix)) {
            for (const auto& f : sel.fields()) {
                if (f.path == "metadata.name" && f.equals && !f.value.empty() &&
                    f.value.find('/') == std::string::npos) {
                    scan_prefix = prefix + f.value;
                    exact_key_only = true;
                    break;
                }
            }
        }
    }

    // For each changed key, the first change after the requested revision
    // contains its value at that revision. Keep references into the shared
    // replay ring. No second list or full snapshot is kept between requests.
    std::vector<storage::RevisionEvent> history;
    std::map<std::string_view, storage::StoredValue> before;
    bool prepared = false, available = true;
    auto prepare = [&] {
        prepared = true;
        if (window.requested > version) return false;
        if (!window.exact || window.requested == version) return true;
        if (!watch_hub_ || !watch_hub_->history(scan_prefix, window.requested, version, history)) return false;
        for (const auto& e : history) {
            if (exact_key_only && e->key != scan_prefix) continue;
            using storage::WatchEventType;
            before.try_emplace(e->key, e->type == WatchEventType::Added ? nullptr :
                                      e->type == WatchEventType::Deleted ? e->value : e->displaced);
        }
        return true;
    };
    auto emit = [&](const std::string& key, const storage::StoredValue& json) {
        if (!json || !sel.matches_json(*json)) return;
        if (window.paged()) window.add(key, json);
        else jsons.push_back(json);
    };
    auto read = store_.visit_snapshot(scan_prefix, [&](const std::string& key, const storage::StoredValue& json) {
        if (!prepared && !prepare()) return available = false;
        if (exact_key_only && key != scan_prefix) return true;
        if (before.empty() || !before.count(key)) emit(key, json);
        return true;
    }, version);
    if (!read.ok()) {
        err_out = make_status(503, "ServiceUnavailable", "Cannot read the requested collection");
        return false;
    }
    // The current collection can be empty even if the snapshot was not.
    if (!available || (!prepared && !prepare())) {
        err_out = missing_revision(window.requested, version);
        return false;
    }
    for (const auto& [key, value] : before) if (value) emit(std::string(key), value);
    if (window.exact) version = window.requested;
    if (window.paged()) window.finish(req, meta, jsons);
    return true;
}

// Namespace selectors can rely on this label even when an update
// replaces metadata.labels or tries to give another namespace's name.
static void stamp_namespace_name(models::JsonValue& meta, const std::string& name) {
    models::JsonValue* labels = meta.get_mut("labels");
    if (!labels || !labels->is_object()) {
        models::JsonValue empty(models::JsonType::Object);
        meta.set("labels", std::move(empty));
        labels = meta.get_mut("labels");
    }
    labels->set("kubernetes.io/metadata.name", jstr(name));
}

void RouteHandler::stamp_new_object(models::JsonValue& doc, const std::string& ns, const ResourceInfo& info) const {
    if (!doc.get("kind")) doc.set("kind", jstr(info.kind));
    if (!doc.get("apiVersion")) doc.set("apiVersion", jstr(info.api_version));
    models::JsonValue* meta = doc.get_mut("metadata");
    if (!meta || !meta->is_object()) {
        models::JsonValue m(models::JsonType::Object);
        doc.set("metadata", std::move(m));
        meta = doc.get_mut("metadata");
    }
    if (info.namespaced && !ns.empty()) meta->set("namespace", jstr(ns));
    if (std::string_view(info.kind) == "Namespace") stamp_namespace_name(*meta, meta->get_string("name"));
    if (meta->get_string("uid", "").empty()) meta->set("uid", jstr(models::generate_uid()));
    if (doc.get("spec") && meta->get_int("generation", 0) < 1) meta->set("generation", jnum(1));
    if (meta->get_string("creationTimestamp", "").empty()) {
        std::string now = models::now_rfc3339();
        if (!now.empty()) meta->set("creationTimestamp", jstr(now));
    }
}

// =============================================================================
// Watch: write the chunked head here, then the hub owns the socket
// =============================================================================
HttpResponse RouteHandler::handle_watch(const HttpRequest& req, const RouteMatch& match, osal::Socket* client_sock) {
    ResourceInfo info;
    resource_info(match.category, info);
    if (!watch_hub_) {
        return make_status(501, "NotImplemented", "watch is not enabled on this API server");
    }
    if (!client_sock || !client_sock->is_valid()) {
        return make_status(400, "BadRequest", "watch requires a streaming connection");
    }

    WatchSpec spec;
    std::string ns(match.namespace_name);
    spec.prefix = info.root;
    if (info.namespaced && !ns.empty()) spec.prefix += ns + "/";
    spec.kind = info.kind;
    const bool events_v1 = (match.api_group == "events.k8s.io");
    spec.api_version = events_v1 ? "events.k8s.io/v1" : info.api_version;
    std::string err;
    if (!ListSelector::from_query(req.query_string, spec.selector, err)) {
        return make_status(400, "BadRequest", err);
    }
    uint64_t v = 0;
    std::string param;
    if (query_param(req.query_string, "resourceVersion", param) && !param.empty() && !decimal_uint(param, spec.since_version))
        return make_status(400, "BadRequest", "invalid watch resourceVersion");
    if (query_param(req.query_string, "timeoutSeconds", param)) {
        if (!decimal_uint(param, v) || v > UINT32_MAX) return make_status(400, "BadRequest", "invalid watch timeoutSeconds");
        spec.timeout_s = static_cast<uint32_t>(v);
    }
    spec.bookmarks = query_flag(req.query_string, "allowWatchBookmarks");
    spec.send_initial_events = query_flag(req.query_string, "sendInitialEvents");
    if (query_param(req.query_string, "resourceVersionMatch", param) && !param.empty() &&
        (param != "NotOlderThan" || !spec.send_initial_events))
        return make_status(400, "BadRequest", "a watch only accepts NotOlderThan with sendInitialEvents=true");

    std::string content_type = "application/json";
    if (events_v1 && !req.as_table) {
        spec.wrap = [](const std::string& j, uint64_t) { return EventRecorder::to_events_v1(j); };
    } else if (req.as_table) {
        // Server-side Table rows exist for these kinds; others go out as objects
        // and kubectl prints them client-side.
        if (match.category == RouteCategory::PodsClusterCollection || match.category == RouteCategory::PodsNsCollection) {
            spec.wrap = [](const std::string& j, uint64_t rv) { return TableSerializer::build_pods_table_json(std::vector<std::string>{j}, rv); };
        } else if (match.category == RouteCategory::NodesCollection) {
            spec.wrap = [](const std::string& j, uint64_t rv) { return TableSerializer::build_nodes_table_json(std::vector<std::string>{j}, rv); };
        } else if (match.category == RouteCategory::DeploymentsNsCollection) {
            spec.wrap = [](const std::string& j, uint64_t rv) { return TableSerializer::build_deployments_table_json(std::vector<std::string>{j}, rv); };
        } else if (TableSerializer::has_generic_table(info.kind)) {
            std::string kind = info.kind;
            spec.wrap = [kind](const std::string& j, uint64_t rv) { return TableSerializer::build_generic_table_json(kind, std::vector<std::string>{j}, rv); };
        }
        if (spec.wrap) content_type = "application/json;as=Table;v=v1;g=meta.k8s.io";
    }

    if (!watch_hub_->has_capacity()) {
        std::printf("[API] watch refused for %s: %zu streams already open\n", req.path.c_str(),
                    watch_hub_->options().max_streams);
        return make_status(429, "TooManyRequests",
                           "watch limit reached (" + std::to_string(watch_hub_->options().max_streams) + " concurrent streams)");
    }

    std::string head = "HTTP/1.1 200 OK\r\nContent-Type: " + content_type +
                       "\r\nTransfer-Encoding: chunked\r\nCache-Control: no-cache\r\nConnection: close\r\n\r\n";
    if (!client_sock->send_all(head.data(), head.size())) {
        return make_status(500, "InternalError", "failed to start watch stream");
    }
    osal::Socket taken = std::move(*client_sock);
    HttpResponse resp;
    resp.socket_taken = true;
    resp.status_code = watch_hub_->add_watch(std::move(taken), std::move(spec), stream_grant()) ? 200 : 429;
    return resp;
}

// =============================================================================
// Generic store-backed resources: namespaces, configmaps, secrets, services,
// ingresses, networkpolicies, daemonsets, jobs
// =============================================================================
// Validate the full result of a patch, including changes to restartPolicy.
static std::string workload_error(models::JsonValue& doc, std::string_view kind, const models::JsonValue* old = nullptr) {
    if (kind == "StatefulSet") {
        models::StatefulSetPolicy policy;
        if (auto why = models::statefulset_policy(doc, policy, old); !why.empty()) return why;
        return pod_spec_error(doc, true, nullptr, nullptr, policy.claim);
    }
    if (kind == "CronJob") {
        if (auto why = models::prepare_cronjob(doc); !why.empty()) return why;
        const auto& tmpl = *doc.get("spec")->get("jobTemplate");
        if (auto why = pod_spec_error(tmpl, true); !why.empty()) return "spec.jobTemplate." + why;
        return {};
    }
    if (auto why = pod_spec_error(doc, true); !why.empty()) return why;
    if (kind == "Job") return models::prepare_job(doc, old);
    if (kind == "ReplicaSet") return models::validate_replica_set(doc, old);
    models::DaemonSetPolicy policy;
    return models::daemonset_policy(doc, policy, old);
}

// A Device's spec checked against the driver catalog (models/device.hpp),
// then defaulted: false with the field and the problem in `why`
static bool device_ok(models::JsonValue& doc, std::string& why) {
    models::DeviceSpec spec;
    if (!models::parse_device_spec(doc.get("spec"), spec, why)) return false;
    models::default_device(doc);
    return true;
}

// Service defaults kube-apiserver applies: type ClusterIP, sessionAffinity
// None, single-stack IPv4, and per port protocol TCP and targetPort = port.
// kube32 assigns no cluster IPs: clients reach pods through Ingress.
static void default_service(models::JsonValue& svc) {
    models::JsonValue* spec = svc.get_mut("spec");
    if (!spec || !spec->is_object()) return;
    if (spec->get_string("type", "").empty()) spec->set("type", jstr("ClusterIP"));
    if (spec->get_string("sessionAffinity", "").empty()) spec->set("sessionAffinity", jstr("None"));
    if (spec->get_string("internalTrafficPolicy", "").empty()) spec->set("internalTrafficPolicy", jstr("Cluster"));
    if (spec->get_string("ipFamilyPolicy", "").empty()) spec->set("ipFamilyPolicy", jstr("SingleStack"));
    if (!spec->get("ipFamilies")) {
        models::JsonValue fam(models::JsonType::Array);
        fam.mutable_items().push_back(jstr("IPv4"));
        spec->set("ipFamilies", std::move(fam));
    }
    if (models::JsonValue* ports = spec->get_mut("ports"); ports && ports->is_array()) {
        for (auto& p : ports->mutable_items()) {
            if (!p.is_object()) continue;
            if (p.get_string("protocol", "").empty()) p.set("protocol", jstr("TCP"));
            if (!p.get("targetPort") && p.get("port")) p.set("targetPort", *p.get("port"));
        }
    }
}

HttpResponse RouteHandler::handle_generic(const HttpRequest& req, const RouteMatch& match, const ResourceInfo& info, osal::Socket* client_sock) {
    if (match.category == RouteCategory::QuotaStatus && req.method != HttpMethod::Get && req.method != HttpMethod::Head)
        return make_status(405, "MethodNotAllowed", "The control plane owns ResourceQuota status");
    const bool finalize = match.category == RouteCategory::NamespaceFinalize;
    if (finalize && req.method != HttpMethod::Put)
        return make_status(405, "MethodNotAllowed", "Use PUT to release Namespace finalizers");
    const bool is_item = (match.category == RouteCategory::NamespaceItem ||
                          finalize ||
                          match.category == RouteCategory::LeaseItem ||
                          match.category == RouteCategory::ConfigMapItem ||
                          match.category == RouteCategory::ServiceAccountItem ||
                          match.category == RouteCategory::RoleItem ||
                          match.category == RouteCategory::RoleBindingItem ||
                          match.category == RouteCategory::QuotaItem ||
                          match.category == RouteCategory::QuotaStatus ||
                          match.category == RouteCategory::LimitRangeItem ||
                          match.category == RouteCategory::ClaimItem ||
                          match.category == RouteCategory::ClaimStatus ||
                          match.category == RouteCategory::SecretItem ||
                          match.category == RouteCategory::ReplicaSetItem ||
                          match.category == RouteCategory::ReplicaSetStatus ||
                          match.category == RouteCategory::ControllerRevisionItem ||
                          match.category == RouteCategory::DaemonSetItem ||
                          match.category == RouteCategory::DaemonSetStatus ||
                          match.category == RouteCategory::StatefulSetItem ||
                          match.category == RouteCategory::StatefulSetStatus ||
                          match.category == RouteCategory::JobItem ||
                          match.category == RouteCategory::JobStatus ||
                          match.category == RouteCategory::CronJobItem ||
                          match.category == RouteCategory::CronJobStatus ||
                          match.category == RouteCategory::ServiceItem ||
                          match.category == RouteCategory::IngressItem ||
                          match.category == RouteCategory::NetworkPolicyItem ||
                          match.category == RouteCategory::PodDisruptionBudgetItem ||
                          match.category == RouteCategory::AutoscalerItem || match.category == RouteCategory::AutoscalerStatus ||
                          match.category == RouteCategory::PodDisruptionBudgetStatus ||
                          match.category == RouteCategory::FirmwareRolloutItem ||
                          match.category == RouteCategory::DeviceItem ||
                          match.category == RouteCategory::DeviceStatus ||
                          match.category == RouteCategory::CheckpointItem ||
                          match.category == RouteCategory::CheckpointStatus);
    std::string ns(match.namespace_name);
    std::string root = info.root;
    std::string prefix = root;
    if (info.namespaced && !ns.empty()) prefix += ns + "/";
    const std::string plural = info.plural;

    if (!is_item) {
        if (req.method == HttpMethod::Get || req.method == HttpMethod::Head) {
            std::vector<storage::StoredValue> jsons;
            HttpResponse sel_err;
            ListMetadata rv;
            if (!select_list(req, prefix, jsons, rv, sel_err)) return sel_err;
            return list_response(req, info, jsons, rv, client_sock);
        }
        if (req.method == HttpMethod::Post) {
            if (info.namespaced && ns.empty()) {
                return make_status(405, "MethodNotAllowed", "POST not allowed on cluster-wide " + plural + " listing");
            }
            if (req.body.empty()) return make_status(400, "BadRequest", "Failed to parse request body: empty body");
            models::JsonValue doc;
            std::string err;
            if (!models::parse_json(req.body, doc, err) || !doc.is_object()) {
                return make_status(400, "BadRequest", "Failed to parse request body: " + err);
            }
            if (int code = prepare_create(doc, err)) return patch_failure(code, err);
            const models::JsonValue* meta = doc.get("metadata");
            std::string name = meta ? meta->get_string("name", "") : "";
            if (name.empty()) return make_status(400, "BadRequest", std::string(info.kind) + " is invalid: metadata.name is required");
            if (match.category == RouteCategory::NamespacesCollection && !models::valid_namespace_name(name))
                return make_status(422, "Invalid", "Invalid Namespace name");
            if (!valid_resource_segment(name) || !matches_path(*meta, name, ns))
                return make_status(422, "Invalid", "Invalid " + std::string(info.kind) + " name or namespace");
            if (auto why = models::validate_finalizers(meta->get("finalizers")); !why.empty())
                return make_status(422, "Invalid", why);
            if (match.category == RouteCategory::LeasesNsCollection && models::has_finalizers(meta))
                return make_status(422, "Invalid", "ephemeral Leases do not support finalizers");
            if (match.category == RouteCategory::ReplicaSetsNsCollection && models::managed_replica_set(doc))
                return protected_revision();
            if (match.category == RouteCategory::NamespacesCollection || match.category == RouteCategory::ClaimsCollection ||
                match.category == RouteCategory::ReplicaSetsNsCollection ||
                match.category == RouteCategory::PodDisruptionBudgetsCollection ||
                match.category == RouteCategory::AutoscalersCollection ||
                match.category == RouteCategory::FirmwareRolloutsCollection ||
                match.category == RouteCategory::JobsNsCollection || match.category == RouteCategory::CronJobsNsCollection ||
                match.category == RouteCategory::DaemonSetsNsCollection || match.category == RouteCategory::StatefulSetsNsCollection) {
                if (match.category == RouteCategory::FirmwareRolloutsCollection) {
                    if (auto why = models::validate_firmware_rollout(doc); !why.empty()) return make_status(422, "Invalid", why);
                    std::string active;
                    if (!active_firmware_rollout(store_, active)) return make_status(500, "InternalError", "Cannot read FirmwareRollouts");
                    if (!active.empty() && active != name)
                        return make_status(409, "Conflict", "FirmwareRollout " + active + " is already in progress");
                } else if (match.category == RouteCategory::AutoscalersCollection) {
                    models::default_autoscaler(doc);
                    models::AutoscalerPolicy policy;
                    if (auto why = models::autoscaler_policy(doc, policy); !why.empty()) return make_status(422, "Invalid", why);
                } else if (match.category == RouteCategory::PodDisruptionBudgetsCollection) {
                    models::DisruptionBudget budget;
                    if (auto why = budget.parse(doc); !why.empty()) return make_status(422, "Invalid", why);
                }
                doc.remove("status");
            }
            doc.set("kind", jstr(info.kind));
            doc.set("apiVersion", jstr(info.api_version));
            auto* m = doc.get_mut("metadata");
            for (const char* field : {"uid", "generation", "resourceVersion", "creationTimestamp", "deletionTimestamp", "deletionGracePeriodSeconds"})
                m->remove(field);
            std::string key = prefix + name;
            std::string existing;
            if (store_.get(key, existing).ok()) {
                return make_status(409, "AlreadyExists", plural + " \"" + name + "\" already exists", name, plural);
            }
            stamp_new_object(doc, ns, info);
            if (match.category == RouteCategory::ServiceAccountsCollection || match.category == RouteCategory::RolesCollection ||
                match.category == RouteCategory::RoleBindingsCollection) {
                if (auto why = models::validate_access_object(doc); !why.empty()) return make_status(422, "Invalid", why);
            }
            if (match.category == RouteCategory::QuotasCollection) {
                auto status = controller::prepare_quota(store_, doc, true);
                if (!status.ok()) return store_failure(status, plural, name);
            }
            if (match.category == RouteCategory::LimitRangesCollection) {
                auto status = controller::prepare_limit_range(doc);
                if (!status.ok()) return store_failure(status, plural, name);
            }
            if (match.category == RouteCategory::LeasesNsCollection) fill_renew_time(doc);
            if (match.category == RouteCategory::ClaimsCollection) {
                if (auto why = models::admit_claim(doc); !why.empty()) return make_status(422, "Invalid", why);
            }
            if (match.category == RouteCategory::ServicesNsCollection) default_service(doc);
            if (match.category == RouteCategory::DaemonSetsNsCollection) models::default_daemonset(doc);
            if (match.category == RouteCategory::StatefulSetsNsCollection) models::default_statefulset(doc);
            if (match.category == RouteCategory::ReplicaSetsNsCollection) models::default_replica_set(doc);
            if (match.category == RouteCategory::DaemonSetsNsCollection || match.category == RouteCategory::JobsNsCollection ||
                match.category == RouteCategory::ReplicaSetsNsCollection ||
                match.category == RouteCategory::CronJobsNsCollection || match.category == RouteCategory::StatefulSetsNsCollection) {
                if (auto why = workload_error(doc, info.kind); !why.empty())
                    return make_status(422, "Invalid", why);
            }
            if (match.category == RouteCategory::DevicesCollection) {
                std::string why;
                if (!device_ok(doc, why)) return make_status(422, "Invalid", "Device.kube32.io \"" + name + "\" is invalid: " + why);
                doc.remove("status");   // the Device controller's
            }
            if (match.category == RouteCategory::CheckpointsCollection) {
                const models::JsonValue* spec = doc.get("spec");
                const std::string action = spec ? spec->get_string("action", "Save") : "";
                const models::JsonValue* target = spec ? spec->get("target") : nullptr;
                const bool into = target && !target->get_string("podName", "").empty();
                if (!spec || spec->get_string("podName", "").empty() || (action != "Save" && action != "Move" && action != "Copy") ||
                    (action == "Copy") != into) {
                    return make_status(422, "Invalid", "Checkpoint.kube32.io \"" + name +
                                                           "\" is invalid: spec.podName is required, spec.action is Save, Move or Copy, "
                                                           "and spec.target.podName names the pod a Copy restores into");
                }
                doc.remove("status");   // written through checkpoints/status and the data upload
            }
            if (match.category == RouteCategory::NetworkPoliciesCollection) {
                std::string why;
                if (!net::validate_network_policy(doc, why)) {
                    return make_status(422, "Invalid", "NetworkPolicy.networking.k8s.io \"" + name + "\" is invalid: " + why);
                }
                net::default_network_policy(doc);
            }
            if (match.category == RouteCategory::NamespacesCollection) {
                if (auto why = controller::prepare_namespace(doc); !why.empty())
                    return make_status(422, "Invalid", why, name, plural);
            }
            std::string json = doc.to_string();
            uint64_t written = 0;
            const bool persist = match.category != RouteCategory::LeasesNsCollection;
            storage::Status ps = store_.put_extended(key, json, false, persist, 0, &written);
            if (!ps.ok()) return store_failure(ps, plural, name);
            HttpResponse resp;
            resp.status_code = 201;
            resp.content_type = "application/json";
            resp.body = dry_run() ? std::move(json) : storage::inject_resource_version(json, written);
            return resp;
        }
        return make_status(405, "MethodNotAllowed", std::string(http_method_str(req.method)) + " not allowed on collection endpoint " + req.path);
    }

    std::string name(match.resource_name);
    if (!valid_resource_segment(name) || (info.namespaced && ns.empty()))
        return make_status(422, "Invalid", "Invalid " + std::string(info.kind) + " name or namespace");
    std::string key = prefix + name;
    if (req.method == HttpMethod::Get || req.method == HttpMethod::Head) {
        std::string existing;
        auto lookup = store_.get(key, existing);
        if (lookup.code == storage::StatusCode::NotFound)
            return make_status(404, "NotFound", plural + " \"" + name + "\" not found", name, plural);
        if (!lookup.ok()) return store_failure(lookup, plural, name);
        if (req.as_table && TableSerializer::has_generic_table(info.kind)) {
            // kubectl get <kind> <name> prints the same columns as a list
            return list_response(req, info, existing, store_.current_version());
        }
        HttpResponse resp;
        resp.status_code = 200;
        resp.content_type = "application/json";
        resp.body = (req.method == HttpMethod::Head) ? "" : existing;
        return resp;
    }
    if (req.method == HttpMethod::Delete) {
        if (match.category == RouteCategory::DeviceStatus || match.category == RouteCategory::CheckpointStatus)
            return make_status(405, "MethodNotAllowed", "DELETE not allowed on " + req.path);
        return delete_object(store_, req, key, plural, name);
    }
    if (req.method != HttpMethod::Put && req.method != HttpMethod::Patch)
        return make_status(405, "MethodNotAllowed", std::string(http_method_str(req.method)) + " not allowed on " + req.path);
    if (req.body.empty()) return make_status(400, "BadRequest", "Failed to parse request body: empty body");
    models::JsonValue in;
    std::string err;
    const bool json_patch = req.method == HttpMethod::Patch && models::is_json_patch(req.content_type);
    if (!models::parse_json(req.body, in, err) || !(in.is_object() || json_patch)) {
        return make_status(400, "BadRequest", "Failed to parse request body: " + err);
    }
    ObjectWrite write;
    for (;;) {
        models::JsonValue old_doc, target;
        HttpResponse failure;
        const bool lease = match.category == RouteCategory::LeaseItem;
        const bool exists = write.read(store_, key, plural, name, old_doc, failure);
        // A kubelet renews its Lease with PUT, including its first write
        // after boot. Never turn an update of an observed Lease into a create.
        if (!exists && !(lease && req.method == HttpMethod::Put && failure.status_code == 404 && write.first_attempt()))
            return failure;
        if (match.category == RouteCategory::ReplicaSetItem && models::managed_replica_set(old_doc))
            return protected_revision();
        if (req.method == HttpMethod::Patch) {
            target = old_doc;
            if (int code = patch_resource(req, target, in, write.version, err)) return patch_failure(code, err);
        } else {
            target = in;
        }
        if (match.category == RouteCategory::DaemonSetItem) models::default_daemonset(target);
        if (match.category == RouteCategory::StatefulSetItem) models::default_statefulset(target);
        if (match.category == RouteCategory::ReplicaSetItem) models::default_replica_set(target);
        if (match.category == RouteCategory::AutoscalerItem) models::default_autoscaler(target);
        carry_server_fields(old_doc, target, req.method != HttpMethod::Patch);
        auto* meta = target.get_mut("metadata");
        if (!meta || !identity_matches(meta, write.uid, write.version))
            return store_failure(storage::Status::VersionConflict(), plural, name);
        if (!matches_path(*meta, name, ns))
            return make_status(422, "Invalid", std::string(info.kind) + " name and namespace are immutable");
        restore_identity(old_doc, *meta, name, ns);
        if (match.category == RouteCategory::NamespaceItem || finalize) {
            stamp_namespace_name(*meta, name);
            if (auto why = controller::update_namespace(old_doc, target, finalize); !why.empty())
                return make_status(422, "Invalid", why, name, plural);
        }
        if (match.category == RouteCategory::QuotaItem) {
            auto status = controller::prepare_quota(store_, target, false);
            if (!status.ok()) return store_failure(status, plural, name);
        }
        if (match.category == RouteCategory::LimitRangeItem) {
            auto status = controller::prepare_limit_range(target);
            if (!status.ok()) return store_failure(status, plural, name);
        }
        if (match.category == RouteCategory::ServiceItem) default_service(target);
        // The status subresource writes status alone, the object everything
        // but status
        if (match.category == RouteCategory::DeviceStatus || match.category == RouteCategory::CheckpointStatus) {
            models::JsonValue only = old_doc;
            if (const models::JsonValue* st = target.get("status")) only.set("status", *st); else only.remove("status");
            target = std::move(only);
        } else if (match.category == RouteCategory::CheckpointItem) {
            if (const models::JsonValue* st = old_doc.get("status")) target.set("status", *st); else target.remove("status");
        } else if (match.category == RouteCategory::DeviceItem) {
            if (const models::JsonValue* st = old_doc.get("status")) target.set("status", *st); else target.remove("status");
            std::string why;
            if (!device_ok(target, why)) return make_status(422, "Invalid", "Device.kube32.io \"" + name + "\" is invalid: " + why);
        }
        if (match.category == RouteCategory::NetworkPolicyItem) {
            std::string why;
            if (!net::validate_network_policy(target, why)) {
                return make_status(422, "Invalid", "NetworkPolicy.networking.k8s.io \"" + name + "\" is invalid: " + why);
            }
            net::default_network_policy(target);
        }
        if (match.category == RouteCategory::ClaimItem || match.category == RouteCategory::PodDisruptionBudgetItem ||
            match.category == RouteCategory::AutoscalerItem ||
            match.category == RouteCategory::FirmwareRolloutItem ||
            match.category == RouteCategory::ReplicaSetItem ||
            match.category == RouteCategory::JobItem || match.category == RouteCategory::DaemonSetItem ||
            match.category == RouteCategory::CronJobItem || match.category == RouteCategory::StatefulSetItem) {
            if (match.category == RouteCategory::FirmwareRolloutItem) {
                if (auto why = models::validate_firmware_rollout(target, &old_doc); !why.empty()) return make_status(422, "Invalid", why);
            } else if (match.category == RouteCategory::AutoscalerItem) {
                models::AutoscalerPolicy policy;
                if (auto why = models::autoscaler_policy(target, policy); !why.empty()) return make_status(422, "Invalid", why);
            } else if (match.category == RouteCategory::PodDisruptionBudgetItem) {
                models::DisruptionBudget budget;
                if (auto why = budget.parse(target); !why.empty()) return make_status(422, "Invalid", why);
            }
            if (const auto* st = old_doc.get("status")) target.set("status", *st);
            else target.remove("status");
        }
        if (match.category == RouteCategory::ClaimItem) {
            if (auto why = models::admit_claim(target, &old_doc); !why.empty()) return make_status(422, "Invalid", why);
        }
        if (match.category == RouteCategory::DaemonSetItem || match.category == RouteCategory::JobItem ||
            match.category == RouteCategory::ReplicaSetItem ||
            match.category == RouteCategory::CronJobItem || match.category == RouteCategory::StatefulSetItem) {
            if (auto why = workload_error(target, info.kind, &old_doc); !why.empty())
                return make_status(422, "Invalid", why);
        }
        target.set("kind", jstr(info.kind));
        target.set("apiVersion", jstr(info.api_version));
        if (match.category == RouteCategory::ServiceAccountItem || match.category == RouteCategory::RoleItem ||
            match.category == RouteCategory::RoleBindingItem) {
            if (auto why = models::validate_access_object(target, &old_doc); !why.empty()) return make_status(422, "Invalid", why);
        }
        if (lease) {
            if (!exists) stamp_new_object(target, ns, info);
            fill_renew_time(target);
        }
        if (int code = track_update(req, old_doc, target, err)) return patch_failure(code, err);
        std::string updated = target.to_string();
        if (applying() && models::json_equal(old_doc, target)) return unchanged_apply(updated, write.version);
        uint64_t written = 0;
        if (lease && models::has_finalizers(target.get("metadata")))
            return make_status(422, "Invalid", "ephemeral Leases do not support finalizers");
        const models::FinalizerGuard guard(old_doc.get("metadata"));
        auto ps = lease ? store_.put_extended(key, updated, exists, false, write.version, &written) :
            save_or_finalize(store_, key, target, guard, updated, write.version, &written,
                             match.category != RouteCategory::NamespaceItem && !finalize);
        if (write.retry(ps)) continue;
        if (!ps.ok()) return store_failure(ps, plural, name);
        HttpResponse resp;
        resp.status_code = 200;
        resp.content_type = "application/json";
        resp.body = storage::inject_resource_version(updated, dry_run() ? write.version : written);
        return resp;
    }
}

// =============================================================================
// Events: core/v1 storage with an events.k8s.io/v1 projection
// =============================================================================
// events.k8s.io/v1 -> core/v1, field for field (see EventRecorder::to_events_v1
// for the way back).
static std::string events_v1_to_core(const models::JsonValue& in) {
    models::JsonValue out(models::JsonType::Object);
    out.set("kind", jstr("Event"));
    out.set("apiVersion", jstr("v1"));
    if (const auto* m = in.get("metadata")) out.set("metadata", *m);
    if (const auto* r = in.get("regarding")) out.set("involvedObject", *r);
    if (const auto* r = in.get("related")) out.set("related", *r);
    out.set("reason", jstr(in.get_string("reason", "")));
    out.set("message", jstr(in.get_string("note", "")));
    out.set("type", jstr(in.get_string("type", "Normal")));
    if (!in.get_string("action", "").empty()) out.set("action", jstr(in.get_string("action", "")));
    out.set("reportingComponent", jstr(in.get_string("reportingController", "")));
    out.set("reportingInstance", jstr(in.get_string("reportingInstance", "")));
    const std::string event_time = in.get_string("eventTime", "");
    if (!event_time.empty()) out.set("eventTime", jstr(event_time));
    std::string first = in.get_string("deprecatedFirstTimestamp", event_time);
    std::string last = in.get_string("deprecatedLastTimestamp", "");
    int64_t count = in.get_int("deprecatedCount", 0);
    if (const auto* series = in.get("series"); series && series->is_object()) {
        out.set("series", *series);
        if (count == 0) count = series->get_int("count", 0);
        if (last.empty()) last = series->get_string("lastObservedTime", "");
    }
    if (!first.empty()) out.set("firstTimestamp", jstr(first));
    if (last.empty()) last = first;
    if (!last.empty()) out.set("lastTimestamp", jstr(last));
    if (count > 0) out.set("count", jnum(static_cast<double>(count)));
    if (const auto* src = in.get("deprecatedSource")) {
        out.set("source", *src);
    } else if (!in.get_string("reportingController", "").empty()) {
        models::JsonValue src_obj(models::JsonType::Object);
        src_obj.set("component", jstr(in.get_string("reportingController", "")));
        out.set("source", std::move(src_obj));
    }
    return out.to_string();
}

HttpResponse RouteHandler::handle_events(const HttpRequest& req, const RouteMatch& match, osal::Socket* client_sock) {
    ResourceInfo info;
    resource_info(RouteCategory::EventsCollection, info);
    const bool projection = (match.api_group == "events.k8s.io");
    ResourceInfo out_info = info;
    if (projection) out_info.api_version = "events.k8s.io/v1";
    std::string ns(match.namespace_name);
    std::string prefix = std::string(info.root) + (ns.empty() ? "" : ns + "/");

    if (match.category == RouteCategory::EventsCollection) {
        if (req.method == HttpMethod::Get || req.method == HttpMethod::Head) {
            std::vector<storage::StoredValue> jsons;
            HttpResponse sel_err;
            ListMetadata rv;
            if (!select_list(req, prefix, jsons, rv, sel_err)) return sel_err;
            // Table cells read core fields. Only plain lists need projection.
            if (projection && !req.as_table) {
                for (auto& j : jsons) j = std::make_shared<const std::string>(EventRecorder::to_events_v1(*j));
            }
            return list_response(req, out_info, jsons, rv, client_sock);
        }
        if (req.method == HttpMethod::Post) {
            if (req.body.empty()) return make_status(400, "BadRequest", "Failed to parse request body: empty body");
            std::string core = req.body;
            if (projection) {
                models::JsonValue in;
                std::string perr;
                if (!models::parse_json(req.body, in, perr) || !in.is_object()) {
                    return make_status(400, "BadRequest", "Failed to parse request body: " + perr);
                }
                core = events_v1_to_core(in);
            }
            if (ns.empty()) return make_status(405, "MethodNotAllowed", "An Event requires a namespace");
            std::string stored;
            auto result = events_.admit_in_namespace(ns, core, stored);
            if (result.code == storage::StatusCode::InvalidArgument)
                return make_status(400, "BadRequest", "Event is invalid: " + result.message);
            if (!result.ok()) return store_failure(result, "events", ns);
            HttpResponse resp;
            resp.status_code = 201;
            resp.content_type = "application/json";
            resp.body = projection ? EventRecorder::to_events_v1(stored) : stored;
            return resp;
        }
        return make_status(405, "MethodNotAllowed", std::string(http_method_str(req.method)) + " not allowed on collection endpoint " + req.path);
    }

    const std::string name(match.resource_name);
    if (ns.empty() || !valid_resource_segment(name))
        return make_status(422, "Invalid", "Invalid Event name or namespace");
    const std::string key = prefix + name;
    if (req.method == HttpMethod::Delete) return delete_object(store_, req, key, "events", name);
    if (req.method == HttpMethod::Get || req.method == HttpMethod::Head) {
        std::string existing;
        auto lookup = store_.get(key, existing);
        if (!lookup.ok()) return store_failure(lookup, "events", name);
        HttpResponse resp;
        resp.status_code = 200;
        resp.content_type = "application/json";
        resp.body = (req.method == HttpMethod::Head) ? "" : (projection ? EventRecorder::to_events_v1(existing) : existing);
        return resp;
    }
    if (req.method == HttpMethod::Patch || req.method == HttpMethod::Put) {
        models::JsonValue in;
        std::string err;
        const bool json_patch = req.method == HttpMethod::Patch && models::is_json_patch(req.content_type);
        if (req.body.empty() || !models::parse_json(req.body, in, err) || !(in.is_object() || json_patch))
            return make_status(400, "BadRequest", "Failed to parse request body: " + err);
        ObjectWrite write;
        for (;;) {
            models::JsonValue old, target;
            HttpResponse failure;
            if (!write.read(store_, key, "events", name, old, failure)) return failure;
            // All patch formats operate on the same API version as GET.
            // Converting a partial patch would default away omitted fields.
            if (req.method == HttpMethod::Patch) {
                if (projection) {
                    if (!models::parse_json(EventRecorder::to_events_v1(old.to_string()), target, err))
                        return make_status(500, "InternalError", "Cannot project stored Event");
                } else target = old;
                if (int code = models::apply_patch(target, in, req.content_type, &err)) return patch_failure(code, err);
            } else target = in;
            if (projection && !models::parse_json(events_v1_to_core(target), target, err))
                return make_status(400, "BadRequest", "Cannot convert Event");
            carry_server_fields(old, target, false);
            auto* meta = target.get_mut("metadata");
            if (!meta || !identity_matches(meta, write.uid, write.version))
                return store_failure(storage::Status::VersionConflict(), "events", name);
            const auto* involved = target.get("involvedObject");
            if (!matches_path(*meta, name, ns) || !involved || involved->get_string("name").empty() ||
                (!involved->get_string("namespace").empty() && involved->get_string("namespace") != ns))
                return make_status(422, "Invalid", "Invalid Event name, namespace or involvedObject");
            restore_identity(old, *meta, name, ns);
            if (models::has_finalizers(meta))
                return make_status(422, "Invalid", "ephemeral Events do not support finalizers");
            target.set("kind", jstr("Event"));
            target.set("apiVersion", jstr("v1"));
            std::string updated = target.to_string();
            uint64_t written = 0;
            auto ps = store_.put_extended(key, updated, true, false, write.version, &written);
            if (write.retry(ps)) continue;
            if (!ps.ok()) return store_failure(ps, "events", name);
            updated = storage::inject_resource_version(updated, dry_run() ? write.version : written);
            HttpResponse resp;
            resp.status_code = 200;
            resp.content_type = "application/json";
            resp.body = projection ? EventRecorder::to_events_v1(updated) : std::move(updated);
            return resp;
        }
    }
    return make_status(405, "MethodNotAllowed", std::string(http_method_str(req.method)) + " not allowed on " + req.path);
}

// =============================================================================
// Pod logs: served from the API server's mirror ring; kubelets ship into it
// =============================================================================
static bool log_count(std::string_view query, std::string_view key, uint64_t minimum, uint64_t& value) {
    std::string raw;
    if (!query_param(query, key, raw)) return true;
    if (raw.empty()) return false;
    uint64_t n = 0;
    for (const char c : raw) {
        if (c < '0' || c > '9' || n > (static_cast<uint64_t>(INT64_MAX) - (c - '0')) / 10) return false;
        n = n * 10 + (c - '0');
    }
    value = n;
    return n >= minimum;
}

HttpResponse RouteHandler::handle_pod_log(const HttpRequest& req, const RouteMatch& match, osal::Socket* client_sock) {
    std::string ns = match.namespace_name.empty() ? "default" : std::string(match.namespace_name);
    std::string name(match.resource_name);
    std::string pod_key = ns + "/" + name;
    std::string pod_json;
    if (!store_.get("/registry/pods/" + ns + "/" + name, pod_json).ok()) {
        return make_status(404, "NotFound", "pods \"" + name + "\" not found", name, "pods");
    }
    runtime::PodLogStore& logs = runtime::PodLogStore::apiserver();
    std::string pod_uid, container_name, phase;
    {
        models::JsonValue pod;
        std::string why;
        if (!models::parse_json(pod_json, pod, why)) return make_status(500, "InternalError", "Cannot parse stored Pod");
        if (worker() && !worker()->assigned(pod)) return worker_denied();
        if (const auto* meta = pod.get("metadata")) pod_uid = meta->get_string("uid");
        if (const auto* st = pod.get("status")) phase = st->get_string("phase");
        const auto* spec = pod.get("spec");
        const auto* cs = spec ? spec->get("containers") : nullptr;
        if (cs && cs->is_array() && !cs->items().empty()) container_name = cs->items()[0].get_string("name");
        std::string requested;
        if (req.method != HttpMethod::Post && query_param(req.query_string, "container", requested) && !requested.empty()) {
            if (!cs || !cs->is_array() || std::none_of(cs->items().begin(), cs->items().end(),
                                                       [&](const auto& c) { return c.get_string("name") == requested; }))
                return make_status(400, "BadRequest", "container " + requested + " is not valid for pod " + name);
            container_name = std::move(requested);
        }
    }
    if (req.method == HttpMethod::Post) {
        // One JSON record per line. The first record carries the Pod UID
        // for the whole batch. Legacy workers omit it.
        size_t accepted = 0, seen = 0;
        std::string_view body = req.body;
        while (!body.empty()) {
            size_t nl = body.find('\n');
            std::string_view line = (nl == std::string_view::npos) ? body : body.substr(0, nl);
            body = (nl == std::string_view::npos) ? std::string_view() : body.substr(nl + 1);
            if (line.empty()) continue;
            models::JsonValue rec;
            std::string err;
            if (!models::parse_json(line, rec, err) || !rec.is_object()) continue;
            if (!seen && (worker() || rec.get("uid")) && rec.get_string("uid") != pod_uid)
                return make_status(409, "Conflict", "Log batch belongs to another Pod UID", name, "pods");
            ++seen;
            runtime::PodLogRecord r;
            r.seq = static_cast<uint64_t>(rec.get_int("seq", 0));
            r.unix_ms = static_cast<uint64_t>(rec.get_int("t", 0));
            r.uptime_ms = static_cast<uint64_t>(rec.get_int("u", 0));
            r.text = rec.get_string("m", "");
            if (logs.accept_shipped(pod_key, static_cast<uint64_t>(rec.get_int("epoch", 0)), r,
                                    static_cast<uint32_t>(rec.get_int("r", 0)), pod_uid, container_name)) ++accepted;
        }
        HttpResponse resp;
        resp.status_code = 200;
        resp.content_type = "application/json";
        resp.body = "{\"received\":" + std::to_string(seen) + ",\"accepted\":" + std::to_string(accepted) + "}";
        return resp;
    }
    if (req.method != HttpMethod::Get && req.method != HttpMethod::Head) {
        return make_status(405, "MethodNotAllowed", std::string(http_method_str(req.method)) + " not allowed on " + req.path);
    }

    const bool follow = query_flag(req.query_string, "follow");
    const bool previous = query_flag(req.query_string, "previous");
    LogFollowSpec spec;
    spec.pod_key = pod_key;
    spec.cursor.pod_uid = std::move(pod_uid);
    spec.timestamps = query_flag(req.query_string, "timestamps");
    uint64_t tail = SIZE_MAX, since_s = 0;
    if (!log_count(req.query_string, "tailLines", 0, tail))
        return make_status(400, "BadRequest", "tailLines must be a non-negative integer");
    if (!log_count(req.query_string, "sinceSeconds", 1, since_s))
        return make_status(400, "BadRequest", "sinceSeconds must be a positive integer");
    if (!log_count(req.query_string, "limitBytes", 1, spec.remaining_bytes))
        return make_status(400, "BadRequest", "limitBytes must be a positive integer");
    std::string since;
    if (query_param(req.query_string, "sinceTime", since)) {
        if (since_s) return make_status(400, "BadRequest", "only one of sinceTime and sinceSeconds may be set");
        if (!models::parse_rfc3339(since, spec.since_ms))
            return make_status(400, "BadRequest", "sinceTime must be an RFC 3339 timestamp");
        spec.absolute_time = true;
    } else if (since_s) {
        const auto now = osal::System::get_unix_time_ms();
        if (since_s <= now / 1000) spec.since_ms = now - since_s * 1000;
    }

    std::vector<runtime::PodLogRecord> recs;
    const size_t count = tail > SIZE_MAX ? SIZE_MAX : static_cast<size_t>(tail);
    const auto ring = logs.snapshot(pod_key, spec.cursor, previous ? 0 : count, recs);
    if (previous) {
        // A previous container has ended, so its stream never follows.
        if (ring == runtime::LogRead::Ended ||
            (!logs.read_persisted(pod_key, container_name, true, count ? count : 1, recs, spec.cursor.pod_uid) &&
             !logs.tail_previous(pod_key, count ? count : 1, recs, spec.cursor.pod_uid))) {
            return make_status(400, "BadRequest", "previous terminated container \"" + (container_name.empty() ? name : container_name) +
                               "\" in pod \"" + name + "\" not found");
        }
    } else if (ring != runtime::LogRead::Current) {
        // A file can supply the initial output after a reboot. Its local
        // line numbers are unrelated to the live ring's sequence.
        const bool on_disk = ring == runtime::LogRead::Missing && count &&
                             logs.read_persisted(pod_key, container_name, false, count, recs, spec.cursor.pod_uid);
        if (!on_disk && (phase == "Pending" || phase.empty())) {
            return make_status(400, "BadRequest", "container \"" + (container_name.empty() ? name : container_name) + "\" in pod \"" +
                               name + "\" is waiting to start: ContainerCreating");
        }
    }
    std::string body;
    if (count) {
        for (const auto& r : recs) if (!spec.append(r, body)) break;
    }

    if (!follow || previous || !spec.remaining_bytes || req.method == HttpMethod::Head) {
        HttpResponse resp;
        resp.status_code = 200;
        resp.content_type = "text/plain";
        resp.body = (req.method == HttpMethod::Head) ? "" : body;
        return resp;
    }

    if (!watch_hub_) return make_status(501, "NotImplemented", "log follow is not enabled on this API server");
    if (!client_sock || !client_sock->is_valid()) return make_status(400, "BadRequest", "follow requires a streaming connection");
    if (!watch_hub_->has_capacity()) {
        return make_status(429, "TooManyRequests",
                           "stream limit reached (" + std::to_string(watch_hub_->options().max_streams) + " concurrent streams)");
    }
    std::string head = "HTTP/1.1 200 OK\r\nContent-Type: text/plain\r\nTransfer-Encoding: chunked\r\n"
                       "Cache-Control: no-cache\r\nConnection: close\r\n\r\n";
    if (!client_sock->send_all(head.data(), head.size())) return make_status(500, "InternalError", "failed to start log stream");
    if (!body.empty()) {
        char hex[16];
        int n = snprintf(hex, sizeof(hex), "%zx\r\n", body.size());
        std::string chunk(hex, static_cast<size_t>(n));
        chunk += body;
        chunk += "\r\n";
        client_sock->send_all(chunk.data(), chunk.size());
    }
    uint64_t to = 0;
    if (query_uint(req.query_string, "timeoutSeconds", to)) spec.timeout_s = static_cast<uint32_t>(to);
    osal::Socket taken = std::move(*client_sock);
    HttpResponse resp;
    resp.socket_taken = true;
    resp.status_code = watch_hub_->add_log_follow(std::move(taken), std::move(spec), stream_grant()) ? 200 : 429;
    return resp;
}

// =============================================================================
// Endpoints (core/v1) and EndpointSlices (discovery.k8s.io/v1), computed from
// Services and their pods on every read: always current, nothing stored.
// =============================================================================
namespace {

using models::EndpointPod;

struct ResolvedPort {
    std::string name;
    int64_t port{0};
    std::string protocol;
    bool operator<(const ResolvedPort& o) const {
        return name != o.name ? name < o.name : (port != o.port ? port < o.port : protocol < o.protocol);
    }
};

models::JsonValue jobject() { return models::JsonValue(models::JsonType::Object); }
models::JsonValue jarray() { return models::JsonValue(models::JsonType::Array); }
models::JsonValue jboolean(bool v) { return models::jbool(v); }

models::JsonValue target_ref(const EndpointPod* p) {
    models::JsonValue ref = jobject();
    ref.set("kind", jstr("Pod"));
    ref.set("namespace", jstr(p->ns));
    ref.set("name", jstr(p->name));
    if (!p->uid.empty()) ref.set("uid", jstr(p->uid));
    return ref;
}

// One Endpoints object, or the EndpointSlices, of a Service. A port a pod
// serves (its targetPort, by number or containerPort name) is reached at its
// node's pod port when the node reports one. Pods whose ports come out
// differently land in separate subsets/slices. The Endpoints of a Service
// that selects the driver pods of OnDemand Devices name them
// (models::kAnnotationOnDemandDevices), whether their drivers run or not.
void build_service_endpoints(const models::ServiceInfo& svc, bool slices, const std::string& rv, std::vector<std::string>& out,
                             const std::vector<models::OnDemandDriver>& drivers) {
    if (svc.selector.empty()) return;
    const auto& ns = svc.ns;
    const auto& name = svc.name;
    std::map<std::vector<ResolvedPort>, std::vector<const EndpointPod*>> groups;
    for (const auto* pod : svc.pods) {
        std::vector<ResolvedPort> ports;
        for (const auto& p : svc.ports) {
            const auto target = p.target(*pod);
            if (target) ports.push_back({p.name, pod->node_port ? pod->node_port : target, p.protocol});
        }
        if (ports.empty() && !svc.ports.empty()) continue;
        std::sort(ports.begin(), ports.end());
        groups[ports].push_back(pod);
    }
    const auto& labels = svc.labels;
    auto base_meta = [&](const std::string& object_name) {
        models::JsonValue m = jobject();
        m.set("name", jstr(object_name));
        m.set("namespace", jstr(ns));
        m.set("resourceVersion", jstr(rv));
        if (!svc.created.empty()) m.set("creationTimestamp", jstr(svc.created));
        return m;
    };
    auto ports_json = [](const std::vector<ResolvedPort>& ports) {
        models::JsonValue arr = jarray();
        for (const auto& p : ports) {
            models::JsonValue o = jobject();
            if (!p.name.empty()) o.set("name", jstr(p.name));
            o.set("port", jnum(static_cast<double>(p.port)));
            o.set("protocol", jstr(p.protocol));
            arr.mutable_items().push_back(std::move(o));
        }
        return arr;
    };

    if (!slices) {
        models::JsonValue ep = jobject();
        ep.set("kind", jstr("Endpoints"));
        ep.set("apiVersion", jstr("v1"));
        models::JsonValue m = base_meta(name);
        if (!labels.members().empty()) m.set("labels", labels);
        if (!drivers.empty()) {
            std::vector<models::OnDemandDevice> on_demand;
            models::select_on_demand(drivers, ns, svc.selector, on_demand);
            if (!on_demand.empty()) {
                models::JsonValue ann = jobject();
                ann.set(models::kAnnotationOnDemandDevices, jstr(models::on_demand_annotation(on_demand)));
                m.set("annotations", std::move(ann));
            }
        }
        ep.set("metadata", std::move(m));
        models::JsonValue subsets = jarray();
        for (const auto& g : groups) {
            models::JsonValue ready = jarray(), not_ready = jarray();
            for (const EndpointPod* p : g.second) {
                if (p->terminating) continue;
                models::JsonValue a = jobject();
                a.set("ip", jstr(p->ip));
                if (svc.publishes_hostname(*p)) a.set("hostname", jstr(p->hostname));
                if (!p->node.empty()) a.set("nodeName", jstr(p->node));
                a.set("targetRef", target_ref(p));
                (p->ready ? ready : not_ready).mutable_items().push_back(std::move(a));
            }
            if (ready.items().empty() && not_ready.items().empty()) continue;
            models::JsonValue sub = jobject();
            if (!ready.items().empty()) sub.set("addresses", std::move(ready));
            if (!not_ready.items().empty()) sub.set("notReadyAddresses", std::move(not_ready));
            sub.set("ports", ports_json(g.first));
            subsets.mutable_items().push_back(std::move(sub));
        }
        if (!subsets.items().empty()) ep.set("subsets", std::move(subsets));
        out.push_back(ep.to_string());
        return;
    }

    size_t index = 0;
    if (groups.empty()) groups[{}];   // a selected-but-empty Service still has a slice
    for (const auto& g : groups) {
        models::JsonValue sl = jobject();
        sl.set("kind", jstr("EndpointSlice"));
        sl.set("apiVersion", jstr("discovery.k8s.io/v1"));
        models::JsonValue m = base_meta(index == 0 ? name : name + "-" + std::to_string(index));
        models::JsonValue l = labels.is_object() ? labels : jobject();
        l.set("kubernetes.io/service-name", jstr(name));
        l.set("endpointslice.kubernetes.io/managed-by", jstr("endpointslice-controller.k8s.io"));
        m.set("labels", std::move(l));
        const auto& uid = svc.uid;
        if (!uid.empty()) {
            models::JsonValue refs = jarray();
            models::JsonValue ref = jobject();
            ref.set("apiVersion", jstr("v1"));
            ref.set("kind", jstr("Service"));
            ref.set("name", jstr(name));
            ref.set("uid", jstr(uid));
            ref.set("controller", jboolean(true));
            ref.set("blockOwnerDeletion", jboolean(true));
            refs.mutable_items().push_back(std::move(ref));
            m.set("ownerReferences", std::move(refs));
        }
        sl.set("metadata", std::move(m));
        sl.set("addressType", jstr("IPv4"));
        models::JsonValue eps = jarray();
        for (const EndpointPod* p : g.second) {
            models::JsonValue e = jobject();
            models::JsonValue addrs = jarray();
            addrs.mutable_items().push_back(jstr(p->ip));
            e.set("addresses", std::move(addrs));
            if (svc.publishes_hostname(*p)) e.set("hostname", jstr(p->hostname));
            models::JsonValue c = jobject();
            c.set("ready", jboolean(p->ready && !p->terminating));
            c.set("serving", jboolean(p->ready));
            c.set("terminating", jboolean(p->terminating));
            e.set("conditions", std::move(c));
            if (!p->node.empty()) e.set("nodeName", jstr(p->node));
            e.set("targetRef", target_ref(p));
            eps.mutable_items().push_back(std::move(e));
        }
        sl.set("endpoints", std::move(eps));
        sl.set("ports", ports_json(g.first));
        out.push_back(sl.to_string());
        ++index;
    }
}

} // namespace

// A use of a Device: its driver runs (OnDemand activation) until
// spec.idleSeconds pass without another. Nothing is stored: the Device
// controller keeps the time of the last use.
HttpResponse RouteHandler::handle_device_activate(const HttpRequest& req, const RouteMatch& match) {
    const std::string ns = match.namespace_name.empty() ? "default" : std::string(match.namespace_name);
    const std::string name(match.resource_name);
    if (req.method != HttpMethod::Post) return make_status(405, "MethodNotAllowed", "only POST reports a use of a Device");
    std::string json;
    if (!store_.get(models::str_cat({"/registry/devices/", ns, "/", name}), json).ok()) {
        return make_status(404, "NotFound", models::str_cat({"devices.kube32.io \"", name, "\" not found"}), name, "devices");
    }
    if (!device_activator_) return make_status(503, "ServiceUnavailable", "no Device controller runs on this control plane");
    if (!dry_run()) device_activator_(ns, name);
    return make_status(200, "Success", models::str_cat({"devices.kube32.io \"", name, "\" in use"}), name, "devices");
}

// kubectl drain waits for the UID to go away. For a movable Pod the
// Checkpoint controller replaces it on the target board. Otherwise delete
// it as DELETE does, with the Eviction's grace period.
HttpResponse RouteHandler::handle_pod_eviction(const HttpRequest& req, const RouteMatch& match) {
    const std::string ns = match.namespace_name.empty() ? "default" : std::string(match.namespace_name);
    const std::string name(match.resource_name);
    const std::string key = models::str_cat({"/registry/pods/", ns, "/", name});
    std::string json, err;
    uint64_t version = 0;
    if (req.method != HttpMethod::Post) return make_status(405, "MethodNotAllowed", "only POST creates an Eviction");
    if (!store_.get_extended(key, json, &version).ok()) {
        return make_status(404, "NotFound", models::str_cat({"pods \"", name, "\" not found"}), name, "pods");
    }
    models::JsonValue pod;
    if (!models::parse_json(json, pod, err) || !pod.get("metadata"))
        return make_status(500, "InternalError", "Cannot parse stored Pod");
    const models::JsonValue* meta = pod.get("metadata");
    const std::string uid = meta->get_string("uid");
    models::JsonValue eviction;
    if (!req.body.empty() && (!models::parse_json(req.body, eviction, err) || !eviction.is_object()))
        return make_status(400, "BadRequest", "Expected an Eviction object");
    const auto* target = eviction.get("metadata");
    if (eviction.get_string("kind", "Eviction") != "Eviction" || eviction.get_string("apiVersion", "policy/v1") != "policy/v1" ||
        (target && (target->get_string("name", name) != name || target->get_string("namespace", ns) != ns)))
        return make_status(400, "BadRequest", "Expected a policy/v1 Eviction for the Pod in the request URL");
    const auto* opts = eviction.get("deleteOptions");
    if (opts && !opts->is_null() && !opts->is_object()) return make_status(400, "BadRequest", "Expected a DeleteOptions object");
    if (const auto* dry = opts ? opts->get("dryRun") : nullptr; dry && !dry->is_null()) {
        if (!dry->is_array()) return make_status(400, "BadRequest", "deleteOptions.dryRun must be an array");
        for (const auto& value : dry->items()) {
            if (!value.is_string() || value.string() != "All")
                return make_status(400, "BadRequest", "deleteOptions.dryRun supports only All");
            t_request->dry_run = true;
        }
    }
    uint32_t grace = models::pod_grace_period(pod.get("spec"));
    if (const auto* g = opts ? opts->get("gracePeriodSeconds") : nullptr; g && !g->is_null()) {
        if (!g->is_number() || !(g->number() >= 0 && g->number() <= UINT32_MAX) || static_cast<uint32_t>(g->number()) != g->number())
            return make_status(422, "Invalid", "deleteOptions.gracePeriodSeconds must be a non-negative integer in range");
        grace = static_cast<uint32_t>(g->number());
    }
    const auto* preconditions = opts ? opts->get("preconditions") : nullptr;
    if (!identity_matches(preconditions, uid, version))
        return store_failure(storage::Status::VersionConflict(), "pods", name);
    const auto check = controller::check_eviction(store_, ns, pod);
    switch (check.result) {
        case controller::EvictionCheck::Exhausted: return make_status(429, "TooManyRequests", check.message, name, "pods");
        case controller::EvictionCheck::Overlap: return make_status(500, "InternalError", check.message, name, "pods");
        case controller::EvictionCheck::Unavailable: return make_status(503, "ServiceUnavailable", check.message, name, "pods");
        case controller::EvictionCheck::InProgress: return make_status(201, "", "Pod eviction already in progress");
        case controller::EvictionCheck::Allow: break;
    }
    const models::JsonValue* st = pod.get("status");
    const models::JsonValue* spec = pod.get("spec");
    if (!uid.empty() && st && spec && !spec->get_string("nodeName", "").empty() && st->get_string("phase", "") == "Running" &&
        !models::deleting(meta) && runtime::static_migration_blockers(json).empty()) {
        const std::string id = osal::Sha256::hex(osal::Sha256::of(uid.data(), uid.size())).substr(0, 20);
        const std::string ck = name.substr(0, 42) + "-" + id;
        const std::string ck_key = models::str_cat({models::kCheckpointPrefix, ns, "/", ck});
        const std::string move = models::checkpoint_json(ns, ck, name, "Move", "", "eviction", uid, grace);
        auto ps = store_.put(ck_key, move, false);
        if (ps.code == storage::StatusCode::AlreadyExists) {
            std::string existing;
            models::JsonValue doc;
            uint64_t rv = 0;
            if (store_.get_extended(ck_key, existing, &rv).ok() && models::parse_json(existing, doc, err)) {
                const auto* source = doc.get("spec");
                const auto* status = doc.get("status");
                const auto* m = doc.get("metadata");
                const auto* labels = m ? m->get("labels") : nullptr;
                if (source && status && labels && labels->get_string(models::kLabelTrigger) == "eviction" &&
                    source->get_string("action") == "Move" && source->get_string("podName") == name && source->get_string("podUID") == uid) {
                    const auto phase = status->get_string("phase");
                    if (phase == "Pending" || phase == "Saving" || phase == "Moving") ps = storage::Status::Ok();
                    else if (phase == "Failed") ps = store_.put_extended(ck_key, move, true, true, rv);
                }
            }
        }
        if (!ps.ok()) return store_failure(ps, "checkpoints", ck);
        return make_status(201, "", models::str_cat({"pods \"", name, "\" moves to another node"}));
    }
    // A status or selector change requires admission to be run again.
    models::JsonValue observed = jobject();
    observed.set("resourceVersion", jstr(std::to_string(version)));
    HttpResponse resp = delete_pod(name, key, std::move(json), version, grace, &observed, {}, true);
    return resp.status_code == 200 || resp.status_code == 202 ?
        make_status(201, "", models::str_cat({"pods \"", name, "\" evicted"})) : resp;
}

HttpResponse RouteHandler::handle_endpoints(const HttpRequest& req, const RouteMatch& match, osal::Socket* client_sock) {
    const bool slices = (match.category == RouteCategory::EndpointSlicesCollection || match.category == RouteCategory::EndpointSliceItem);
    const bool item = (match.category == RouteCategory::EndpointsItem || match.category == RouteCategory::EndpointSliceItem);
    ResourceInfo info = slices ? ResourceInfo{"EndpointSlice", "discovery.k8s.io/v1", "EndpointSliceList", "endpointslices", "", true}
                               : ResourceInfo{"Endpoints", "v1", "EndpointsList", "endpoints", "", true};
    const std::string plural = slices ? "endpointslices.discovery.k8s.io" : "endpoints";
    if (req.method != HttpMethod::Get && req.method != HttpMethod::Head) {
        return make_status(405, "MethodNotAllowed", plural + " are derived from Services and their pods and are read-only");
    }
    if (query_flag(req.query_string, "watch")) {
        return make_status(405, "MethodNotAllowed", "watch is not supported for " + plural);
    }
    const std::string ns(match.namespace_name);
    // A Service lookup via the standard EndpointSlice label should cost
    // the same as a named read. Other requirements still filter the result.
    ListSelector selector;
    std::string service_name(match.resource_name);
    if (!item) {
        std::string err;
        if (!ListSelector::from_query(req.query_string, selector, err)) return make_status(400, "BadRequest", err);
        for (const auto& field : selector.fields()) {
            if (field.equals && field.path == "metadata.name") service_name = field.value;
        }
        if (slices) {
            for (const auto& label : selector.labels()) {
                if (label.key == "kubernetes.io/service-name" && label.values.size() == 1 &&
                    (label.op == LabelRequirement::Op::Equals || label.op == LabelRequirement::Op::In)) {
                    service_name = label.values.front();
                }
            }
        }
    }
    std::vector<std::string> objects;
    const auto version = store_.current_version();
    {
        models::ServiceIndex index(slices ? models::ServiceView::EndpointSlices : models::ServiceView::Endpoints);
        if (!index.load(store_, ns, service_name)) {
            return make_status(503, "ServiceUnavailable", "could not read Service backends");
        }
        const auto rv = std::to_string(version);
        for (const auto& svc : index.services) build_service_endpoints(svc, slices, rv, objects, index.drivers);
    }

    if (item) {
        const std::string want(match.resource_name);
        for (const auto& o : objects) {
            models::JsonValue doc;
            std::string err;
            if (!models::parse_json(o, doc, err)) continue;
            const models::JsonValue* m = doc.get("metadata");
            if (!m || m->get_string("name", "") != want) continue;
            if (req.as_table && TableSerializer::has_generic_table(info.kind)) {
                return list_response(req, info, o, version);
            }
            HttpResponse resp;
            resp.status_code = 200;
            resp.content_type = "application/json";
            resp.body = (req.method == HttpMethod::Head) ? "" : o;
            return resp;
        }
        return make_status(404, "NotFound", plural + " \"" + want + "\" not found", want, slices ? "endpointslices" : "endpoints");
    }
    ListWindow<std::string> window;
    if (auto why = window.parse(req); !why.empty()) return make_status(400, "BadRequest", why);
    if (window.requested > version || (window.exact && window.requested != version))
        return missing_revision(window.requested, version);
    filter_jsons(selector, objects);
    ListMetadata meta(version);
    if (window.paged()) {
        for (const auto& json : objects) window.add(list_order_key(json), json);
        objects.clear();
        window.finish(req, meta, objects);
    }
    return list_response(req, info, objects, meta, client_sock);
}

// =============================================================================
// metrics.k8s.io/v1beta1: latest kubelet-pushed samples
// =============================================================================
HttpResponse RouteHandler::handle_metrics(const HttpRequest& req, const RouteMatch& match) {
    HttpResponse resp;
    resp.status_code = 200;
    resp.content_type = "application/json";
    std::string name(match.resource_name);
    std::string ns(match.namespace_name);

    if (match.category == RouteCategory::MetricsNodeItem && req.method == HttpMethod::Post) {
        // Kubelet push (see kubelet/metrics_provider.hpp for the measurement)
        std::string err;
        if (req.body.empty() || !metrics_->ingest(req.body, err, name, &store_)) {
            return make_status(400, "BadRequest", "metrics sample rejected: " + err);
        }
        return make_status(200, "Success", "metrics for node \"" + name + "\" recorded", name, "nodes");
    }
    if (req.method != HttpMethod::Get && req.method != HttpMethod::Head) {
        return make_status(405, "MethodNotAllowed", std::string(http_method_str(req.method)) + " not allowed on " + req.path);
    }

    switch (match.category) {
        case RouteCategory::MetricsNodes: {
            std::vector<NodeUsageSample> samples = metrics_->nodes();
            std::string body = "{\"kind\":\"NodeMetricsList\",\"apiVersion\":\"metrics.k8s.io/v1beta1\",\"metadata\":{},\"items\":[";
            bool first = true;
            for (const auto& s : samples) {
                if (!MetricsRegistry::current(store_, s)) continue;
                if (!first) body += ",";
                first = false;
                body += MetricsRegistry::node_metrics_json(s);
            }
            body += "]}";
            resp.body = (req.method == HttpMethod::Head) ? "" : body;
            return resp;
        }
        case RouteCategory::MetricsNodeItem: {
            NodeUsageSample s;
            if (!metrics_->node(name, s) || !MetricsRegistry::current(store_, s)) {
                return make_status(404, "NotFound", "nodemetrics.metrics.k8s.io \"" + name + "\" not found", name, "nodes");
            }
            resp.body = (req.method == HttpMethod::Head) ? "" : MetricsRegistry::node_metrics_json(s);
            return resp;
        }
        case RouteCategory::MetricsPods: {
            std::vector<PodUsageSample> samples = metrics_->pods(ns);
            // labelSelector applies to the pods themselves
            ListSelector sel;
            std::string err;
            if (!ListSelector::from_query(req.query_string, sel, err)) return make_status(400, "BadRequest", err);
            std::string body = "{\"kind\":\"PodMetricsList\",\"apiVersion\":\"metrics.k8s.io/v1beta1\",\"metadata\":{},\"items\":[";
            bool first = true;
            for (const auto& s : samples) {
                if (!MetricsRegistry::current(store_, s)) continue;
                if (!sel.empty()) {
                    std::string pj;
                    if (!store_.get("/registry/pods/" + s.namespace_name + "/" + s.name, pj).ok() || !sel.matches_json(pj)) continue;
                }
                if (!first) body += ",";
                first = false;
                body += MetricsRegistry::pod_metrics_json(s);
            }
            body += "]}";
            resp.body = (req.method == HttpMethod::Head) ? "" : body;
            return resp;
        }
        case RouteCategory::MetricsPodItem: {
            PodUsageSample s;
            if (!metrics_->pod(ns.empty() ? "default" : ns, name, s) || !MetricsRegistry::current(store_, s)) {
                return make_status(404, "NotFound", "podmetrics.metrics.k8s.io \"" + name + "\" not found", name, "pods");
            }
            resp.body = (req.method == HttpMethod::Head) ? "" : MetricsRegistry::pod_metrics_json(s);
            return resp;
        }
        default:
            return make_status(404, "NotFound", "Endpoint not found: " + req.path);
    }
}

// =============================================================================
// Inline images: the body filter of the HTTP server, and the modules kubelets read
// =============================================================================
std::unique_ptr<InlineImageFilter> RouteHandler::body_filter(const HttpRequest& req) const {
    if (req.method != HttpMethod::Post && req.method != HttpMethod::Put && req.method != HttpMethod::Patch) return nullptr;
    if (req.content_type.rfind("application/vnd.kubernetes.protobuf", 0) == 0) return nullptr;
    if (!carries_pod_template(match_route(req.path).category) || !authenticated(req)) return nullptr;
    std::string dry;
    const bool dry_run = query_param(req.query_string, "dryRun", dry) && dry == "All";
    return std::make_unique<InlineImageFilter>(*images_, !dry_run);
}

HttpResponse RouteHandler::handle_image(const HttpRequest& req, const RouteMatch& match, osal::Socket* client_sock) {
    if (req.method != HttpMethod::Get && req.method != HttpMethod::Head) {
        return make_status(405, "MethodNotAllowed", std::string(http_method_str(req.method)) + " not allowed on " + req.path);
    }
    const std::string digest(match.resource_name);
    InlineImages::Image img;
    if (!images_->lookup(digest, img)) {
        return make_status(404, "NotFound", "image sha256:" + digest + " not found", digest, "images");
    }
    HttpResponse resp;
    resp.status_code = 200;
    resp.content_type = "application/wasm";
    if (req.method == HttpMethod::Head) return resp;
    std::string why;
    if (client_sock && client_sock->is_valid()) {
        // Streamed piece by piece: the module is never held whole
        char head[160];
        const int n = snprintf(head, sizeof head, "HTTP/1.1 200 OK\r\nContent-Type: application/wasm\r\nContent-Length: %zu\r\nConnection: close\r\n\r\n",
                               img.size);
        if (client_sock->send_all(head, static_cast<size_t>(n))) {
            if (!images_->read(digest, [&](const char* data, size_t len) { return client_sock->send_all(data, len); }, why)) {
                std::printf("[API] image sha256:%.12s cut short: %s\n", digest.c_str(), why.c_str());
            }
        }
        resp.is_chunked = true;
        return resp;
    }
    resp.body.reserve(img.size);
    if (!images_->read(digest, [&](const char* data, size_t len) { resp.body.append(data, len); return true; }, why)) {
        return make_status(500, "InternalError", why, digest, "images");
    }
    return resp;
}

} // namespace kube32::api
