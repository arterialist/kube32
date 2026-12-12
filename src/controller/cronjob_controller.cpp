#include "controller/cronjob_controller.hpp"
#include "controller/finalization.hpp"
#include "models/job.hpp"
#include "osal/thread.hpp"

#include <algorithm>
#include <vector>

namespace kube32::controller {
namespace {
using models::JsonType;
using models::JsonValue;

JsonValue text(const std::string& s) { return {JsonType::String, false, 0, s, {}, {}}; }
JsonValue object() { JsonValue v; v.type = JsonType::Object; return v; }
JsonValue array() { JsonValue v; v.type = JsonType::Array; return v; }

uint64_t time_field(const JsonValue* obj, const char* key) {
    uint64_t result = 0;
    return obj && models::parse_rfc3339(obj->get_string(key), result) ? result : 0;
}

const JsonValue* cron_owner(const JsonValue& meta) {
    const auto* refs = meta.get("ownerReferences");
    if (refs) for (const auto& r : refs->arr_val) {
        if (r.get_bool("controller") && r.get_string("kind") == "CronJob" && r.get_string("apiVersion") == "batch/v1")
            return &r;
    }
    return nullptr;
}

struct Child {
    std::string name, uid;
    uint64_t version{0};
    uint64_t finished{0};
    bool terminal{false};
    bool success{false};
};

JsonValue reference(const Child& job, const std::string& ns) {
    JsonValue ref = object();
    ref.set("apiVersion", text("batch/v1"));
    ref.set("kind", text("Job"));
    ref.set("name", text(job.name));
    ref.set("namespace", text(ns));
    ref.set("uid", text(job.uid));
    return ref;
}

std::string job_name(const std::string& parent, uint64_t scheduled) {
    return parent + "-" + std::to_string(scheduled / 60000);
}

// Copy only the template fields a CronJob controls. A client-supplied UID,
// selector or owner reference must never become the child's identity.
std::string make_job(const JsonValue& tmpl, const api::EventRef& parent, uint64_t scheduled, uint64_t now,
                     const Child& child, std::string& raw) {
    auto meta = object();
    meta.set("name", text(child.name));
    meta.set("uid", text(child.uid));
    meta.set("namespace", text(parent.namespace_name));
    meta.set("creationTimestamp", text(models::format_rfc3339(now)));
    if (const auto* custom = tmpl.get("metadata")) {
        for (const auto* key : {"labels", "annotations"})
            if (const auto* value = custom->get(key)) meta.set(key, *value);
    }
    if (!meta.get("annotations")) meta.set("annotations", object());
    meta.get_mut("annotations")->set(models::kCronScheduled, text(models::format_rfc3339(scheduled)));
    auto owner = object();
    owner.set("apiVersion", text("batch/v1"));
    owner.set("kind", text("CronJob"));
    owner.set("name", text(parent.name));
    owner.set("uid", text(parent.uid));
    for (const auto* key : {"controller", "blockOwnerDeletion"})
        owner.set(key, JsonValue{JsonType::Boolean, true, 0, "", {}, {}});
    auto refs = array();
    refs.arr_val.push_back(std::move(owner));
    meta.set("ownerReferences", std::move(refs));
    auto job = object();
    job.set("apiVersion", text("batch/v1"));
    job.set("kind", text("Job"));
    job.set("metadata", std::move(meta));
    job.set("spec", *tmpl.get("spec"));
    if (auto why = models::prepare_job(job); !why.empty()) return why;
    raw = job.to_string();
    return {};
}
} // namespace

osal::Mutex& cronjob_mutex() {
    static osal::Mutex mutex;
    return mutex;
}

void CronJobPass::reconcile(uint64_t now_ms, uint64_t unix_ms) {
    listed_ = store_.visit(models::kCronPrefix, [&](const std::string& key, const std::string&) {
        parents_.try_emplace(key);
        return true;
    }).ok();
    if (!listed_) {
        trigger_.wake_at(now_ms + 1000);
        return;
    }
    for (auto& [key, parent] : parents_) {
        osal::Thread::yield();
        osal::LockGuard guard(cronjob_mutex());
        uint64_t version = 0;
        std::string raw, err;
        JsonValue doc;
        if (store_.get_extended(key, raw, &version).ok() && version && models::parse_json(raw, doc, err) && doc.get("metadata")) {
            parent.uid = doc.get("metadata")->get_string("uid");
            if (models::deleting(doc.get("metadata"))) continue;
            if (!parent.uid.empty()) parent.ready = reconcile_one(key, doc, version, now_ms, unix_ms);
        }
        if (!parent.ready) trigger_.wake_at(now_ms + 1000);
    }
}

bool CronJobPass::runnable(const std::string& key, const JsonValue& job, uint64_t version) {
    const auto* meta = job.get("metadata");
    const auto* owner = meta ? cron_owner(*meta) : nullptr;
    if (!owner) return true;
    if (!listed_) return false;
    const auto uid = owner->get_string("uid");
    const auto parent_key = models::kCronPrefix + meta->get_string("namespace") + "/" + owner->get_string("name");
    auto it = parents_.find(parent_key);
    if (it != parents_.end() && it->second.uid == uid) return it->second.ready;
    // The owner may have been created after this pass began. Verify the
    // current UID, including a same-name recreation, before collecting Jobs.
    std::string raw, err;
    JsonValue current;
    const auto read = store_.get(parent_key, raw);
    if (read.ok()) {
        if (!models::parse_json(raw, current, err) || !current.get("metadata") ||
            current.get("metadata")->get_string("uid") == uid) return false;
    } else if (read.code != storage::StatusCode::NotFound) return false;
    if (version && !uid.empty() && !owner->get_string("name").empty()) collect_resource(store_, key, version);
    return false;
}

bool CronJobPass::reconcile_one(const std::string& key, JsonValue& doc, uint64_t version, uint64_t now_ms, uint64_t unix_ms) {
    models::CronJobPolicy policy;
    if (!policy.parse(doc).empty()) return false;
    const auto* tmpl = doc.get("spec")->get("jobTemplate");
    if (!tmpl || !tmpl->get("spec")) return false;
    auto* meta = doc.get_mut("metadata");
    const auto ns = meta->get_string("namespace"), name = meta->get_string("name"), uid = meta->get_string("uid");
    const api::EventRef parent{"CronJob", name, ns, uid, "batch/v1"};
    const std::string prefix = "/registry/jobs/" + ns + "/";
    const auto event = [&](const char* reason, const std::string& message, bool warning = false) {
        api::EventSpec e;
        e.involved = parent;
        e.component = "cronjob-controller";
        e.reason = reason;
        e.message = message;
        e.warning = warning;
        events_.record(e);
    };
    const auto* previous = doc.get("status");
    const uint64_t recorded = time_field(previous, "lastScheduleTime");
    uint64_t last = recorded;
    uint64_t succeeded = time_field(previous, "lastSuccessfulTime");
    std::vector<Child> active, history;
    bool complete = true;
    bool unstarted = false;
    auto scan = store_.visit_versioned(prefix, [&](const std::string& path, const std::string& raw, uint64_t rev) {
        if (raw.find(uid) == std::string::npos) return true;
        JsonValue job;
        std::string err;
        if (!models::parse_json(raw, job, err) || !job.get("metadata")) return complete = false;
        const auto& m = *job.get("metadata");
        const auto* ref = cron_owner(m);
        if (!ref || ref->get_string("uid") != uid || ref->get_string("name") != name) return true;
        Child child{m.get_string("name"), m.get_string("uid"), rev};
        if (child.name.empty() || child.uid.empty() || path != prefix + child.name) return complete = false;
        const auto scheduled = time_field(m.get("annotations"), models::kCronScheduled);
        // A reboot can leave a committed Job but no corresponding parent
        // status. A manual instantiation must not move the schedule cursor.
        if (scheduled && child.name == job_name(name, scheduled)) last = std::max(last, scheduled);
        const auto* status = job.get("status");
        const auto* conditions = status ? status->get("conditions") : nullptr;
        if (conditions) for (const auto& condition : conditions->arr_val) {
            if (condition.get_string("status") != "True") continue;
            const auto type = condition.get_string("type");
            if (type != "Complete" && type != "Failed") continue;
            child.terminal = true;
            child.success = type == "Complete";
            child.finished = time_field(status, "completionTime");
            if (!child.finished) child.finished = time_field(&condition, "lastTransitionTime");
            if (child.success) succeeded = std::max(succeeded, child.finished);
            if (!child.finished) child.finished = time_field(&m, "creationTimestamp");
            break;
        }
        if (!status) unstarted = true;
        (child.terminal ? history : active).push_back(std::move(child));
        return true;
    });
    if (!scan.ok() || !complete) return false;
    // The previous attempt may have published a Job in RAM but failed
    // to sync it. Preserve the same write order on this path as on create.
    if (last > recorded && !store_.commit().ok()) return false;

    bool changed = false;
    uint64_t due = 0;
    bool many = false;
    if (models::CronSchedule::clock_supported(unix_ms)) {
        // Objects from an earlier boot without a timestamp have no reliable
        // history. Start the schedule when a usable clock is first observed.
        uint64_t since = time_field(meta, "creationTimestamp");
        if (!since && !last) {
            since = unix_ms;
            meta->set("creationTimestamp", text(models::format_rfc3339(since)));
            changed = true;
        }
        if (!policy.suspended) {
            since = std::max(since, last);
            if (policy.deadline_ms >= 0 && unix_ms > static_cast<uint64_t>(policy.deadline_ms))
                since = std::max(since, unix_ms - static_cast<uint64_t>(policy.deadline_ms) - 1);
            due = policy.schedule.latest(since, unix_ms, many);
            trigger_.wake_at(now_ms + 60000 - unix_ms % 60000);
        }
    } else if (!policy.suspended) {
        if (!previous) event("WaitingForClock", "Waiting for a synchronized wall clock before starting Jobs", true);
        trigger_.wake_at(now_ms + 5000);
    }

    if (due && (policy.concurrency != models::Concurrency::Forbid || active.empty())) {
        Child child{job_name(name, due), models::generate_uid()};
        const auto path = prefix + child.name;
        std::string body;
        const auto read = store_.get(path, body);
        if (read.ok()) {
            // A name collision must not cause Replace to cancel a working Job.
            event("FailedCreate", "Job " + child.name + " already exists", true);
        } else if (read.code != storage::StatusCode::NotFound) {
            return false;
        } else if (const auto why = make_job(*tmpl, parent, due, unix_ms, child, body); !why.empty()) {
            event("FailedCreate", why, true);
        } else {
            if (policy.concurrency == models::Concurrency::Replace) {
                for (const auto& old : active) {
                    if (!collect_resource(store_, prefix + old.name, old.version)) return false;
                }
                active.clear();
            }
            const auto result = store_.put_extended(path, body, false, true, 0, &child.version);
            if (result.ok()) {
                // Commit in this order. Recovery can reconstruct a missing
                // cursor from a Job, but cannot reconstruct a missing Job
                // after the parent has already advanced past that minute.
                if (!store_.commit().ok()) return false;
                last = due;
                if (many) event("TooManyMissedTimes", "Missed more than 100 starts, scheduling the latest one", true);
                event("SuccessfulCreate", "Created Job " + child.name);
                active.push_back(std::move(child));
                unstarted = true;
            } else {
                event("FailedCreate", result.message, true);
                trigger_.wake_at(now_ms + 5000);
            }
        }
    }

    std::sort(active.begin(), active.end(), [](const Child& a, const Child& b) { return a.name < b.name; });
    auto status = object(), refs = array();
    for (const auto& child : active) refs.arr_val.push_back(reference(child, ns));
    status.set("active", std::move(refs));
    if (last) status.set("lastScheduleTime", text(models::format_rfc3339(last)));
    if (succeeded) status.set("lastSuccessfulTime", text(models::format_rfc3339(succeeded)));
    if (!previous || !models::json_equal(*previous, status)) {
        doc.set("status", std::move(status));
        changed = true;
    }
    if (changed && !store_.put_extended(key, doc.to_string(), true, true, version).ok()) return false;

    std::sort(history.begin(), history.end(), [](const Child& a, const Child& b) {
        return a.finished == b.finished ? a.version > b.version : a.finished > b.finished;
    });
    uint32_t good = 0, bad = 0;
    bool synced = false;
    // A failed commit can leave a correct status visible in RAM. Retry
    // even on an unchanged pass before admitting Pods or pruning history.
    if (changed || unstarted) {
        if (!store_.commit().ok()) return false;
        synced = true;
    }
    for (const auto& old : history) {
        if (old.success ? ++good <= policy.success_history : ++bad <= policy.failure_history) continue;
        if (!synced && !store_.commit().ok()) return false;
        synced = true;
        if (!collect_resource(store_, prefix + old.name, old.version)) trigger_.wake_at(now_ms + 1000);
    }
    return true;
}

} // namespace kube32::controller
