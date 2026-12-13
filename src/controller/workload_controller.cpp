#include "controller/workload_controller.hpp"
#include "controller/finalization.hpp"
#include "controller/cronjob_controller.hpp"
#include "controller/controller_revision.hpp"
#include "controller/namespace_controller.hpp"
#include "controller/resource_quota.hpp"
#include "controller/disruption_budget.hpp"
#include "models/availability.hpp"
#include "models/daemonset.hpp"
#include "models/job.hpp"
#include "models/json_view.hpp"
#include "models/firmware.hpp"
#include "models/migration.hpp"
#include "models/kube_models.hpp"
#include "models/tolerations.hpp"
#include "models/placement.hpp"
#include "models/volume.hpp"
#include "controller/limit_range.hpp"
#include "osal/system.hpp"

#include <algorithm>
#include <cstdlib>
#include <cstdio>
#include <map>
#include <set>

namespace kube32::controller {

static models::JsonValue jstr(const std::string& v) { return models::JsonValue{models::JsonType::String, false, 0, v, {}, {}}; }
static models::JsonValue jnum(double v) { return models::JsonValue{models::JsonType::Number, false, v, "", {}, {}}; }
static models::JsonValue jbool(bool v) { return models::JsonValue{models::JsonType::Boolean, v, 0, "", {}, {}}; }
static models::JsonValue jobj() { models::JsonValue o; o.type = models::JsonType::Object; return o; }

static const char* const kHostnameLabel = "kubernetes.io/hostname";
using models::kRevisionLabel;

// Parse an index without a sign, a partial conversion or integer wrap.
static int32_t index_annotation(const models::JsonValue* annotations, const char* key, int32_t missing) {
    const auto* v = annotations ? annotations->get(key) : nullptr;
    if (!v || !v->is_string() || v->str_val.empty()) return missing;
    int64_t n = 0;
    for (char c : v->str_val) {
        if (c < '0' || c > '9') return missing;
        n = n * 10 + c - '0';
        if (n > INT32_MAX) return missing;
    }
    return static_cast<int32_t>(n);
}

static void expose_index(models::JsonValue& spec) {
    for (const auto* field : {"containers", "initContainers"}) {
        auto* containers = spec.get_mut(field);
        if (!containers) continue;
        for (auto& container : containers->arr_val) {
            if (!container.get("env")) {
                models::JsonValue env;
                env.type = models::JsonType::Array;
                container.set("env", std::move(env));
            }
            auto& env = container.get_mut("env")->arr_val;
            if (std::any_of(env.begin(), env.end(), [](const auto& v) { return v.get_string("name") == "JOB_COMPLETION_INDEX"; })) continue;
            auto ref = jobj(), from = jobj(), variable = jobj();
            ref.set("apiVersion", jstr("v1"));
            ref.set("fieldPath", jstr(std::string("metadata.annotations['") + models::kJobIndex + "']"));
            from.set("fieldRef", std::move(ref));
            variable.set("name", jstr("JOB_COMPLETION_INDEX"));
            variable.set("valueFrom", std::move(from));
            env.push_back(std::move(variable));
        }
    }
}

WorkloadController::WorkloadController(storage::Store& store, scheduler::Scheduler* scheduler, WorkloadControllerConfig cfg)
    : store_(store), scheduler_(scheduler), cfg_(cfg), events_(store, 64),
      trigger_(store, ReconcileTriggerConfig{cfg.reconcile_interval_ms, cfg.resync_interval_ms}) {
    trigger_.watch("/registry/daemonsets/");
    trigger_.watch(models::kStatefulSets);
    trigger_.watch(models::kClaimPrefix);
    trigger_.watch(kNamespaceRoot);
    trigger_.watch(kQuotaRoot);
    trigger_.watch("/registry/jobs/");
    trigger_.watch(models::kCronPrefix);
    trigger_.watch(models::kAutoscalers, [](const storage::WatchEvent& ev) {
        // A changing CPU reading alone must not wake every controller.
        if (ev.type != storage::WatchEventType::Modified || ev.previous.empty()) return true;
        return models::member_view(ev.json, "spec") != models::member_view(ev.previous, "spec") ||
               models::member_view(models::member_view(ev.json, "metadata"), "deletionTimestamp") !=
               models::member_view(models::member_view(ev.previous, "metadata"), "deletionTimestamp");
    });
    trigger_.watch(kBudgetPrefix);
    auto has_budget = [this](const storage::WatchEvent&) { return budgets_.load(); };
    trigger_.watch("/registry/deployments/", has_budget);
    trigger_.watch(models::kCheckpointPrefix, has_budget);
    trigger_.watch("/registry/pods/", [this](const storage::WatchEvent& ev) {
        return budgets_.load() || ev.json.find("\"DaemonSet\"") != std::string::npos ||
               ev.json.find("\"StatefulSet\"") != std::string::npos || ev.json.find("\"Job\"") != std::string::npos;
    });
    // DaemonSet eligibility and disruption reservations, excluding routine
    // heartbeats and changing firmware download progress.
    trigger_.watch_fields("/registry/nodes/", [](const models::JsonValue& node) {
        const models::JsonValue* meta = node.get("metadata");
        const models::JsonValue* labels = meta ? meta->get("labels") : nullptr;
        const auto* spec = node.get("spec");
        const auto* taints = spec ? spec->get("taints") : nullptr;
        return ReconcileTrigger::hash({labels ? labels->to_string() : std::string(), taints ? taints->to_string() : std::string(),
                                       models::firmware_update_pending(node) ? "updating" : ""});
    });
}

WorkloadController::~WorkloadController() {
    stop();
}

bool WorkloadController::start() {
    if (running_.load()) return true;
    running_.store(true);
    thread_ = std::make_unique<osal::Thread>();
    osal::Thread::Config tc;
    tc.name = "k32_workload";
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

void WorkloadController::stop() {
    if (!running_.load()) return;
    running_.store(false);
    trigger_.interrupt();
    if (thread_ && thread_->is_joinable()) {
        thread_->join();
        thread_.reset();
    }
}

void WorkloadController::task_entry(void* arg) {
    static_cast<WorkloadController*>(arg)->run_loop();
}

void WorkloadController::run_loop() {
    while (running_.load()) {
        try {
            if (trigger_.due(osal::System::get_uptime_ms())) reconcile();
        } catch (const std::exception& e) {
            std::printf("[WORKLOAD] pass skipped: %s\n", e.what());
        }
        osal::System::feed_watchdog();
        trigger_.wait(osal::System::get_uptime_ms(), cfg_.resync_interval_ms);
    }
}

void WorkloadController::record(const std::string& kind, const std::string& api, const std::string& name, const std::string& ns,
                                const std::string& uid, const char* reason, const std::string& message, bool warning) {
    api::EventSpec ev;
    ev.involved.kind = kind;
    ev.involved.name = name;
    ev.involved.namespace_name = ns;
    ev.involved.uid = uid;
    ev.involved.api_version = api;
    ev.reason = reason;
    ev.message = message;
    ev.warning = warning;
    ev.component = kind == "Job" ? "job-controller" : kind == "StatefulSet" ? "statefulset-controller" : "daemonset-controller";
    events_.record(ev);
}

bool WorkloadController::remove_pod(const PodView& pod) {
    return collect_resource(store_, pod.key, pod.version);
}

bool WorkloadController::delete_pod(const PodView& pod) {
    // Never delete a replacement or overwrite a newer status update.
    if (!pod.version || pod.terminating) return false;
    if (pod.node.empty() || pod.node == "<none>" || pod.phase == "Succeeded" || pod.phase == "Failed")
        return remove_pod(pod);

    uint64_t version = 0;
    std::string json, err;
    models::JsonValue doc;
    if (!store_.get_extended(pod.key, json, &version).ok() || version != pod.version ||
        !models::parse_json(json, doc, err)) return false;
    auto* meta = doc.get_mut("metadata");
    const auto* spec = doc.get("spec");
    if (!meta || !spec) return false;
    models::mark_deleting(*meta, models::pod_grace_period(spec));
    return store_.put_extended(pod.key, doc.to_string(), true, true, version).ok();
}

std::string WorkloadController::create_pod(const std::string& owner_kind, const std::string& owner_api, const std::string& owner_name,
                                           const std::string& owner_uid, const std::string& ns, const models::JsonValue& tmpl,
                                           const std::string& pin_node, const std::string& revision,
                                           int32_t index, int32_t failures, const models::StatefulSetPolicy* stateful,
                                           const std::string& claim_uid) {
    if (!tmpl.is_object()) return "";
    models::JsonValue pod = jobj();
    pod.set("kind", jstr("Pod"));
    pod.set("apiVersion", jstr("v1"));
    models::JsonValue pmeta = jobj();
    const models::JsonValue* tmeta = tmpl.get("metadata");
    if (tmeta && tmeta->is_object()) pmeta = *tmeta;
    const std::string hostname = index < 0 ? owner_name : owner_name + "-" + std::to_string(index);
    const std::string pod_name = stateful ? hostname : hostname + "-" + models::generate_uid().substr(0, 5);
    pmeta.set("name", jstr(pod_name));
    if (stateful) pmeta.remove("generateName");
    else pmeta.set("generateName", jstr(hostname + "-"));
    pmeta.set("namespace", jstr(ns));
    pmeta.set("uid", jstr(models::generate_uid()));
    std::string now = models::now_rfc3339();
    if (!now.empty()) pmeta.set("creationTimestamp", jstr(now));
    if (!revision.empty()) {
        models::JsonValue* labels = pmeta.get_mut("labels");
        if (!labels || !labels->is_object()) { pmeta.set("labels", jobj()); labels = pmeta.get_mut("labels"); }
        labels->set(kRevisionLabel, jstr(revision));
        if (stateful) {
            labels->set(models::kStatefulPodName, jstr(pod_name));
            labels->set(models::kPodIndex, jstr(std::to_string(index)));
        }
    }
    if (owner_kind == "Job") {
        auto* finalizers = pmeta.get_mut("finalizers");
        if (!finalizers || !finalizers->is_array()) {
            models::JsonValue list;
            list.type = models::JsonType::Array;
            pmeta.set("finalizers", std::move(list));
            finalizers = pmeta.get_mut("finalizers");
        }
        if (std::none_of(finalizers->arr_val.begin(), finalizers->arr_val.end(),
                         [](const auto& f) { return f.str_val == models::kJobTracking; }))
            finalizers->arr_val.push_back(jstr(models::kJobTracking));
        models::JsonValue* labels = pmeta.get_mut("labels");
        if (!labels || !labels->is_object()) { pmeta.set("labels", jobj()); labels = pmeta.get_mut("labels"); }
        labels->set("job-name", jstr(owner_name));
        labels->set("batch.kubernetes.io/job-name", jstr(owner_name));
        labels->set("controller-uid", jstr(owner_uid));
        labels->set("batch.kubernetes.io/controller-uid", jstr(owner_uid));
        if (index >= 0) {
            labels->set(models::kJobIndex, jstr(std::to_string(index)));
            if (!pmeta.get("annotations") || !pmeta.get("annotations")->is_object()) pmeta.set("annotations", jobj());
            auto* annotations = pmeta.get_mut("annotations");
            annotations->set(models::kJobIndex, jstr(std::to_string(index)));
            if (failures >= 0) annotations->set(models::kJobFailures, jstr(std::to_string(failures)));
        }
    }
    models::JsonValue refs;
    refs.type = models::JsonType::Array;
    models::JsonValue ref = jobj();
    ref.set("apiVersion", jstr(owner_api));
    ref.set("kind", jstr(owner_kind));
    ref.set("name", jstr(owner_name));
    ref.set("uid", jstr(owner_uid));
    ref.set("controller", jbool(true));
    ref.set("blockOwnerDeletion", jbool(true));
    refs.arr_val.push_back(std::move(ref));
    pmeta.set("ownerReferences", std::move(refs));
    pod.set("metadata", std::move(pmeta));

    models::JsonValue pspec = jobj();
    const models::JsonValue* tspec = tmpl.get("spec");
    if (tspec && tspec->is_object()) pspec = *tspec;
    pspec.remove("nodeName");
    if (index >= 0) {
        pspec.set("hostname", jstr(hostname));
        if (!stateful) expose_index(pspec);
    }
    if (stateful) {
        pspec.set("subdomain", jstr(stateful->service));
        if (!stateful->claim.empty()) {
            models::set_volume_annotation(pod, models::kClaimUid, claim_uid);
            auto source = jobj(), volume = jobj();
            source.set("claimName", jstr(stateful->claim + "-" + pod_name));
            volume.set("name", jstr(stateful->claim));
            volume.set("persistentVolumeClaim", std::move(source));
            if (!pspec.get("volumes") || !pspec.get("volumes")->is_array()) {
                models::JsonValue volumes;
                volumes.type = models::JsonType::Array;
                pspec.set("volumes", std::move(volumes));
            }
            pspec.get_mut("volumes")->arr_val.push_back(std::move(volume));
        }
    }
    if (!pin_node.empty()) {
        // The scheduler binds a DaemonSet pod to its node, and only when the
        // node has room for it
        models::JsonValue* sel = pspec.get_mut("nodeSelector");
        if (!sel || !sel->is_object()) { pspec.set("nodeSelector", jobj()); sel = pspec.get_mut("nodeSelector"); }
        sel->set(kHostnameLabel, jstr(pin_node));
    }
    // A DaemonSet pod tolerates a not-ready or unreachable node without a
    // limit; any other pod gets what the API server's admission adds (300 s)
    if (owner_kind == "DaemonSet") models::add_daemon_pod_tolerations(pspec);
    models::add_default_tolerations(pspec);
    pod.set("spec", std::move(pspec));
    models::JsonValue st = jobj();
    st.set("phase", jstr("Pending"));
    pod.set("status", std::move(st));

    const std::string key = "/registry/pods/" + ns + "/" + pod_name;
    auto created = create_admitted_pod(store_, scheduler_, key, std::move(pod));
    if (!created.ok()) {
        record(owner_kind, owner_api, owner_name, ns, owner_uid, "FailedCreate", "Could not create pod: " + created.message, true);
        trigger_.wake_at(osal::System::get_uptime_ms() + 5000);
        return "";
    }
    record(owner_kind, owner_api, owner_name, ns, owner_uid, "SuccessfulCreate", "Created pod: " + pod_name, false);
    return pod_name;
}

void WorkloadController::reconcile() {
    reconcile_at(osal::System::get_uptime_ms(), osal::System::get_unix_time_ms());
}

void WorkloadController::reconcile_at(uint64_t now_ms, uint64_t unix_ms) {
    passes_.fetch_add(1);
    if (reconcile_namespaces(store_)) trigger_.wake_at(now_ms + cfg_.reconcile_interval_ms);
    // ConfigMaps and Secrets do not normally wake the workload loop.
    // Bound the lag of their projected usage without watching every key.
    if (reconcile_quotas(store_)) trigger_.wake_at(now_ms + 3000);
    autoscaler_.reconcile(store_, cfg_.metrics.get(), events_, trigger_, now_ms, unix_ms);
    budgets_.store(reconcile_disruption_budgets(store_));
    CronJobPass cron(store_, events_, trigger_);
    cron.reconcile(now_ms, unix_ms);
    // Only parse the Pods managed by this loop.
    std::vector<PodView> pods;
    bool complete = true;
    auto read = store_.visit_versioned("/registry/pods/", [&](const std::string& key, const std::string& json, uint64_t version) {
        if (json.find("\"DaemonSet\"") == std::string::npos && json.find("\"Job\"") == std::string::npos &&
            json.find("\"StatefulSet\"") == std::string::npos) return true;
        models::JsonValue p;
        std::string err;
        if (!models::parse_json(json, p, err) || !p.is_object()) { complete = false; return false; }
        const models::JsonValue* meta = p.get("metadata");
        const models::JsonValue* refs = meta ? meta->get("ownerReferences") : nullptr;
        if (!refs || !refs->is_array()) return true;
        PodView v;
        for (const auto& r : refs->arr_val) {
            if (!r.get_bool("controller", true)) continue;
            std::string kind = r.get_string("kind", "");
            if (kind == "DaemonSet" || kind == "Job" || kind == "StatefulSet") {
                v.owner_kind = kind;
                v.owner_uid = r.get_string("uid");
                break;
            }
        }
        if (v.owner_kind.empty()) return true;
        v.key = key;
        v.version = version ? version : std::strtoull(meta->get_string("resourceVersion").c_str(), nullptr, 10);
        v.terminating = models::deleting(meta);
        const models::JsonValue* spec = p.get("spec");
        v.node = spec ? spec->get_string("nodeName", "") : "";
        const models::JsonValue* sel = spec ? spec->get("nodeSelector") : nullptr;
        v.target_node = sel ? sel->get_string(kHostnameLabel, "") : "";
        if (v.target_node.empty()) v.target_node = v.node;
        const models::JsonValue* st = p.get("status");
        v.phase = st ? st->get_string("phase", "") : "";
        if (v.terminating && v.owner_kind != "StatefulSet" && models::pod_stopped(p)) {
            // Retain only real Job results for accounting. A held record
            // cannot drain a board or occupy an unfinished Job index.
            if (v.owner_kind != "Job" || (v.phase != "Succeeded" && v.phase != "Failed")) return true;
            if (v.phase == "Failed" && !models::job_tracking(*meta)) {
                const auto reason = st->get_string("reason");
                if (reason == "Terminated" || reason == "NodeLost") return true;
            }
        }
        if (const auto* ready = models::pod_ready_condition(p)) {
            v.ready = true;
            if (v.owner_kind != "Job") v.ready_id = PodAvailability::identity(key, *meta, *ready, v.version);
        }
        if (v.owner_kind == "StatefulSet" && (v.phase == "Failed" || v.phase == "Succeeded"))
            v.tracked_uid = meta->get_string("uid");
        if (v.owner_kind == "Job") {
            if ((v.phase == "Succeeded" || v.phase == "Failed") && models::job_tracking(*meta)) {
                v.tracked_uid = meta->get_string("uid");
            }
            const auto* annotations = meta->get("annotations");
            v.index = index_annotation(annotations, models::kJobIndex, -1);
            v.index_failures = index_annotation(annotations, models::kJobFailures, 0);
            for (const auto* field : {"containerStatuses", "initContainerStatuses"}) {
                if (const auto* statuses = st ? st->get(field) : nullptr) {
                    for (const auto& c : statuses->arr_val)
                        v.restarts += std::clamp<int64_t>(c.get_int("restartCount"), 0, INT32_MAX);
                }
            }
        }
        const models::JsonValue* plabels = meta->get("labels");
        v.revision = plabels ? plabels->get_string(kRevisionLabel, "") : "";
        pods.push_back(std::move(v));
        return true;
    });

    if (!read.ok() || !complete) return;

    // Keep only keys between visits. Read one workload at a time, outside
    // the store lock, and skip garbage collection after an incomplete pass.
    std::set<std::string> live;
    for (const char* root : {"/registry/daemonsets/", models::kStatefulSets, "/registry/jobs/"}) {
        std::vector<std::string> keys;
        if (!store_.visit(root, [&](const std::string& key, const std::string&) {
            keys.push_back(key);
            return true;
        }).ok()) return;
        for (const auto& key : keys) {
            osal::Thread::yield();
            std::string json, err;
            uint64_t version = 0;
            models::JsonValue obj;
            if (!store_.get_extended(key, json, &version).ok() || !version ||
                !models::parse_json(json, obj, err) || !obj.get("metadata")) return;
            live.insert(obj.get("metadata")->get_string("uid"));
            if (models::deleting(obj.get("metadata"))) continue;
            if (std::string_view(root) == "/registry/daemonsets/") reconcile_daemonset(key, obj, version, pods, now_ms);
            else if (std::string_view(root) == models::kStatefulSets) reconcile_statefulset(key, obj, version, pods, now_ms);
            else if (cron.runnable(key, obj, version)) reconcile_job(key, obj, version, pods, now_ms, unix_ms);
        }
    }

    collect_controller_revisions(store_, live);
    availability_.finish_pass();
    for (auto it = pod_retries_.begin(); it != pod_retries_.end();) {
        if (!it->second.seen) it = pod_retries_.erase(it);
        else {
            it->second.seen = false;
            ++it;
        }
    }
    for (auto it = job_clocks_.begin(); it != job_clocks_.end();) {
        if (live.count(it->first)) ++it;
        else it = job_clocks_.erase(it);
    }
    for (const auto& p : pods) {
        if (p.owner_uid.empty() || live.count(p.owner_uid)) continue;
        if (p.owner_kind == "Job" && p.terminating && !p.tracked_uid.empty()) {
            release_job_result(p);
            continue;
        }
        delete_pod(p);
    }
}

void WorkloadController::reconcile_daemonset(const std::string& key, models::JsonValue& ds, uint64_t version,
                                             std::vector<PodView>& pods, uint64_t now_ms) {
    const bool defaulted = models::default_daemonset(ds);
    models::DaemonSetPolicy policy;
    if (!models::daemonset_policy(ds, policy).empty()) return;
    std::string err;
    const models::JsonValue* meta = ds.get("metadata");
    const models::JsonValue* spec = ds.get("spec");
    const models::JsonValue* tmpl = spec ? spec->get("template") : nullptr;
    if (!meta || !tmpl || !tmpl->is_object()) return;
    const std::string name = meta->get_string("name", "");
    const std::string ns = meta->get_string("namespace", "default");
    const std::string uid = meta->get_string("uid", "");
    if (name.empty() || uid.empty()) return;
    const models::JsonValue* tspec = tmpl->get("spec");
    if (!tspec) return;
    models::JsonValue effective = jobj();
    if (const auto* t = tspec->get("tolerations")) effective.set("tolerations", *t);
    models::add_daemon_pod_tolerations(effective);

    struct Board {
        const PodView* current{nullptr};
        const PodView* previous{nullptr};
        bool draining{false};
        bool retrying{false};
    };
    std::map<std::string, Board> boards;
    std::set<std::string> keep_existing;
    const auto pinned = tspec->get_string("nodeName");
    bool complete = true;
    const auto read = store_.visit("/registry/nodes/", [&](const std::string&, const std::string& json) {
        models::JsonValue n;
        if (!models::parse_json(json, n, err) || !n.is_object()) { complete = false; return false; }
        const auto* nmeta = n.get("metadata");
        const auto nname = nmeta ? nmeta->get_string("name") : "";
        if (nname.empty() || (!pinned.empty() && pinned != nname) || !models::matches_node_selector(*tspec, n)) return true;
        const auto* taint = models::match_taints(effective, n).blocking;
        if (!taint) boards.try_emplace(nname);
        else if (taint->get_string("effect") == "NoSchedule") keep_existing.insert(nname);
        return true;
    });
    if (!read.ok() || !complete) return;

    std::set<std::string> in_use;
    for (const auto& p : pods) {
        if (p.owner_kind == "DaemonSet" && p.owner_uid == uid && !p.revision.empty()) in_use.insert(p.revision);
    }
    std::string revision;
    auto saved = record_controller_revision(store_, ds, "DaemonSet", policy.history_limit, in_use, revision);
    if (!saved.ok()) {
        record("DaemonSet", "apps/v1", name, ns, uid, "FailedCreate",
               "Could not record ControllerRevision: " + saved.message, true);
        trigger_.wake_at(now_ms + 5000);
        return;
    }
    const int64_t desired = static_cast<int64_t>(boards.size());
    const auto max_surge = policy.surge.count(desired, true);
    const auto max_unavailable = policy.unavailable.count(desired, true);
    const auto retire = [&](const PodView& pod) {
        if (!delete_pod(pod)) return false;
        record("DaemonSet", "apps/v1", name, ns, uid, "SuccessfulDelete",
               "Deleted pod: " + pod.key.substr(pod.key.rfind('/') + 1), false);
        return true;
    };
    const auto launch = [&](const std::string& node) {
        return !create_pod("DaemonSet", "apps/v1", name, uid, ns, *tmpl, node, revision).empty();
    };
    const auto rank = [](const PodView& p) {
        return p.available ? 3 : p.ready ? 2 : !p.node.empty() && p.node != "<none>" ? 1 : 0;
    };
    std::set<std::string> misplaced;
    for (auto& p : pods) {
        if (p.owner_kind != "DaemonSet" || p.owner_uid != uid) continue;
        auto it = boards.find(p.target_node);
        if (it == boards.end()) {
            if (p.terminating) continue;
            if (!p.node.empty() && p.node != "<none>") misplaced.insert(p.node);
            if (!keep_existing.count(p.target_node)) retire(p);
            continue;
        }
        Board& board = it->second;
        if (p.terminating) {
            board.draining = true;
            continue;
        }
        const bool current = p.revision == revision;
        if (p.phase == "Failed" || p.phase == "Succeeded") {
            // A terminal Pod cannot recover in place. Keep the failure and
            // its logs visible through backoff instead of churning flash.
            if (current && p.phase == "Failed") {
                auto& retry = pod_retries_[ReconcileTrigger::hash({uid, p.target_node, revision})];
                const auto token = ReconcileTrigger::hash({p.key});
                if (retry.failed_pod != token) {
                    retry.failed_pod = token;
                    retry.due_ms = now_ms + retry.delay_ms;
                    retry.delay_ms = std::min<uint32_t>(retry.delay_ms * 2, 300000);
                }
                if (now_ms < retry.due_ms) {
                    board.retrying = true;
                    trigger_.wake_at(retry.due_ms);
                    continue;
                }
            }
            retire(p);
            board.draining = true;
            continue;
        }
        if (p.ready && p.node == p.target_node)
            p.available = availability_.available(p.ready_id, now_ms, policy.min_ready_ms, trigger_);
        // A new template can arrive during a surge. Keep the best serving
        // copy of the previous revision, independent of Pod name order.
        const PodView*& slot = current ? board.current : board.previous;
        const PodView* candidate = &p;
        if (!slot) slot = candidate;
        else {
            if (rank(*candidate) > rank(*slot)) std::swap(slot, candidate);
            retire(*candidate);
            board.draining = true;
        }
    }

    int64_t scheduled = 0, ready = 0, updated = 0, available = 0, surging = 0;
    for (const auto& [node, board] : boards) {
        const auto* fresh = board.current;
        const auto* old = board.previous;
        // Status counts boards, including during overlap. An in-flight
        // handoff cannot satisfy kubectl rollout status on the last board.
        if ((fresh && fresh->node == node) || (old && old->node == node)) ++scheduled;
        if ((fresh && fresh->ready && fresh->node == node) || (old && old->ready && old->node == node)) ++ready;
        if ((fresh && fresh->available) || (old && old->available)) ++available;
        if (fresh && fresh->node == node && !old && !board.draining) ++updated;
        if (!pod_retries_.empty() && !(fresh && fresh->available)) {
            auto retry = pod_retries_.find(ReconcileTrigger::hash({uid, node, revision}));
            if (retry != pod_retries_.end()) retry->second.seen = true;
        }
        if (!fresh && !old) {
            if (!board.draining && !board.retrying) launch(node);
            continue;
        }
        if (board.draining || board.retrying) {
            // A terminating copy still consumes RAM and peripheral claims.
            ++surging;
            continue;
        }
        if (!fresh || !old) continue;
        ++surging;
        if (!max_surge || policy.on_delete) {
            // Policy changed mid-handoff. Keep the healthy Pod.
            retire(rank(*old) > rank(*fresh) ? *fresh : *old);
        } else if (fresh->available || !old->ready) {
            retire(*old);
        }
    }

    // Reserve capacity for all existing pairs before starting another.
    // A board that has already lost readiness costs no availability.
    int64_t unavailable = desired - available;
    if (!policy.on_delete) {
        for (const auto& [node, board] : boards) {
            const auto* old = board.previous;
            if (!old || board.current || board.draining || board.retrying) continue;
            if (max_surge) {
                if ((!old->ready || surging < max_surge) && launch(node)) ++surging;
            } else if (!old->ready) {
                retire(*old);
            } else if (old->available && unavailable < max_unavailable && retire(*old)) {
                ++unavailable;
            }
        }
    }

    models::JsonValue status = jobj();
    status.set("observedGeneration", jnum(static_cast<double>(meta->get_int("generation", 1))));
    status.set("desiredNumberScheduled", jnum(static_cast<double>(desired)));
    status.set("currentNumberScheduled", jnum(static_cast<double>(scheduled)));
    status.set("updatedNumberScheduled", jnum(static_cast<double>(updated)));
    status.set("numberMisscheduled", jnum(static_cast<double>(misplaced.size())));
    status.set("numberReady", jnum(static_cast<double>(ready)));
    status.set("numberAvailable", jnum(static_cast<double>(available)));
    if (desired > available) status.set("numberUnavailable", jnum(static_cast<double>(desired - available)));
    const models::JsonValue* prev = ds.get("status");
    if (defaulted || !prev || prev->to_string() != status.to_string()) {
        ds.set("status", std::move(status));
        store_.put_extended(key, ds.to_string(), true, true, version);
    }
}

} // namespace kube32::controller
