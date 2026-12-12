#include "controller/workload_controller.hpp"
#include "models/job.hpp"

#include <algorithm>
#include <set>

namespace kube32::controller {
namespace {

using models::JsonValue;
using models::JsonType;

JsonValue text(const std::string& value) { return {JsonType::String, false, 0, value, {}, {}}; }
JsonValue number(int64_t value) { return {JsonType::Number, false, static_cast<double>(value), "", {}, {}}; }
JsonValue object() { JsonValue o; o.type = JsonType::Object; return o; }

bool decimal(std::string_view s, int32_t& value) {
    if (s.empty()) return false;
    int64_t n = 0;
    for (char c : s) {
        if (c < '0' || c > '9') return false;
        n = n * 10 + c - '0';
        if (n > INT32_MAX) return false;
    }
    value = static_cast<int32_t>(n);
    return true;
}

// Keep the API's compressed intervals. No loop, bitmap or allocation is
// proportional to spec.completions, even for a very large sparse Job.
class Indexes {
    std::map<int32_t, int32_t> ranges_;
    int64_t count_{0};

public:
    int64_t count() const { return count_; }

    bool restore(std::string_view s, int64_t limit) {
        while (!s.empty()) {
            const auto comma = s.find(',');
            const auto interval = s.substr(0, comma);
            const auto dash = interval.find('-');
            int32_t first, last;
            if (!decimal(interval.substr(0, dash), first)) return false;
            last = first;
            if (dash != std::string_view::npos && !decimal(interval.substr(dash + 1), last)) return false;
            if (last < first) return false;
            if (first < limit) add(first, static_cast<int32_t>(std::min<int64_t>(last, limit - 1)));
            if (comma == std::string_view::npos) break;
            s.remove_prefix(comma + 1);
            if (s.empty()) return false;
        }
        return true;
    }

    // Ranges end at most at INT32_MAX - 1 (the greatest possible index).
    void add(int32_t first, int32_t last) {
        auto it = ranges_.lower_bound(first);
        if (it != ranges_.begin() && std::prev(it)->second + 1 >= first) --it;
        while (it != ranges_.end() && it->first <= last + 1) {
            first = std::min(first, it->first);
            last = std::max(last, it->second);
            count_ -= it->second - it->first + 1;
            it = ranges_.erase(it);
        }
        ranges_.emplace_hint(it, first, last);
        count_ += last - first + 1;
    }

    int32_t next(int32_t candidate) const {
        auto it = ranges_.upper_bound(candidate);
        if (it == ranges_.begin()) return candidate;
        return std::max(candidate, std::prev(it)->second + 1);
    }

    bool contains(int32_t index) const { return next(index) != index; }

    std::string encode() const {
        std::string result;
        for (const auto& r : ranges_) {
            if (!result.empty()) result += ',';
            result += std::to_string(r.first);
            if (r.second != r.first) {
                result += r.second == r.first + 1 ? ',' : '-';
                result += std::to_string(r.second);
            }
        }
        return result;
    }
};

const JsonValue* condition(const JsonValue& status, const char* type) {
    if (const auto* conditions = status.get("conditions"))
        for (const auto& c : conditions->arr_val)
            if (c.get_string("type") == type && c.get_string("status") == "True") return &c;
    return nullptr;
}

void set_condition(JsonValue& status, const char* type, bool value, const std::string& reason,
                   const std::string& message, const std::string& now) {
    if (!status.get("conditions")) {
        JsonValue list;
        list.type = JsonType::Array;
        status.set("conditions", std::move(list));
    }
    auto& items = status.get_mut("conditions")->arr_val;
    auto it = std::find_if(items.begin(), items.end(), [&](const JsonValue& c) { return c.get_string("type") == type; });
    const char* state = value ? "True" : "False";
    if (it != items.end() && it->get_string("status") == state && it->get_string("reason") == reason) return;
    auto c = object();
    c.set("type", text(type));
    c.set("status", text(state));
    c.set("reason", text(reason));
    c.set("message", text(message));
    if (!now.empty()) {
        c.set("lastProbeTime", text(now));
        c.set("lastTransitionTime", text(now));
    }
    if (it == items.end()) items.push_back(std::move(c));
    else *it = std::move(c);
}

// The Kubernetes Job status stores only the UIDs between the two accounting
// writes. Never accumulate a history of all completed Pods in memory.
struct Uncounted {
    std::set<std::string> succeeded, failed;
    bool changed{false};

    void restore(const JsonValue& pending) {
        auto load = [&](const char* field, auto& dest) {
            if (const auto* list = pending.get(field))
                for (const auto& id : list->arr_val) if (!id.str_val.empty()) dest.insert(id.str_val);
        };
        load("succeeded", succeeded);
        load("failed", failed);
    }
    void add(bool success, const std::string& uid) {
        if ((success ? succeeded : failed).insert(uid).second) changed = true;
    }
    JsonValue encode() const {
        auto out = object();
        auto save = [&](const char* field, const auto& ids) {
            if (ids.empty()) return;
            JsonValue list;
            list.type = JsonType::Array;
            for (const auto& uid : ids) list.arr_val.push_back(text(uid));
            out.set(field, std::move(list));
        };
        save("succeeded", succeeded);
        save("failed", failed);
        return out;
    }
};

} // namespace

bool WorkloadController::release_job_result(const PodView& pod) {
    if (!pod.version || pod.tracked_uid.empty()) return false;
    if (pod.terminating) return remove_pod(pod);
    std::string json, err;
    uint64_t version = 0;
    JsonValue doc;
    if (!store_.get_extended(pod.key, json, &version).ok() || version != pod.version ||
        !models::parse_json(json, doc, err)) return false;
    auto* meta = doc.get_mut("metadata");
    if (!meta || meta->get_string("uid") != pod.tracked_uid || !models::job_tracking(*meta)) return false;
    auto& list = meta->get_mut("finalizers")->arr_val;
    list.erase(std::remove_if(list.begin(), list.end(), [](const JsonValue& v) {
        return v.str_val == models::kJobTracking;
    }), list.end());
    if (list.empty()) meta->remove("finalizers");
    return store_.put_extended(pod.key, doc.to_string(), true, true, version).ok();
}

void WorkloadController::reconcile_job(const std::string& key, JsonValue& job, uint64_t version,
                                       const std::vector<PodView>& pods, uint64_t now_ms, uint64_t unix_ms) {
    models::JobPolicy policy;
    const auto* meta = job.get("metadata");
    if (!meta || !models::job_policy(job, policy).empty()) return;
    const auto name = meta->get_string("name");
    const auto ns = meta->get_string("namespace", "default");
    const auto uid = meta->get_string("uid");
    if (name.empty() || uid.empty()) return;
    const auto* prev = job.get("status");
    JsonValue status = prev && prev->is_object() ? *prev : object();
    const std::string now = unix_ms ? models::format_rfc3339(unix_ms) : "";
    auto& clock = job_clocks_[uid];
    auto elapsed = [&](bool finished, const std::string& timestamp) {
        if (!clock.anchored || clock.finished != finished) {
            clock.anchored = true;
            clock.finished = finished;
            clock.anchor_ms = now_ms;
            uint64_t t;
            clock.carried_ms = unix_ms && models::parse_rfc3339(timestamp, t) && unix_ms > t ? unix_ms - t : 0;
        }
        return clock.carried_ms + (now_ms >= clock.anchor_ms ? now_ms - clock.anchor_ms : 0);
    };
    const std::string prefix = "/registry/pods/" + ns + "/";
    auto owned = [&](const PodView& p) {
        return p.owner_kind == "Job" && p.owner_uid == uid && p.key.compare(0, prefix.size(), prefix) == 0;
    };

    // Terminal conditions survive loss of Pod history, controller reboot,
    // and later edits to the TTL. CAS prevents deleting a replacement Job.
    const auto* terminal = condition(status, "Complete");
    if (!terminal) terminal = condition(status, "Failed");
    if (terminal) {
        // A Pod can finish concurrently with cancellation.
        for (const auto& p : pods) if (owned(p) && !p.tracked_uid.empty()) release_job_result(p);
        const uint64_t age = elapsed(true, terminal->get_string("lastTransitionTime", status.get_string("completionTime")));
        if (policy.ttl_seconds < 0) return;
        const uint64_t ttl = static_cast<uint64_t>(policy.ttl_seconds) * 1000;
        if (age < ttl) {
            trigger_.wake_at(now_ms + (ttl - age));
        } else if (store_.remove(key, version).ok()) {
            for (const auto& p : pods) if (owned(p) && !p.terminating) delete_pod(p);
            job_clocks_.erase(uid);
        } else {
            trigger_.wake_at(now_ms + cfg_.reconcile_interval_ms);
        }
        return;
    }

    const bool was_suspended = condition(status, "Suspended");
    const bool suspended = policy.suspended && !condition(status, "FailureTarget");
    uint64_t runtime_ms = 0;
    if (suspended) {
        status.remove("startTime");
        clock = JobClock{};
    } else {
        runtime_ms = elapsed(false, status.get_string("startTime"));
        if (unix_ms > runtime_ms && !status.get("startTime"))
            status.set("startTime", text(models::format_rfc3339(unix_ms - runtime_ms)));
    }
    if (suspended != was_suspended)
        set_condition(status, "Suspended", suspended, suspended ? "JobSuspended" : "JobResumed",
                      suspended ? "Job suspended" : "Job resumed", now);

    Indexes completed, exhausted;
    const bool per_index = policy.backoff_per_index >= 0;
    if (policy.indexed && !completed.restore(status.get_string("completedIndexes"), policy.completions)) return;
    if (per_index && !exhausted.restore(status.get_string("failedIndexes"), policy.completions)) return;

    const auto* ledger = prev ? prev->get("uncountedTerminatedPods") : nullptr;
    Uncounted pending;
    if (ledger) pending.restore(*ledger);
    const bool recovering = !pending.succeeded.empty() || !pending.failed.empty();
    const int64_t last_successes = prev ? prev->get_int("succeeded") : 0;
    int64_t succeeded = ledger ? last_successes : 0;
    int64_t failed = ledger ? prev->get_int("failed") : 0;
    int64_t restarts = 0, terminating = 0;
    std::vector<const PodView*> release;
    bool more = false;
    std::vector<const PodView*> active;
    std::set<int32_t> busy;
    struct Attempts {
        int64_t seen{0};
        int64_t latest{0};
        int64_t count() const { return std::max(seen, latest); }
    };
    std::map<int32_t, Attempts> failures;
    if (per_index) {
        // Each entry is index=attempts. The count travels with the Job in
        // the same durable write as uncountedTerminatedPods, before the
        // corresponding failed Pod can disappear.
        const auto saved = models::job_retries(job);
        std::string_view remaining(saved);
        while (!remaining.empty()) {
            const auto comma = remaining.find(',');
            const auto pair = remaining.substr(0, comma);
            const auto eq = pair.find('=');
            int32_t index, count;
            if (eq == std::string_view::npos || !decimal(pair.substr(0, eq), index) ||
                !decimal(pair.substr(eq + 1), count)) return;
            if (index < policy.completions) failures[index].latest = count;
            if (comma == std::string_view::npos) break;
            remaining.remove_prefix(comma + 1);
        }
    }
    for (const auto& p : pods) {
        if (!owned(p)) continue;
        const bool valid = !policy.indexed || (p.index >= 0 && p.index < policy.completions);
        if (!p.tracked_uid.empty()) {
            constexpr size_t kResultsPerPass = 16;
            // Finish a persisted batch before admitting new results. Otherwise
            // a previously staged UID late in scan order could be counted
            // while its Pod still has a finalizer, then counted again.
            if (recovering ? !pending.succeeded.count(p.tracked_uid) && !pending.failed.count(p.tracked_uid)
                           : release.size() >= kResultsPerPass) {
                more = true;
                continue;
            }
            release.push_back(&p);
            if (valid && !recovering) pending.add(p.phase == "Succeeded", p.tracked_uid);
        }
        if (p.phase == "Succeeded") {
            // Migrate results from releases that predate Job tracking.
            if (!ledger && !policy.indexed && p.tracked_uid.empty()) ++succeeded;
            if (policy.indexed && valid && !exhausted.contains(p.index)) completed.add(p.index, p.index);
        } else if (p.phase == "Failed") {
            if (!valid) continue;
            if (!ledger && p.tracked_uid.empty()) ++failed;
            if (per_index) {
                auto& n = failures[p.index];
                ++n.seen;
                n.latest = std::max(n.latest, static_cast<int64_t>(p.index_failures) + 1);
            }
        } else if (p.terminating) {
            ++terminating;
            if (policy.indexed) busy.insert(p.index);
        } else {
            active.push_back(&p);
            if (valid && policy.on_failure) restarts += p.restarts;
        }
    }

    bool retries_changed = false;
    if (per_index) {
        std::string attempts;
        for (const auto& [index, n] : failures) {
            if (completed.contains(index) || exhausted.contains(index)) continue;
            if (n.count() > policy.backoff_per_index) {
                exhausted.add(index, index);
                continue;
            }
            if (!attempts.empty()) attempts += ',';
            attempts += std::to_string(index) + "=" + std::to_string(n.count());
        }
        for (auto it = clock.retries.begin(); it != clock.retries.end();) {
            if (it->first >= policy.completions || completed.contains(it->first) || exhausted.contains(it->first))
                it = clock.retries.erase(it);
            else ++it;
        }
        retries_changed = models::set_job_retries(job, attempts);
        status.set("failedIndexes", text(exhausted.encode()));
    }
    if (policy.indexed) {
        succeeded = completed.count();
        status.set("completedIndexes", text(completed.encode()));
    }

    // Journal order matters on a power cut: record the UIDs, then release
    // their finalizers, then fold those UIDs into the counters. The next
    // controller can finish any interrupted step without counting twice.
    auto retry = [&] { trigger_.wake_at(now_ms + cfg_.reconcile_interval_ms); };
    if (pending.changed) {
        auto staged = status;
        staged.set("uncountedTerminatedPods", pending.encode());
        if (!policy.indexed) staged.set("succeeded", number(succeeded));
        staged.set("failed", number(failed));
        job.set("status", std::move(staged));
        prev = job.get("status");
        uint64_t written = 0;
        if (!store_.put_extended(key, job.to_string(), true, true, version, &written).ok() || !written) return retry();
        version = written;
    }
    if (!release.empty() || !pending.succeeded.empty() || !pending.failed.empty()) {
        if (!store_.commit().ok()) return retry();
        for (const auto* p : release) if (!release_job_result(*p)) return retry();
        if (!release.empty() && !store_.commit().ok()) return retry();
        if (!policy.indexed) succeeded += static_cast<int64_t>(pending.succeeded.size());
        failed += static_cast<int64_t>(pending.failed.size());
    }
    status.set("uncountedTerminatedPods", object());
    if (more) {
        status.set("succeeded", number(succeeded));
        status.set("failed", number(failed));
        job.set("status", std::move(status));
        store_.put_extended(key, job.to_string(), true, true, version);
        return retry();
    }

    const bool queue = policy.completions < 0;
    const bool reached = queue ? succeeded > 0 && active.empty() : succeeded >= policy.completions;
    std::string reason, message;
    if (const auto* target = condition(status, "FailureTarget")) {
        reason = target->get_string("reason");
        message = target->get_string("message");
    } else if (!suspended) {
        if (failed > policy.backoff_limit || (restarts > 0 && restarts >= policy.backoff_limit)) {
            reason = "BackoffLimitExceeded";
            message = "Job has reached the specified backoff limit";
        } else if (policy.deadline_ms && runtime_ms >= policy.deadline_ms) {
            reason = "DeadlineExceeded";
            message = "Job exceeded its active deadline";
        } else if (policy.max_failed_indexes >= 0 && exhausted.count() > policy.max_failed_indexes) {
            reason = "MaxFailedIndexesExceeded";
            message = "Job exceeded its limit of failed indexes";
        } else if (per_index && exhausted.count() && succeeded + exhausted.count() >= policy.completions) {
            reason = "FailedIndexes";
            message = "Some indexes exhausted their retries";
        } else if (policy.deadline_ms) {
            trigger_.wake_at(now_ms + (policy.deadline_ms - runtime_ms));
        }
    }
    const bool failing = !reason.empty();
    const bool stopping = failing || reached || suspended;
    if (failing) set_condition(status, "FailureTarget", true, reason, message, now);

    // A work queue stops launching new Pods as soon as one worker succeeds.
    // Let workers already holding tasks drain. A terminating Pod still owns
    // its slot, board resources and completion index.
    int64_t want = stopping ? 0 : policy.parallelism;
    if (!queue) want = std::min(want, policy.completions - succeeded - exhausted.count());
    if (policy.indexed) {
        std::sort(active.begin(), active.end(), [](const PodView* a, const PodView* b) {
            return a->index != b->index ? a->index < b->index : a->ready > b->ready;
        });
    }
    int64_t running = 0, ready = 0;
    for (const auto* p : active) {
        const bool redundant = policy.indexed && (p->index < 0 || p->index >= policy.completions ||
            completed.contains(p->index) || exhausted.contains(p->index) || !busy.insert(p->index).second);
        if (redundant || running >= want) {
            if (delete_pod(*p)) {
                if (!p->node.empty() && p->node != "<none>" && unix_ms) ++terminating;
                continue;
            }
            trigger_.wake_at(now_ms + cfg_.reconcile_interval_ms);
        }
        ++running;
        if (p->ready) ++ready;
    }

    // Back off a failing index without delaying unrelated work. Sleep on
    // the existing controller trigger instead of polling the object store.
    auto delayed = [&](int32_t index, int64_t failures_so_far) {
        if (!failures_so_far) return false;
        auto& retry = clock.retries[index];
        if (failures_so_far > retry.failures) {
            retry.streak = std::min<int64_t>(7, retry.streak + failures_so_far - retry.failures);
            retry.failures = failures_so_far;
            retry.due_ms = now_ms + std::min<int64_t>(600000, 10000LL << (retry.streak - 1));
        } else if (!per_index && succeeded > last_successes) {
            retry.streak = 0;
            retry.due_ms = 0;
        }
        if (now_ms >= retry.due_ms) return false;
        trigger_.wake_at(retry.due_ms);
        return true;
    };
    if (!stopping && !(queue && succeeded) && (per_index || !delayed(-1, failed))) {
        // Keep a large manifest from monopolizing the shared controller task.
        constexpr int kCreatesPerPass = 8;
        int32_t candidate = 0;
        for (int n = 0; n < kCreatesPerPass && running + terminating < want; ++n) {
            int32_t index = -1, attempts = -1;
            if (policy.indexed) {
                while (candidate < policy.completions) {
                    const auto next = exhausted.next(completed.next(candidate));
                    if (next != candidate) { candidate = next; continue; }
                    const auto i = candidate++;
                    if (busy.count(i)) continue;
                    if (per_index) {
                        const auto it = failures.find(i);
                        attempts = it == failures.end() ? 0 : static_cast<int32_t>(it->second.count());
                        if (delayed(i, attempts)) continue;
                    }
                    index = i;
                    break;
                }
                if (index < 0) break;
            }
            if (create_pod("Job", "batch/v1", name, uid, ns, *job.get("spec")->get("template"), "", "", index, attempts).empty()) break;
            ++running;
        }
    }

    status.set("active", number(running));
    status.set("ready", number(ready));
    status.set("terminating", number(terminating));
    status.set("succeeded", number(succeeded));
    status.set("failed", number(failed));
    const bool done = (failing || (reached && !suspended)) && running == 0 && terminating == 0;
    if (done) {
        if (per_index) models::set_job_retries(job, "");
        if (failing) set_condition(status, "Failed", true, reason, message, now);
        else {
            set_condition(status, "Complete", true, "CompletionsReached", "Job completed", now);
            if (!now.empty()) status.set("completionTime", text(now));
        }
    }
    if (!retries_changed && prev && prev->to_string() == status.to_string()) return;
    job.set("status", std::move(status));
    if (!store_.put_extended(key, job.to_string(), true, true, version).ok()) {
        trigger_.wake_at(now_ms + cfg_.reconcile_interval_ms);
        return;
    }
    if (suspended != was_suspended)
        record("Job", "batch/v1", name, ns, uid, suspended ? "Suspended" : "Resumed", suspended ? "Job suspended" : "Job resumed", false);
    if (done) {
        clock = JobClock{};
        elapsed(true, now);
        if (policy.ttl_seconds >= 0) trigger_.wake_at(now_ms + static_cast<uint64_t>(policy.ttl_seconds) * 1000);
        record("Job", "batch/v1", name, ns, uid, failing ? reason.c_str() : "Completed", failing ? message : "Job completed", failing);
    }
}

} // namespace kube32::controller
