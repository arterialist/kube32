#include "controller/workload_controller.hpp"
#include "controller/disruption_budget.hpp"
#include "models/availability.hpp"
#include "models/firmware.hpp"
#include "models/migration.hpp"
#include "models/kube_models.hpp"
#include "models/tolerations.hpp"
#include "models/placement.hpp"
#include "runtime/wasm_runtime.hpp"
#include "osal/system.hpp"

#include <algorithm>
#include <cstdlib>
#include <iostream>
#include <map>
#include <set>

namespace kube32::controller {

static models::JsonValue jstr(const std::string& v) { return models::JsonValue{models::JsonType::String, false, 0, v, {}, {}}; }
static models::JsonValue jnum(double v) { return models::JsonValue{models::JsonType::Number, false, v, "", {}, {}}; }
static models::JsonValue jbool(bool v) { return models::JsonValue{models::JsonType::Boolean, v, 0, "", {}, {}}; }
static models::JsonValue jobj() { models::JsonValue o; o.type = models::JsonType::Object; return o; }

static const char* const kHostnameLabel = "kubernetes.io/hostname";
static const char* const kRevisionLabel = "controller-revision-hash";

// Revision of a DaemonSet's pod template (FNV-1a, kube's no-vowel alphabet)
static std::string template_revision(const std::string& template_json) {
    uint32_t h = 2166136261u;
    for (unsigned char c : template_json) { h ^= c; h *= 16777619u; }
    static const char* alphabet = "bcdfghjklmnpqrstvwxz2456789";
    std::string out;
    for (int i = 0; i < 10; ++i) { out += alphabet[h % 27]; h /= 27; if (h == 0) h = 2166136261u ^ static_cast<uint32_t>(i); }
    return out;
}

// One pod as the controllers need it, parsed once per pass.
struct WorkloadController::PodView {
    std::string key;
    uint64_t version{0};
    std::string owner_kind;
    std::string owner_uid;
    std::string node;          // spec.nodeName ("" while unbound)
    std::string target_node;   // the node a DaemonSet pod is meant for
    std::string phase;
    std::string revision;      // controller-revision-hash label
    bool terminating{false};
    bool ready{false};
};

WorkloadController::WorkloadController(storage::Store& store, scheduler::Scheduler* scheduler, WorkloadControllerConfig cfg)
    : store_(store), scheduler_(scheduler), cfg_(cfg), events_(store, 64),
      trigger_(store, ReconcileTriggerConfig{cfg.reconcile_interval_ms, cfg.resync_interval_ms}) {
    trigger_.watch("/registry/daemonsets/");
    trigger_.watch("/registry/jobs/");
    trigger_.watch(kBudgetPrefix);
    auto has_budget = [this](const storage::WatchEvent&) { return budgets_.load(); };
    trigger_.watch("/registry/deployments/", has_budget);
    trigger_.watch(models::kCheckpointPrefix, has_budget);
    trigger_.watch("/registry/pods/", [this](const storage::WatchEvent& ev) {
        return budgets_.load() || ev.json.find("\"DaemonSet\"") != std::string::npos || ev.json.find("\"Job\"") != std::string::npos;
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
            std::cout << "[WORKLOAD] pass skipped: " << e.what() << std::endl;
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
    ev.component = (kind == "Job") ? "job-controller" : "daemonset-controller";
    events_.record(ev);
}

bool WorkloadController::delete_pod(const PodView& pod) {
    // Never delete a replacement or overwrite a newer status update.
    if (!pod.version || pod.terminating) return false;
    const std::string now = models::now_rfc3339();
    if (pod.node.empty() || pod.node == "<none>" || pod.phase == "Succeeded" || pod.phase == "Failed" || now.empty())
        return store_.remove(pod.key, pod.version).ok();

    uint64_t version = 0;
    std::string json, err;
    models::JsonValue doc;
    if (!store_.get_extended(pod.key, json, &version).ok() || version != pod.version ||
        !models::parse_json(json, doc, err)) return false;
    auto* meta = doc.get_mut("metadata");
    const auto* spec = doc.get("spec");
    if (!meta || !spec) return false;
    meta->set("deletionTimestamp", jstr(now));
    meta->set("deletionGracePeriodSeconds", jnum(spec->get_int("terminationGracePeriodSeconds", 30)));
    return store_.put_extended(pod.key, doc.to_string(), true, true, version).ok();
}

std::string WorkloadController::create_pod(const std::string& owner_kind, const std::string& owner_api, const std::string& owner_name,
                                           const std::string& owner_uid, const std::string& ns, const std::string& template_json,
                                           const std::string& pin_node, const std::string& revision) {
    models::JsonValue tmpl;
    std::string err;
    if (!models::parse_json(template_json, tmpl, err) || !tmpl.is_object()) return "";
    models::JsonValue pod = jobj();
    pod.set("kind", jstr("Pod"));
    pod.set("apiVersion", jstr("v1"));
    models::JsonValue pmeta = jobj();
    const models::JsonValue* tmeta = tmpl.get("metadata");
    if (tmeta && tmeta->is_object()) pmeta = *tmeta;
    const std::string pod_name = owner_name + "-" + models::generate_uid().substr(0, 5);
    pmeta.set("name", jstr(pod_name));
    pmeta.set("generateName", jstr(owner_name + "-"));
    pmeta.set("namespace", jstr(ns));
    pmeta.set("uid", jstr(models::generate_uid()));
    std::string now = models::now_rfc3339();
    if (!now.empty()) pmeta.set("creationTimestamp", jstr(now));
    if (!revision.empty()) {
        models::JsonValue* labels = pmeta.get_mut("labels");
        if (!labels || !labels->is_object()) { pmeta.set("labels", jobj()); labels = pmeta.get_mut("labels"); }
        labels->set(kRevisionLabel, jstr(revision));
    }
    if (owner_kind == "Job") {
        models::JsonValue* labels = pmeta.get_mut("labels");
        if (!labels || !labels->is_object()) { pmeta.set("labels", jobj()); labels = pmeta.get_mut("labels"); }
        labels->set("job-name", jstr(owner_name));
        labels->set("batch.kubernetes.io/job-name", jstr(owner_name));
        labels->set("controller-uid", jstr(owner_uid));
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
    runtime::set_pod_overhead(pod);   // as the API server's admission does for a created pod
    models::JsonValue st = jobj();
    st.set("phase", jstr("Pending"));
    pod.set("status", std::move(st));

    std::string pod_json = pod.to_string();
    const std::string key = "/registry/pods/" + ns + "/" + pod_name;
    auto created = scheduler_ ? scheduler_->create_pod(key, pod_json) : store_.put(key, pod_json, false);
    if (!created.ok()) {
        record(owner_kind, owner_api, owner_name, ns, owner_uid, "FailedCreate", "Could not create pod: " + created.message, true);
        trigger_.wake_at(osal::System::get_uptime_ms() + 5000);
        return "";
    }
    record(owner_kind, owner_api, owner_name, ns, owner_uid, "SuccessfulCreate", "Created pod: " + pod_name, false);
    return pod_name;
}

void WorkloadController::reconcile() {
    passes_.fetch_add(1);
    budgets_.store(reconcile_disruption_budgets(store_));
    // Pods a DaemonSet or a Job owns, read in place: only they are parsed and copied
    std::vector<PodView> pods;
    bool complete = true;
    auto read = store_.visit_versioned("/registry/pods/", [&](const std::string& key, const std::string& json, uint64_t version) {
        if (json.find("\"DaemonSet\"") == std::string::npos && json.find("\"Job\"") == std::string::npos) return true;
        models::JsonValue p;
        std::string err;
        if (!models::parse_json(json, p, err) || !p.is_object()) { complete = false; return false; }
        const models::JsonValue* meta = p.get("metadata");
        const models::JsonValue* refs = meta ? meta->get("ownerReferences") : nullptr;
        if (!refs || !refs->is_array()) return true;
        PodView v;
        for (const auto& r : refs->arr_val) {
            std::string kind = r.get_string("kind", "");
            if (kind == "DaemonSet" || kind == "Job") { v.owner_kind = kind; v.owner_uid = r.get_string("uid", ""); break; }
        }
        if (v.owner_kind.empty()) return true;
        v.key = key;
        v.version = version ? version : std::strtoull(meta->get_string("resourceVersion").c_str(), nullptr, 10);
        v.terminating = !meta->get_string("deletionTimestamp", "").empty();
        const models::JsonValue* spec = p.get("spec");
        v.node = spec ? spec->get_string("nodeName", "") : "";
        const models::JsonValue* sel = spec ? spec->get("nodeSelector") : nullptr;
        v.target_node = sel ? sel->get_string(kHostnameLabel, "") : "";
        if (v.target_node.empty()) v.target_node = v.node;
        const models::JsonValue* st = p.get("status");
        v.phase = st ? st->get_string("phase", "") : "";
        v.ready = models::pod_ready_condition(p) != nullptr;
        const models::JsonValue* plabels = meta->get("labels");
        v.revision = plabels ? plabels->get_string(kRevisionLabel, "") : "";
        pods.push_back(std::move(v));
        return true;
    });

    if (!read.ok() || !complete) return;

    // Keep only keys between visits. Read one workload at a time, outside
    // the store lock, and skip garbage collection after an incomplete pass.
    std::set<std::string> live;
    for (bool daemon : {true, false}) {
        std::vector<std::string> keys;
        if (!store_.visit(daemon ? "/registry/daemonsets/" : "/registry/jobs/", [&](const std::string& key, const std::string&) {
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
            if (daemon) reconcile_daemonset(key, obj, version, pods);
            else reconcile_job(key, obj, version, pods);
        }
    }

    for (const auto& p : pods) {
        if (p.terminating || p.owner_uid.empty() || live.count(p.owner_uid)) continue;
        delete_pod(p);
    }
}

void WorkloadController::reconcile_daemonset(const std::string& key, models::JsonValue& ds, uint64_t version,
                                             const std::vector<PodView>& pods) {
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

    std::set<std::string> eligible, keep_existing;
    bool complete = true;
    const auto read = store_.visit("/registry/nodes/", [&](const std::string&, const std::string& json) {
        models::JsonValue n;
        if (!models::parse_json(json, n, err) || !n.is_object()) { complete = false; return false; }
        const auto* nmeta = n.get("metadata");
        const auto nname = nmeta ? nmeta->get_string("name") : "";
        if (nname.empty() || !models::matches_node_selector(*tspec, n)) return true;
        const auto* taint = models::match_taints(effective, n).blocking;
        if (!taint) eligible.insert(nname);
        else if (taint->get_string("effect") == "NoSchedule") keep_existing.insert(nname);
        return true;
    });
    if (!read.ok() || !complete) return;

    const std::string revision = template_revision(tmpl->to_string());
    std::map<std::string, std::vector<const PodView*>> by_node;
    std::set<std::string> draining;   // nodes where a pod of this DaemonSet is still terminating
    for (const auto& p : pods) {
        if (p.owner_kind != "DaemonSet" || p.owner_uid != uid) continue;
        if (p.terminating) { draining.insert(p.target_node); continue; }
        by_node[p.target_node].push_back(&p);
    }

    int64_t scheduled = 0, ready = 0, misscheduled = 0, updated = 0, unavailable = 0;
    std::vector<const PodView*> stale;
    for (const auto& node : eligible) {
        auto it = by_node.find(node);
        if (it == by_node.end() || it->second.empty()) {
            // The replacement waits until the old pod has left the node
            if (!draining.count(node)) create_pod("DaemonSet", "apps/v1", name, uid, ns, tmpl->to_string(), node, revision);
            ++unavailable;
            continue;
        }
        // One pod per node: keep the first, remove duplicates
        for (size_t k = 1; k < it->second.size(); ++k) {
            if (!delete_pod(*it->second[k])) continue;
            record("DaemonSet", "apps/v1", name, ns, uid, "SuccessfulDelete", "Deleted pod: " + it->second[k]->key.substr(it->second[k]->key.rfind('/') + 1), false);
        }
        const PodView* p = it->second.front();
        if (p->node == node) ++scheduled;
        if (p->ready) ++ready; else ++unavailable;
        if (p->revision == revision) ++updated; else stale.push_back(p);
    }
    for (const auto& entry : by_node) {
        if (eligible.count(entry.first)) continue;
        for (const PodView* p : entry.second) {
            if (!p->node.empty()) ++misscheduled;
            if (keep_existing.count(entry.first) || !delete_pod(*p)) continue;
            record("DaemonSet", "apps/v1", name, ns, uid, "SuccessfulDelete", "Deleted pod: " + p->key.substr(p->key.rfind('/') + 1), false);
        }
    }

    // Rolling update: replace pods of an older template while at most
    // maxUnavailable (default 1) nodes are without a ready pod; OnDelete
    // leaves them to the user
    const models::JsonValue* strategy = spec->get("updateStrategy");
    const std::string stype = strategy ? strategy->get_string("type", "RollingUpdate") : "RollingUpdate";
    if (stype != "OnDelete" && !stale.empty()) {
        int64_t max_unavailable = 1;
        const models::JsonValue* ru = strategy ? strategy->get("rollingUpdate") : nullptr;
        const models::JsonValue* mu = ru ? ru->get("maxUnavailable") : nullptr;
        if (mu && mu->is_string() && !mu->str_val.empty() && mu->str_val.back() == '%') {
            const int64_t pct = std::atoi(mu->str_val.c_str());
            max_unavailable = (static_cast<int64_t>(eligible.size()) * pct + 99) / 100;
        } else if (mu && !mu->is_string()) {
            max_unavailable = ru->get_int("maxUnavailable", 1);
        }
        if (max_unavailable < 1) max_unavailable = 1;
        // Pods that are not ready go first: replacing them costs no availability
        std::stable_sort(stale.begin(), stale.end(), [](const PodView* a, const PodView* b) { return !a->ready && b->ready; });
        for (const PodView* p : stale) {
            if (p->ready && unavailable >= max_unavailable) break;
            if (!delete_pod(*p)) break;
            record("DaemonSet", "apps/v1", name, ns, uid, "SuccessfulDelete",
                   "Deleted pod: " + p->key.substr(p->key.rfind('/') + 1) + " (template updated)", false);
            if (p->ready) ++unavailable;
        }
    }

    const int64_t desired = static_cast<int64_t>(eligible.size());
    models::JsonValue status = jobj();
    status.set("observedGeneration", jnum(static_cast<double>(meta->get_int("generation", 1))));
    status.set("desiredNumberScheduled", jnum(static_cast<double>(desired)));
    status.set("currentNumberScheduled", jnum(static_cast<double>(scheduled)));
    status.set("updatedNumberScheduled", jnum(static_cast<double>(updated)));
    status.set("numberMisscheduled", jnum(static_cast<double>(misscheduled)));
    status.set("numberReady", jnum(static_cast<double>(ready)));
    status.set("numberAvailable", jnum(static_cast<double>(ready)));
    if (desired > ready) status.set("numberUnavailable", jnum(static_cast<double>(desired - ready)));
    const models::JsonValue* prev = ds.get("status");
    if (!prev || prev->to_string() != status.to_string()) {
        ds.set("status", std::move(status));
        store_.put_extended(key, ds.to_string(), true, true, version);
    }
}

void WorkloadController::reconcile_job(const std::string& key, models::JsonValue& job, uint64_t version,
                                       const std::vector<PodView>& pods) {
    std::string err;
    const models::JsonValue* meta = job.get("metadata");
    const models::JsonValue* spec = job.get("spec");
    const models::JsonValue* tmpl = spec ? spec->get("template") : nullptr;
    if (!meta || !tmpl || !tmpl->is_object()) return;
    const std::string name = meta->get_string("name", "");
    const std::string ns = meta->get_string("namespace", "default");
    const std::string uid = meta->get_string("uid", "");
    if (name.empty() || uid.empty()) return;
    int64_t completions = spec->get_int("completions", 1);
    int64_t parallelism = spec->get_int("parallelism", 1);
    int64_t backoff_limit = spec->get_int("backoffLimit", 6);
    if (completions < 1) completions = 1;
    if (parallelism < 0) parallelism = 0;

    std::vector<const PodView*> active;
    int64_t succeeded = 0, failed = 0, ready = 0;
    for (const auto& p : pods) {
        if (p.owner_kind != "Job" || p.owner_uid != uid) continue;
        if (p.phase == "Succeeded") ++succeeded;
        else if (p.phase == "Failed") ++failed;
        else if (!p.terminating) {
            active.push_back(&p);
            if (p.ready) ++ready;
        }
    }

    const models::JsonValue* prev = job.get("status");
    models::JsonValue status = jobj();
    if (prev && prev->is_object()) status = *prev;
    auto finished_as = [&](const char* type) {
        const models::JsonValue* conds = status.get("conditions");
        if (!conds || !conds->is_array()) return false;
        for (const auto& c : conds->arr_val) {
            if (c.get_string("type", "") == type && c.get_string("status", "") == "True") return true;
        }
        return false;
    };
    const std::string now = models::now_rfc3339();
    auto add_condition = [&](const char* type, const char* reason, const std::string& message) {
        models::JsonValue conds;
        conds.type = models::JsonType::Array;
        const models::JsonValue* old = status.get("conditions");
        if (old && old->is_array()) conds = *old;
        models::JsonValue c = jobj();
        c.set("type", jstr(type));
        c.set("status", jstr("True"));
        c.set("reason", jstr(reason));
        c.set("message", jstr(message));
        if (!now.empty()) { c.set("lastProbeTime", jstr(now)); c.set("lastTransitionTime", jstr(now)); }
        conds.arr_val.push_back(std::move(c));
        status.set("conditions", std::move(conds));
    };

    bool done = finished_as("Complete") || finished_as("Failed");
    if (!done) {
        if (!status.get("startTime") && !now.empty()) status.set("startTime", jstr(now));
        if (succeeded >= completions) {
            add_condition("Complete", "CompletionsReached", "Reached expected number of succeeded pods");
            if (!now.empty()) status.set("completionTime", jstr(now));
            record("Job", "batch/v1", name, ns, uid, "Completed", "Job completed", false);
            done = true;
        } else if (failed > backoff_limit) {
            add_condition("Failed", "BackoffLimitExceeded", "Job has reached the specified backoff limit");
            record("Job", "batch/v1", name, ns, uid, "BackoffLimitExceeded", "Job has reached the specified backoff limit", true);
            for (const PodView* p : active) delete_pod(*p);
            active.clear();
            ready = 0;
            done = true;
        } else {
            int64_t want = std::min(parallelism, completions - succeeded);
            for (int64_t n = static_cast<int64_t>(active.size()); n < want; ++n) {
                if (create_pod("Job", "batch/v1", name, uid, ns, tmpl->to_string(), "", "").empty()) break;
            }
        }
    }

    int64_t active_now = static_cast<int64_t>(active.size());
    if (!done) {
        // Pods created above are active too
        active_now = 0;
        store_.visit("/registry/pods/" + ns + "/", [&](const std::string&, const std::string& pj) {
            if (pj.find(uid) == std::string::npos) return true;
            models::JsonValue p;
            if (!models::parse_json(pj, p, err) || !p.is_object() || !models::has_owner(p, "Job", uid)) return true;
            const models::JsonValue* st = p.get("status");
            std::string phase = st ? st->get_string("phase", "") : "";
            const models::JsonValue* pm = p.get("metadata");
            bool terminating = pm && !pm->get_string("deletionTimestamp", "").empty();
            if (phase != "Succeeded" && phase != "Failed" && !terminating) ++active_now;
            return true;
        });
    }
    status.set("active", jnum(static_cast<double>(active_now)));
    status.set("ready", jnum(static_cast<double>(ready)));
    status.set("succeeded", jnum(static_cast<double>(succeeded)));
    status.set("failed", jnum(static_cast<double>(failed)));
    if (!prev || prev->to_string() != status.to_string()) {
        job.set("status", std::move(status));
        store_.put_extended(key, job.to_string(), true, true, version);
    }
}

} // namespace kube32::controller
