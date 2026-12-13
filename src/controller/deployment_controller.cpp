#include "controller/deployment_controller.hpp"
#include "controller/deployment_history.hpp"
#include "controller/finalization.hpp"
#include "models/kube_models.hpp"
#include "models/json_view.hpp"
#include "models/deployment.hpp"
#include "models/label_selector.hpp"
#include "models/tolerations.hpp"
#include "controller/limit_range.hpp"
#include "osal/system.hpp"

#include <algorithm>
#include <cstdlib>
#include <cstdio>
#include <set>

namespace kube32::controller {

using models::jstr;
using models::jnum;
using models::jbool;

void DeploymentController::PodView::read(const std::string& path, uint64_t revision,
                                         const models::JsonValue& pod, const models::JsonValue& meta) {
    key = path;
    ns = meta.get_string("namespace", "default");
    version = revision ? revision : std::strtoull(meta.get_string("resourceVersion").c_str(), nullptr, 10);
    terminating = models::deleting(&meta);
    const auto* st = pod.get("status");
    const auto phase = st ? st->get_string("phase") : "";
    terminal = phase == "Failed" || phase == "Succeeded";
    if (const auto* cond = models::pod_ready_condition(pod)) {
        ready = true;
        ready_id = PodAvailability::identity(key, meta, *cond, version);
    }
    if (const auto* spec = pod.get("spec")) {
        const auto node = spec->get_string("nodeName");
        if (!node.empty() && node != "<none>") board = ReconcileTrigger::hash({node});
    }
    models::deletion_cost(&meta, cost);
    if (auto* created = meta.get("creationTimestamp")) models::parse_rfc3339(created->string(), created_ms);
}

bool DeploymentController::PodView::remove_before(const PodView& other, size_t here, size_t there) const {
    if (terminal != other.terminal) return terminal;
    if ((board == 0) != (other.board == 0)) return !board;
    if (available != other.available) return !available;
    if (ready != other.ready) return !ready;
    if (cost != other.cost) return cost < other.cost;
    if (here != there) return here > there;
    if (created_ms != other.created_ms) return created_ms > other.created_ms;
    return key > other.key;
}

DeploymentController::DeploymentController(storage::Store& store, scheduler::Scheduler* scheduler, DeploymentControllerConfig cfg)
    : store_(store), scheduler_(scheduler), cfg_(cfg), events_(store, 64),
      trigger_(store, ReconcileTriggerConfig{cfg.reconcile_interval_ms, cfg.resync_interval_ms}) {
    trigger_.watch("/registry/deployments/");
    trigger_.watch(models::kReplicaSets);
    trigger_.watch("/registry/pods/", [this](const storage::WatchEvent& ev) {
        return standalone_sets_.load() || ev.json.find("\"Deployment\"") != std::string::npos ||
               ev.json.find("\"ReplicaSet\"") != std::string::npos;
    });
}

DeploymentController::~DeploymentController() {
    stop();
}

bool DeploymentController::start() {
    if (running_.load()) return true;
    running_.store(true);
    thread_ = std::make_unique<osal::Thread>();
    osal::Thread::Config tc;
    tc.name = "k32_deploy";
    tc.stack_size = cfg_.stack_bytes;
    tc.priority = 4;
    tc.core_affinity = cfg_.core_affinity;
    tc.stack_in_psram = cfg_.stack_in_psram;
    if (!thread_->start(task_entry, this, tc)) {
        running_.store(false);
        return false;
    }
    return true;
}

void DeploymentController::stop() {
    if (!running_.load()) return;
    running_.store(false);
    trigger_.interrupt();
    if (thread_ && thread_->is_joinable()) {
        thread_->join();
        thread_.reset();
    }
}

void DeploymentController::task_entry(void* arg) {
    static_cast<DeploymentController*>(arg)->run_loop();
}

void DeploymentController::run_loop() {
    while (running_.load()) {
        try {
            if (trigger_.due(osal::System::get_uptime_ms())) reconcile();
        } catch (const std::exception& e) {
            std::printf("[DEPLOY] pass skipped: %s\n", e.what());
        }
        osal::System::feed_watchdog();
        trigger_.wait(osal::System::get_uptime_ms(), cfg_.resync_interval_ms);
    }
}

std::string DeploymentController::template_hash(const std::string& template_json) {
    // FNV-1a 32-bit, rendered with kube's safe alphabet (no vowels, so no words)
    uint32_t h = 2166136261u;
    for (unsigned char c : template_json) { h ^= c; h *= 16777619u; }
    static const char* alphabet = "bcdfghjklmnpqrstvwxz2456789";
    std::string out;
    for (int i = 0; i < 8; ++i) { out += alphabet[h % 27]; h /= 27; if (h == 0) h = 2166136261u ^ static_cast<uint32_t>(i); }
    return out;
}

models::JsonValue DeploymentController::set_reference(const std::string& name, const std::string& uid) {
    models::JsonValue ref(models::JsonType::Object);
    ref.set("apiVersion", jstr("apps/v1"));
    ref.set("kind", jstr("ReplicaSet"));
    ref.set("name", jstr(name));
    ref.set("uid", jstr(uid));
    ref.set("controller", jbool(true));
    ref.set("blockOwnerDeletion", jbool(true));
    return ref;
}

storage::Status DeploymentController::create_pod(const models::JsonValue& tmpl, const std::string& ns, const std::string& name,
                                                  const std::string& uid, const std::string& hash, const std::string& set_uid,
                                                  std::string& pod_name) {
    models::JsonValue pod(models::JsonType::Object);
    pod.set("kind", jstr("Pod"));
    pod.set("apiVersion", jstr("v1"));
    models::JsonValue pmeta(models::JsonType::Object);
    const models::JsonValue* tmeta = tmpl.get("metadata");
    if (tmeta && tmeta->is_object()) pmeta = *tmeta;
    std::string suffix = models::generate_uid().substr(0, 5);
    const auto set_name = hash.empty() ? name : name + "-" + hash;
    const auto prefix = set_name.substr(0, 247) + "-";
    pod_name = prefix + suffix;
    pmeta.set("name", jstr(pod_name));
    pmeta.set("namespace", jstr(ns));
    pmeta.set("generateName", jstr(prefix));
    pmeta.set("uid", jstr(models::generate_uid()));
    std::string now = models::now_rfc3339();
    if (!now.empty()) pmeta.set("creationTimestamp", jstr(now));
    models::JsonValue refs(models::JsonType::Array);
    refs.mutable_items().push_back(set_reference(set_name, set_uid));
    if (!hash.empty()) {
        auto* labels = pmeta.get_mut("labels");
        if (!labels || !labels->is_object()) {
            pmeta.set("labels", models::JsonValue(models::JsonType::Object));
            labels = pmeta.get_mut("labels");
        }
        labels->set("pod-template-hash", jstr(hash));
        // Keep the non-controlling Deployment link for direct UID lookup
        // on constrained boards and for workers running earlier firmware.
        models::JsonValue ref(models::JsonType::Object);
        ref.set("apiVersion", jstr("apps/v1"));
        ref.set("kind", jstr("Deployment"));
        ref.set("name", jstr(name));
        ref.set("uid", jstr(uid));
        refs.mutable_items().push_back(std::move(ref));
    }
    pmeta.set("ownerReferences", std::move(refs));
    pod.set("metadata", std::move(pmeta));
    const models::JsonValue* tspec = tmpl.get("spec");
    models::JsonValue pspec;
    if (tspec && tspec->is_object()) pspec = *tspec; else pspec.reset(models::JsonType::Object);
    models::add_default_tolerations(pspec);   // as the API server's admission does for a created pod
    pod.set("spec", std::move(pspec));
    models::JsonValue st(models::JsonType::Object);
    st.set("phase", jstr("Pending"));
    pod.set("status", std::move(st));
    const std::string key = "/registry/pods/" + ns + "/" + pod_name;
    return create_admitted_pod(store_, scheduler_, key, std::move(pod));
}

storage::Status DeploymentController::delete_pod(const PodView& pod, bool& terminating) {
    // Check the same pod revision on which the rollout decision was based.
    std::string json, err;
    uint64_t version = 0;
    auto read = store_.get_extended(pod.key, json, &version);
    if (!read.ok()) return read;
    if (!version || version != pod.version) return storage::Status::VersionConflict();
    models::JsonValue doc;
    if (!models::parse_json(json, doc, err)) return storage::Status::InternalError("Cannot read owned pod");
    std::string().swap(json);
    const auto* spec = doc.get("spec");
    const std::string node = spec ? spec->get_string("nodeName", "") : "";
    auto* meta = doc.get_mut("metadata");
    terminating = !pod.terminal && !node.empty() && node != "<none>" && meta;
    if (!terminating) return remove_or_hold(store_, pod.key, version, doc);
    models::mark_deleting(*meta, models::pod_grace_period(spec));
    json = doc.to_string();
    doc = {};
    return store_.put_extended(pod.key, json, true, true, version);
}

void DeploymentController::reconcile() {
    reconcile_at(osal::System::get_uptime_ms());
}

void DeploymentController::reconcile_at(uint64_t now_ms) {
    passes_.fetch_add(1);
    bool complete = true;
    // Keep selectors, never Pod templates, across the Pod scan. Otherwise
    // one small set makes us retain every unrelated bare Pod on the board.
    struct SetFilter {
        std::string key, ns;
        models::JsonValue selector;
        uint64_t version;
    };
    std::vector<SetFilter> filters;
    const auto boundary = store_.current_version();
    auto sets = store_.visit_versioned(models::kReplicaSets, [&](const std::string& key, const std::string& raw, uint64_t version) {
        auto refs = models::member_view(models::member_view(raw, "metadata"), "ownerReferences");
        std::string error;
        if (!refs.empty()) {
            models::JsonValue owners;
            if (!models::parse_json(refs, owners, error)) return complete = false;
            for (const auto& ref : owners.items()) if (ref.get_bool("controller")) return true;
        }
        const auto begin = sizeof(models::kReplicaSets) - 1;
        const auto end = key.find('/', begin);
        if (end == std::string::npos) return complete = false;
        SetFilter f{key, key.substr(begin, end - begin), {}, version};
        auto selector = models::member_view(models::member_view(raw, "spec"), "selector");
        if (!selector.empty() && !models::parse_json(selector, f.selector, error)) return complete = false;
        filters.push_back(std::move(f));
        return true;
    });
    if (!sets.ok() || !complete) return;
    standalone_sets_.store(!filters.empty());
    std::vector<PodView> pods;
    std::vector<SetPod> candidates;
    constexpr char prefix[] = "/registry/pods/";
    auto read = store_.visit_versioned(prefix, [&](const std::string& key, const std::string& json, uint64_t version) {
        auto ns = std::string_view(key).substr(sizeof(prefix) - 1);
        ns = ns.substr(0, ns.find('/'));
        if (json.find("\"Deployment\"") == std::string::npos && json.find("\"ReplicaSet\"") == std::string::npos &&
            std::none_of(filters.begin(), filters.end(), [&](const auto& f) { return f.ns == ns; })) return true;
        models::JsonValue p;
        std::string err;
        if (!models::parse_json(json, p, err) || !p.is_object()) { complete = false; return false; }
        auto* pm = p.get_mut("metadata");
        if (!pm) return true;
        if (const auto* owner = models::deployment_owner(*pm)) {
            // A cleanup record has no live task to reserve surge capacity for.
            if (models::deleting(pm) && models::pod_stopped(p)) return true;
            PodView v;
            v.owner_uid = owner->get_string("uid");
            if (v.owner_uid.empty()) return true;
            v.read(key, version, p, *pm);
            if (const auto* labels = pm->get("labels")) v.hash = labels->get_string("pod-template-hash");
            pods.push_back(std::move(v));
            return true;
        }
        std::string uid;
        if (const auto* refs = pm->get("ownerReferences")) {
            if (!refs->is_array()) return true;
            for (const auto& ref : refs->items()) {
                if (ref.get_string("kind") == "Deployment") return true;
                if (!ref.get_bool("controller")) continue;
                if (ref.get_string("apiVersion") != "apps/v1" || ref.get_string("kind") != "ReplicaSet" ||
                    !uid.empty() || ref.get_string("uid").empty()) return true;
                uid = ref.get_string("uid");
            }
        }
        if (uid.empty()) {
            if (pm->get_string("uid").empty() || models::deleting(pm)) return true;
            if (std::none_of(filters.begin(), filters.end(), [&](const auto& f) {
                return f.ns == ns && models::matches_labels(&f.selector, pm->get("labels"));
            })) return true;
        }
        SetPod v;
        v.read(key, version, p, *pm);
        if (uid.empty() && v.terminal) return true;
        if (v.terminating && models::pod_stopped(p)) v.terminal = true;
        v.owner_uid = std::move(uid);
        if (auto* labels = pm->get_mut("labels")) v.labels = std::move(*labels);
        candidates.push_back(std::move(v));
        return true;
    });
    if (!read.ok() || !complete) return;

    std::vector<std::string> dep_keys;
    if (!store_.visit("/registry/deployments/", [&dep_keys](const std::string& key, const std::string&) {
        dep_keys.push_back(key);
        return true;
    }).ok()) return;
    std::set<std::string> live;
    for (const auto& key : dep_keys) {
        osal::Thread::yield();
        std::string json, err;
        uint64_t version = 0;
        models::JsonValue d;
        if (!store_.get_extended(key, json, &version).ok() || !models::parse_json(json, d, err) || !d.is_object()) {
            complete = false;
            continue;
        }
        std::string().swap(json);
        const auto* meta = d.get("metadata");
        const auto uid = meta ? meta->get_string("uid", "") : "";
        if (uid.empty()) { complete = false; continue; }
        live.insert(uid);
        if (models::deleting(meta)) continue;
        reconcile_one(key, version, d, pods, now_ms);
    }
    // Never infer a deleted owner from a partial scan.
    if (!complete) return;
    DeploymentHistory::collect_orphans(store_, live);
    for (const auto& filter : filters) {
        const auto& key = filter.key;
        osal::Thread::yield();
        std::string raw, error;
        uint64_t version = 0;
        models::JsonValue set;
        if (!store_.get_extended(key, raw, &version).ok() || !models::parse_json(raw, set, error) ||
            !set.get("metadata") || models::managed_replica_set(set)) return;
        std::string().swap(raw);
        const auto* meta = set.get("metadata");
        const auto uid = meta->get_string("uid");
        if (uid.empty()) return;
        live.insert(uid);
        // A concurrent replacement or deletion needs its own fresh Pod
        // snapshot, especially before releasing a deletion finalizer.
        if (version != filter.version) {
            trigger_.wake_at(now_ms + cfg_.reconcile_interval_ms);
            continue;
        }
        if (models::deleting(meta)) finalize_set(key, version, set, candidates, now_ms);
        else reconcile_set(key, version, set, candidates, now_ms);
    }
    auto collect = [&](const PodView& p) {
        if (p.terminating || p.owner_uid.empty() || live.count(p.owner_uid)) return;
        // Its owner may have been posted between the two scans.
        if (p.version > boundary) {
            trigger_.wake_at(now_ms + cfg_.reconcile_interval_ms);
            return;
        }
        bool terminating = false;
        if (!delete_pod(p, terminating).ok()) trigger_.wake_at(now_ms + cfg_.reconcile_interval_ms);
    };
    for (const auto& p : candidates) collect(p);
    for (const auto& p : pods) collect(p);
    for (auto it = progress_.begin(); it != progress_.end();) {
        if (!live.count(it->first)) it = progress_.erase(it);
        else ++it;
    }
    availability_.finish_pass();
}

int64_t DeploymentController::retry_finished(Progress& progress, int64_t finished, int64_t missing, uint64_t now_ms) {
    if (!finished || missing <= 0) {
        progress.retry_ms = 0;
        return 0;
    }
    if (!progress.retry_ms) progress.retry_ms = now_ms + progress.delay_ms;
    if (now_ms < progress.retry_ms) {
        trigger_.wake_at(progress.retry_ms);
        return std::min(finished, missing);
    }
    progress.retry_ms = 0;
    progress.delay_ms = std::min<uint32_t>(60000, progress.delay_ms * 2);
    return 0;
}

void DeploymentController::reconcile_one(const std::string& key, uint64_t version, models::JsonValue& dep,
                                          std::vector<PodView>& pods, uint64_t now_ms) {
    models::DeploymentPolicy policy;
    if (!models::deployment_policy(dep, policy).empty()) return;
    const auto* meta = dep.get("metadata");
    const auto* tmpl = dep.get("spec")->get("template");
    if (!meta || !tmpl || !tmpl->is_object()) return;
    const std::string name = meta->get_string("name", "");
    const std::string ns = meta->get_string("namespace", "default");
    const std::string uid = meta->get_string("uid", "");
    if (name.empty() || uid.empty()) return;
    const int64_t desired = policy.replicas;
    const int64_t minimum = desired - policy.unavailable;
    std::string hash = template_hash(tmpl->to_string());
    DeploymentHistory history(store_);
    const auto recorded = history.open(dep, policy.paused, hash);
    std::map<std::string, ReplicaCounts> by_hash;
    int64_t active = 0, updated = 0, ready = 0, available = 0, terminating = 0;
    int64_t finished = 0, updated_ready = 0, updated_available = 0;
    std::vector<const PodView*> owned;
    for (auto& p : pods) {
        if (p.owner_uid != uid || p.ns != ns) continue;
        auto& counts = by_hash[p.hash];
        if (p.terminating) { ++terminating; ++counts.terminating; continue; }
        owned.push_back(&p);
        if (p.terminal) {
            if (p.hash == hash) ++finished;
            continue;
        }
        ++active;
        ++counts.active;
        if (p.hash == hash) ++updated;
        if (!p.ready) continue;
        ++ready;
        ++counts.ready;
        if (p.hash == hash) ++updated_ready;
        if (!availability_.available(p.ready_id, now_ms, policy.min_ready_ms, trigger_)) continue;
        p.available = true;
        ++available;
        ++counts.available;
        if (p.hash == hash) ++updated_available;
    }

    auto& progress = progress_[uid];
    const int64_t generation = meta->get_int("generation", 1);
    if (progress.generation != generation) {
        progress = Progress{};
        progress.generation = generation;
        progress.stale = active - updated;
        progress.changed_ms = now_ms;
    }
    std::string failed, failure;
    auto event = [&](const char* reason, const std::string& message, bool warning = false) {
        api::EventSpec ev;
        ev.involved = {"Deployment", name, ns, uid, "apps/v1"};
        ev.reason = reason;
        ev.message = message;
        ev.warning = warning;
        ev.component = "deployment-controller";
        events_.record(ev);
    };
    size_t changes = 0;
    int64_t deferred = 0;
    if (!recorded.ok()) {
        failed = "FailedCreate";
        failure = "Could not record ReplicaSet: " + recorded.message;
    } else if (!policy.paused) {
        // A bad image can fail before the next pass. Keep those pods for
        // diagnosis and reserve their places during an exponential backoff.
        // Changing the template or scaling down must still work immediately.
        deferred = retry_finished(progress, finished, desired - updated, now_ms);
        // Remove finished pods first. Within each revision, prefer pods that
        // do not count toward availability. Never discard a pending surge
        // pod just because the old revision is still serving.
        std::sort(owned.begin(), owned.end(), [&](const PodView* a, const PodView* b) {
            if (a->terminal != b->terminal) return a->terminal;
            if ((a->hash == hash) != (b->hash == hash)) return a->hash != hash;
            return a->remove_before(*b);
        });
        int64_t keep = deferred;
        for (const auto* p : owned) {
            if (changes >= cfg_.max_changes_per_deployment) break;
            const bool current = p->hash == hash;
            if (current && p->terminal && keep) { --keep; continue; }
            if (!p->terminal) {
                if (current && updated <= desired) continue;
                if (!current && !policy.recreate && (active <= minimum || (p->available && available <= minimum))) continue;
            }
            bool draining = false;
            auto result = delete_pod(*p, draining);
            if (!result.ok()) {
                failed = "FailedDelete";
                failure = result.message;
                break;
            }
            ++changes;
            auto& counts = by_hash[p->hash];
            if (draining) { ++terminating; ++counts.terminating; }
            if (!p->terminal) {
                --active;
                --counts.active;
                if (current) --updated;
                if (p->ready) { --ready; --counts.ready; }
                if (p->available) { --available; --counts.available; }
            }
            event("SuccessfulDelete", "Deleted pod: " + p->key.substr(p->key.rfind('/') + 1));
        }
        // A terminating pod still holds RAM and peripherals. Reserve space
        // until its kubelet actually releases it. Recreate waits for all of
        // the previous revision, including its terminating pods.
        const bool waiting = policy.recreate && (active != updated || terminating);
        while (!waiting && failed.empty() && changes < cfg_.max_changes_per_deployment &&
               updated + deferred < desired && active + terminating + deferred < desired + policy.surge) {
            std::string pod_name;
            auto result = create_pod(*tmpl, ns, name, uid, hash, history.current_uid(), pod_name);
            if (!result.ok()) {
                failed = "FailedCreate";
                failure = result.message;
                break;
            }
            ++changes;
            ++active;
            ++updated;
            ++by_hash[hash].active;
            event("SuccessfulCreate", "Created pod: " + pod_name);
        }
    }
    if (!failed.empty()) {
        event(failed.c_str(), failure, true);
        trigger_.wake_at(now_ms + 1000);
    } else if (deferred) {
        failed = "PodBackoff";
        failure = "A pod terminated. Inspect the pod status and logs before the next retry.";
    }
    const bool min_available = available >= minimum;
    const bool complete = updated == desired && available == desired && active == desired && !terminating && failed.empty();
    if (recorded.ok()) {
        const auto free = std::max<int64_t>(0, desired + policy.surge - active - terminating);
        const bool draining = policy.recreate && (active != updated || terminating);
        const auto target = draining ? updated : std::min(desired, updated + free);
        if (!history.sync(by_hash, policy, target, complete).ok()) trigger_.wake_at(now_ms + 1000);
    }
    bool timed_out = false;
    if (policy.paused || complete) {
        progress_.erase(uid);
    } else {
        // Repeatedly recreating the same failed replica is not progress.
        if (updated > progress.updated || active - updated < progress.stale ||
            updated_ready > progress.ready || updated_available > progress.available) {
            progress.updated = std::max(progress.updated, updated);
            progress.stale = std::min(progress.stale, active - updated);
            progress.ready = std::max(progress.ready, updated_ready);
            progress.available = std::max(progress.available, updated_available);
            progress.changed_ms = now_ms;
        }
        const uint64_t due = progress.changed_ms + policy.deadline_ms;
        timed_out = now_ms >= due;
        if (!timed_out) trigger_.wake_at(due);
    }
    int64_t unavailable = desired > available ? desired - available : 0;
    models::JsonValue status;
    const models::JsonValue* prev = dep.get("status");
    if (prev && prev->is_object()) status = *prev; else status.reset(models::JsonType::Object);
    status.set("observedGeneration", jnum(static_cast<double>(generation)));
    status.set("replicas", jnum(static_cast<double>(active)));
    status.set("updatedReplicas", jnum(static_cast<double>(updated)));
    status.set("readyReplicas", jnum(static_cast<double>(ready)));
    status.set("availableReplicas", jnum(static_cast<double>(available)));
    if (unavailable > 0) status.set("unavailableReplicas", jnum(static_cast<double>(unavailable)));
    else status.remove("unavailableReplicas");
    if (terminating) status.set("terminatingReplicas", jnum(static_cast<double>(terminating)));
    else status.remove("terminatingReplicas");
    const std::string now = models::now_rfc3339();
    const models::JsonValue* prev_conds = (prev && prev->is_object()) ? prev->get("conditions") : nullptr;
    auto condition = [&](const char* type, const char* value, const std::string& reason, const std::string& message) {
        models::JsonValue c(models::JsonType::Object);
        c.set("type", jstr(type));
        c.set("status", jstr(value));
        c.set("reason", jstr(reason));
        c.set("message", jstr(message));
        // Timestamps move only when the condition changes
        std::string since, last_update;
        if (prev_conds && prev_conds->is_array()) {
            for (const auto& pc : prev_conds->items()) {
                if (pc.get_string("type", "") == type && pc.get_string("status", "") == value) {
                    since = pc.get_string("lastTransitionTime", "");
                    if (pc.get_string("reason", "") == reason && pc.get_string("message", "") == message)
                        last_update = pc.get_string("lastUpdateTime", "");
                }
            }
        }
        if (since.empty()) since = now;
        if (!since.empty()) {
            c.set("lastUpdateTime", jstr(!last_update.empty() ? last_update : now.empty() ? since : now));
            c.set("lastTransitionTime", jstr(since));
        }
        return c;
    };
    models::JsonValue conds(models::JsonType::Array);
    conds.mutable_items().push_back(condition("Available", min_available ? "True" : "False",
                                      min_available ? "MinimumReplicasAvailable" : "MinimumReplicasUnavailable",
                                      min_available ? "Deployment has minimum availability." : "Deployment does not have minimum availability."));
    if (policy.paused) {
        conds.mutable_items().push_back(condition("Progressing", "Unknown", "DeploymentPaused", "Deployment is paused."));
    } else if (timed_out) {
        conds.mutable_items().push_back(condition("Progressing", "False", "ProgressDeadlineExceeded",
                                         "Deployment \"" + name + "\" exceeded its progress deadline."));
    } else {
        conds.mutable_items().push_back(condition("Progressing", "True", complete ? "NewReplicaSetAvailable" : "PodsUpdating",
            complete ? "Deployment \"" + name + "\" has successfully progressed."
                     : "Deployment \"" + name + "\" is progressing: " + std::to_string(updated) + " of " +
                       std::to_string(desired) + " pods updated, " + std::to_string(available) + " available"));
    }
    if (!failed.empty()) conds.mutable_items().push_back(condition("ReplicaFailure", "True", failed, failure));
    status.set("conditions", std::move(conds));
    std::string new_status = status.to_string();
    std::string old_status = (prev && prev->is_object()) ? prev->to_string() : "";
    const bool changed_revision = recorded.ok() && history.stamp(dep);
    if (changed_revision || new_status != old_status) {
        // Over the version read: a spec written meanwhile (kubectl scale) is
        // kept, and its change makes the next pass due
        dep.set("status", std::move(status));
        if (!store_.put_extended(key, dep.to_string(), true, true, version).ok()) trigger_.wake_at(now_ms + 1000);
    }
}

} // namespace kube32::controller
