#include "controller/autoscaler.hpp"
#include "models/availability.hpp"
#include "models/deployment.hpp"
#include "models/json_view.hpp"
#include "models/resources.hpp"

#include <algorithm>
#include <cmath>

namespace kube32::controller {
namespace {
using models::AutoscalerPolicy;
using models::JsonType;
using models::JsonValue;
using models::ScalingDirection;

constexpr uint32_t kPeriodMs = 15000;

JsonValue object() { return JsonValue(JsonType::Object); }
JsonValue array() { return JsonValue(JsonType::Array); }
JsonValue text(std::string_view s) { return models::jstr(s); }
JsonValue number(int64_t n) { return models::jnum(static_cast<double>(n)); }

bool controlled_by(const JsonValue& meta, const std::string& uid, const std::string& kind) {
    if (kind == "Deployment") {
        // Deployment Pods carry both the controlling ReplicaSet and the
        // Deployment UID, including during a rolling update.
        const auto* owner = models::deployment_owner(meta);
        return owner && owner->get_string("uid") == uid;
    }
    if (const auto* refs = meta.get("ownerReferences")) {
        for (const auto& ref : refs->items())
            if (ref.get_bool("controller") && ref.get_string("kind") == kind &&
                ref.get_string("apiVersion") == "apps/v1" && ref.get_string("uid") == uid) return true;
    }
    return false;
}

struct Totals {
    double usage{0};       // nanocores or bytes, never a sum of percentages
    double requests{0};    // same units, only Pods with a valid reading
    double reserved{0};    // also includes pending and unmeasured Pods
    int32_t samples{0};
    bool missing_request{false};

    void observe(const models::ResourceTarget& metric, const JsonValue& container, const api::ContainerUsage* sample) {
        double request = 0;
        if (metric.utilization) {
            request = metric.cpu ? models::container_cpu(container).request * 1000000.0
                                 : static_cast<double>(models::container_memory(container).request);
            if (!request) missing_request = true;
            reserved += request;
        }
        if (!sample || !(metric.cpu ? sample->has_cpu : sample->has_memory)) return;
        requests += request;
        usage += metric.cpu ? sample->cpu_nanocores : sample->memory_bytes;
        ++samples;
    }

    // Return -1 if this metric cannot be evaluated. Never substitute zero
    // usage for a board we cannot hear when deciding whether to shrink.
    int32_t recommend(const models::ResourceTarget& metric, const AutoscalerPolicy& policy, int32_t current,
                      int32_t active, JsonValue& readings) const {
        if (!samples || missing_request) return -1;
        auto value = object(), resource = object(), reading = object();
        const auto average = static_cast<uint64_t>(usage / samples);
        value.set("averageValue", text(metric.cpu ? api::MetricsRegistry::quantity_cpu(average)
                                                  : api::MetricsRegistry::quantity_memory(average)));
        if (metric.utilization)
            value.set("averageUtilization", number(static_cast<int32_t>(std::min<double>(INT32_MAX, 100 * usage / requests))));
        resource.set("name", text(metric.name()));
        resource.set("current", std::move(value));
        reading.set("type", text("Resource"));
        reading.set("resource", std::move(resource));
        readings.mutable_items().push_back(std::move(reading));

        // A pending Pod contributes its request but no load to a growth
        // decision. Allow for replicas the workload hasn't created yet too.
        const double population = std::max(current, active);
        const double goal = metric.utilization ? metric.target * reserved * (population / active) / 100
                                               : metric.target * (metric.cpu ? 1000000.0 : 1.0) * population;
        const double ratio = usage / goal;
        if (ratio <= 1) {
            if (samples != active || active != current || ratio >= 1 - policy.down.tolerance_milli / 1000.0)
                return current;
        } else if (ratio <= 1 + policy.up.tolerance_milli / 1000.0) return current;
        return static_cast<int32_t>(std::min<double>(INT32_MAX, std::ceil(current * usage / goal)));
    }
};

// One scan per due HPA, regardless of the number of resource metrics.
// Examine ownership before decoding a Pod with unrelated inline data.
int32_t recommend(storage::Store& store, api::MetricsRegistry* registry, const std::string& ns,
                  const std::string& uid, const AutoscalerPolicy& policy, int32_t current,
                  JsonValue& readings, std::string& error) {
    Totals totals[2];   // at most one CPU and one memory metric
    int32_t active = 0;
    bool complete = true;
    auto read = store.visit("/registry/pods/" + ns + "/", [&](const std::string&, const std::string& raw) {
        const auto refs = models::member_view(models::member_view(raw, "metadata"), "ownerReferences");
        if (refs.find(uid) == refs.npos) return true;
        JsonValue pod;
        std::string err;
        if (!models::parse_json(raw, pod, err) || !pod.get("metadata")) return complete = false;
        const auto& meta = *pod.get("metadata");
        if (models::deleting(&meta) || !controlled_by(meta, uid, policy.kind)) return true;
        const auto* st = pod.get("status");
        const auto phase = st ? st->get_string("phase") : std::string();
        if (phase == "Failed" || phase == "Succeeded") return true;
        const auto* spec = pod.get("spec");
        const auto* containers = spec ? spec->get("containers") : nullptr;
        if (!containers || containers->items().size() != 1) return complete = false;
        const auto& container = containers->items().front();
        ++active;
        const auto name = meta.get_string("name");
        api::PodUsageSample sample;
        const api::ContainerUsage* usage = nullptr;
        if (registry && models::pod_ready_condition(pod) && registry->pod(ns, name, sample) &&
            sample.verified && sample.uid == meta.get_string("uid") && sample.node == spec->get_string("nodeName") &&
            sample.containers.size() == 1 && sample.containers.front().name == container.get_string("name", name)) {
            const auto* statuses = st->get("containerStatuses");
            const auto restarts = statuses && !statuses->items().empty() ? statuses->items().front().get_int("restartCount") : 0;
            if (sample.restart_count == restarts) usage = &sample.containers.front();
        }
        for (size_t i = 0; i < policy.metrics.size(); ++i) {
            const auto& metric = policy.metrics[i];
            totals[i].observe(metric, container, metric.cpu && !sample.window_ms ? nullptr : usage);
        }
        return true;
    });
    if (!read.ok() || !complete) {
        error = "Cannot read the target Pod roster";
        return current;
    }
    int32_t desired = -1;
    for (size_t i = 0; i < policy.metrics.size(); ++i) {
        const auto& metric = policy.metrics[i];
        const auto n = totals[i].recommend(metric, policy, current, active, readings);
        if (n < 0) {
            error = std::string(metric.name()) + (totals[i].missing_request ? " request missing from a target Pod"
                                                                            : " has no fresh sample from a Ready Pod");
        }
        desired = std::max(desired, n);
    }
    // A good metric may still require more capacity when another is absent.
    return !error.empty() && desired <= current ? current : desired;
}

struct Condition {
    bool value;
    const char* reason;
    std::string message;
};

void condition(JsonValue& conditions, const JsonValue* previous, const std::string& time,
               const char* type, const Condition& state) {
    auto entry = object();
    const char* status = state.value ? "True" : "False";
    entry.set("type", text(type));
    entry.set("status", text(status));
    entry.set("reason", text(state.reason));
    entry.set("message", text(state.message));
    auto since = time;
    const auto* old = previous ? previous->get("conditions") : nullptr;
    if (old) for (const auto& item : old->items()) {
        if (item.get_string("type") == type && item.get_string("status") == status)
            since = item.get_string("lastTransitionTime", time);
    }
    if (!since.empty()) entry.set("lastTransitionTime", text(since));
    conditions.mutable_items().push_back(std::move(entry));
}

} // namespace

void Autoscaler::State::expire(const AutoscalerPolicy& policy, uint64_t now) {
    uint32_t period = 0;
    for (const auto* direction : {&policy.up, &policy.down})
        for (const auto& rule : direction->policies) period = std::max(period, rule.period_ms);
    auto prune = [now](std::vector<Point>& points, uint32_t keep) {
        points.erase(points.begin(), std::find_if(points.begin(), points.end(),
            [&](const Point& p) { return now - p.at < keep; }));
    };
    prune(recommendations, std::max(policy.up.window_ms, policy.down.window_ms));
    prune(changes, period);
}

int32_t Autoscaler::State::stabilize(const AutoscalerPolicy& policy, uint64_t now, int32_t current, int32_t desired) {
    const auto window = desired > current ? policy.up.window_ms : policy.down.window_ms;
    int32_t result = desired;
    for (const auto& p : recommendations) {
        if (now - p.at >= window) continue;
        if (desired > current) result = std::max(current, std::min(result, p.value));
        else result = std::min(current, std::max(result, p.value));
    }
    if (policy.up.window_ms || policy.down.window_ms) {
        if (!recommendations.empty() && recommendations.back().value == desired) recommendations.back().at = now;
        else recommendations.push_back({now, desired});
    }
    return result;
}

int32_t Autoscaler::State::limit(const AutoscalerPolicy& policy, uint64_t now, int32_t current, int32_t desired) {
    if (current == desired) return current;
    const bool up = desired > current;
    const auto& direction = up ? policy.up : policy.down;
    if (direction.selection == ScalingDirection::Disabled) return current;

    // Reconstruct the replica count at the beginning of each rule's
    // sliding period, accounting for movement in either direction.
    const bool largest = direction.selection == ScalingDirection::Max;
    int64_t allowed = largest ? 0 : INT32_MAX;
    for (const auto& rule : direction.policies) {
        int64_t base = current;
        for (const auto& change : changes) if (now - change.at < rule.period_ms) base -= change.value;
        base = std::clamp<int64_t>(base, 0, INT32_MAX);
        const int64_t delta = rule.percent ? (base * rule.value + 99) / 100 : rule.value;
        const int64_t remaining = up ? base + delta - current : current - base + delta;
        allowed = largest ? std::max(allowed, remaining) : std::min(allowed, remaining);
    }
    allowed = std::max<int64_t>(0, allowed);
    return static_cast<int32_t>(up ? std::min<int64_t>(desired, current + allowed)
                                   : std::max<int64_t>(desired, current - allowed));
}

void Autoscaler::reconcile(storage::Store& store, api::MetricsRegistry* metrics, api::EventRecorder& events,
                           ReconcileTrigger& trigger, uint64_t now, uint64_t wall) {
    for (auto& entry : states_) entry.second.seen = false;
    bool complete = true;
    auto read = store.visit_versioned(models::kAutoscalers, [&](const std::string& key, const std::string& raw, uint64_t version) {
        auto& state = states_[key];
        if (!version || version != state.version) {
            JsonValue doc;
            std::string err;
            if (!models::parse_json(raw, doc, err) || !doc.get("metadata")) return complete = false;
            const auto* meta = doc.get("metadata");
            if (models::deleting(meta)) return true;
            AutoscalerPolicy policy;
            if (!models::autoscaler_policy(doc, policy).empty()) return true;
            auto uid = meta->get_string("uid");
            auto target = policy.target_key(meta->get_string("namespace", "default"));
            if (uid != state.uid || target != state.target) {
                state = State{};
                state.uid = std::move(uid);
                state.target = std::move(target);
            }
            state.version = version;
        }
        state.seen = true;
        return true;
    });
    if (!read.ok() || !complete) {
        trigger.wake_at(now + kPeriodMs);
        return;
    }
    std::map<std::string_view, size_t> owners;
    for (auto it = states_.begin(); it != states_.end();) {
        if (!it->second.seen) it = states_.erase(it);
        else { ++owners[it->second.target]; ++it; }
    }
    for (auto& [key, state] : states_) {
        const bool conflict = owners[state.target] > 1;
        if (state.due <= now || conflict != state.ambiguous) {
            state.ambiguous = conflict;
            state.due = now + kPeriodMs;
            evaluate(store, metrics, events, key, state, now, wall);
        }
        trigger.wake_at(state.due);
    }
}

void Autoscaler::evaluate(storage::Store& store, api::MetricsRegistry* metrics, api::EventRecorder& events,
                          const std::string& key, State& state, uint64_t now, uint64_t wall) {
    JsonValue doc, target;
    uint64_t version = 0, target_version = 0;
    std::string raw, err;
    AutoscalerPolicy policy;
    if (!store.get_extended(key, raw, &version).ok() || (state.version && version != state.version) ||
        !models::parse_json(raw, doc, err) || !doc.get("metadata") || models::deleting(doc.get("metadata")) ||
        !models::autoscaler_policy(doc, policy).empty()) return;
    const auto* meta = doc.get("metadata");
    const auto ns = meta->get_string("namespace", "default");
    if (state.uid.empty() || state.uid != meta->get_string("uid") || policy.target_key(ns) != state.target) return;
    const auto* previous = doc.get("status");
    auto status = object(), readings = array();
    const auto time = wall ? models::format_rfc3339(wall) : std::string();
    const auto reference = policy.kind + "/" + policy.name;
    status.set("observedGeneration", number(meta->get_int("generation", 1)));
    if (previous && previous->get("lastScaleTime")) status.set("lastScaleTime", *previous->get("lastScaleTime"));
    Condition able{false, "FailedGetScale", "Cannot read " + reference};
    Condition active{false, "FailedGetScale", "Waiting for the scale target"};
    Condition limited{false, "DesiredWithinRange", "No scaling limit applied"};
    int32_t current = 0, desired = 0;
    const bool found = store.get_extended(state.target, raw, &target_version).ok() &&
        models::parse_json(raw, target, err) && target.get("metadata") && !models::deleting(target.get("metadata")) &&
        (policy.kind != "ReplicaSet" || !models::managed_replica_set(target)) &&
        !target.get("metadata")->get_string("uid").empty() && target.get("spec") &&
        (!target.get("spec")->get("replicas") || models::valid_replica_count(*target.get("spec")->get("replicas")));
    if (found) {
        const auto uid = target.get("metadata")->get_string("uid");
        current = desired = static_cast<int32_t>(target.get("spec")->get_int("replicas", 1));
        if (state.target_uid != uid) {
            state.target_uid = uid;
            state.changes.clear();
            // Seed both stabilization windows on startup and target replacement.
            state.recommendations = {{now, current}};
        }
        state.expire(policy, now);
        able = {true, "ReadyForNewScale", "Read the current scale of " + reference};
        if (state.ambiguous) {
            active = {false, "AmbiguousTarget", "More than one autoscaler targets " + reference};
        } else if (!current) {
            state.recommendations.clear();
            state.changes.clear();
            state.target_uid.clear();
            active = {false, "ScalingDisabled", "The target replica count is zero"};
        } else if (current < policy.minimum || current > policy.maximum) {
            desired = std::clamp(current, policy.minimum, policy.maximum);
            state.recommendations = {{now, desired}};
            active = {false, "ScalingToRange", "Restoring the configured replica range"};
            limited = {true, current < policy.minimum ? "TooFewReplicas" : "TooManyReplicas", active.message};
        } else {
            std::string unavailable;
            auto proposal = recommend(store, metrics, ns, uid, policy, current, readings, unavailable);
            if (!unavailable.empty() && proposal == current)
                active = {false, "FailedGetResourceMetric", std::move(unavailable)};
            else active = {true, "ValidMetricFound", unavailable.empty() ? "Calculated a replica count from Pod usage"
                                                                       : "Scaling up despite missing data: " + unavailable};
            const auto stable = state.stabilize(policy, now, current, proposal);
            if (stable != proposal)
                able = {true, proposal > current ? "ScaleUpStabilized" : "ScaleDownStabilized",
                        "Using a recent recommendation inside the stabilization window"};
            const auto bounded = std::clamp(stable, policy.minimum, policy.maximum);
            desired = state.limit(policy, now, current, bounded);
            if (desired != bounded)
                limited = {true, bounded > current ? "ScaleUpLimit" : "ScaleDownLimit", "Scaling rate limited by spec.behavior"};
            else if (bounded != stable)
                limited = {true, stable < bounded ? "TooFewReplicas" : "TooManyReplicas", "Recommendation outside the replica range"};
        }
    }

    if (desired != current) {
        // Don't apply advice calculated for an HPA that has since been
        // changed or removed. The target's own revision guards the write.
        uint64_t latest = 0;
        if (!store.get_extended(key, raw, &latest).ok() || version != latest) return;
        std::string why;
        if (!models::set_workload_scale(target, desired, policy.kind == "StatefulSet", "horizontal-pod-autoscaler", why)) {
            const auto result = store.put_extended(state.target, target.to_string(), true, true, target_version);
            if (!result.ok()) why = result.message.empty() ? "Scale update failed" : result.message;
        }
        api::EventSpec event;
        event.involved = {models::kHpaKind, meta->get_string("name"), ns, state.uid, models::kHpaVersion};
        event.component = "horizontal-pod-autoscaler";
        if (why.empty()) {
            state.changes.push_back({now, desired - current});
            if (!time.empty()) status.set("lastScaleTime", text(time));
            else status.remove("lastScaleTime");
            able = {true, "SucceededRescale", "Scaled " + reference + " to " + std::to_string(desired) +
                    (desired == 1 ? " replica" : " replicas")};
            event.reason = "SuccessfulRescale";
        } else {
            able = {false, "FailedRescale", std::move(why)};
            event.reason = able.reason;
            event.warning = true;
            desired = current;
        }
        event.message = able.message;
        events.record(event);
    }

    auto conditions = array();
    condition(conditions, previous, time, "AbleToScale", able);
    condition(conditions, previous, time, "ScalingActive", active);
    condition(conditions, previous, time, "ScalingLimited", limited);
    status.set("conditions", std::move(conditions));
    status.set("currentReplicas", number(current));
    status.set("desiredReplicas", number(desired));
    status.set("currentMetrics", std::move(readings));
    if (previous && models::json_equal(*previous, status)) return;
    doc.set("status", std::move(status));
    uint64_t written = 0;
    if (store.put_extended(key, doc.to_string(), true, true, version, &written).ok()) state.version = written;
}

} // namespace kube32::controller
