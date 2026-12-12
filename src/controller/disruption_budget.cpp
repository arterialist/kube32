#include "controller/disruption_budget.hpp"

#include "models/availability.hpp"
#include "models/deployment.hpp"
#include "models/firmware.hpp"
#include "models/label_selector.hpp"
#include "models/migration.hpp"
#include "models/statefulset.hpp"

#include <algorithm>
#include <map>
#include <vector>

namespace kube32::controller {
namespace {

using models::JsonType;
using models::JsonValue;
using models::str_cat;

JsonValue number(int64_t n) { return {JsonType::Number, false, static_cast<double>(n), {}, {}, {}}; }
JsonValue text(const std::string& s) { return {JsonType::String, false, 0, s, {}, {}}; }

struct Counts {
    int64_t healthy{0};
    int64_t expected{0};
    int64_t desired{0};
    int64_t allowed{0};
    bool scale_known{true};
    bool already_moving{false};
    bool updating{false};
    int64_t healthy_on_node{0};
    bool unhealthy_on_node{false};
    bool moving_on_node{false};
    JsonValue disrupted;
};

// Do not charge a second voluntary disruption against availability a
// firmware assignment has already reserved. A Node may still be Ready
// while its worker downloads the image.
using Maintenance = std::vector<std::string>;
bool read_maintenance(storage::Store& store, Maintenance& nodes) {
    bool valid = true;
    auto read = store.visit("/registry/nodes/", [&](const std::string&, const std::string& raw) {
        if (raw.find("\"kube32.io/firmware\"") == std::string::npos && raw.find("\"Verifying\"") == std::string::npos) return true;
        JsonValue node;
        std::string err;
        if (!models::parse_json(raw, node, err) || !node.get("metadata")) return valid = false;
        if (models::firmware_update_pending(node)) nodes.push_back(node.get("metadata")->get_string("name"));
        return true;
    });
    return read.ok() && valid;
}

// Moves accepted by the eviction subresource stay Ready on the source
// board during a snapshot. Reserve that availability until rebind changes
// the UID or the fallback deletion marks the Pod terminating.
using Reservations = std::map<std::string, std::string>; // source UID -> accepted at
bool read_moves(storage::Store& store, const std::string& ns, Reservations& moves) {
    bool complete = true;
    auto result = store.visit(str_cat({models::kCheckpointPrefix, ns, "/"}), [&](const std::string&, const std::string& raw) {
        JsonValue ck;
        std::string err;
        if (!models::parse_json(raw, ck, err) || !ck.is_object()) return complete = false;
        const auto* meta = ck.get("metadata");
        const auto* labels = meta ? meta->get("labels") : nullptr;
        if (!labels || labels->get_string(models::kLabelTrigger) != "eviction") return true;
        const auto* st = ck.get("status");
        const auto phase = st ? st->get_string("phase") : "";
        if (!phase.empty() && phase != "Pending" && phase != "Saving" && phase != "Moving") return true;
        const auto* spec = ck.get("spec");
        if (!spec || spec->get_string("action") != "Move") return true;
        const auto uid = spec->get_string("podUID");
        if (!uid.empty()) moves.emplace(uid, meta->get_string("creationTimestamp"));
        return true;
    });
    return result.ok() && complete;
}

// Never use the number of currently running replicas as the denominator
// for a percentage. In particular that would shrink the budget as boards
// go offline. Read each scaling controller once, outside the Pod visit.
bool count(storage::Store& store, const std::string& ns, const JsonValue* selector,
           const models::DisruptionBudget& budget, Counts& out, const Maintenance& maintenance,
           const std::string& target_uid = {}, const std::string& target_node = {}) {
    Reservations moves;
    if (!read_moves(store, ns, moves)) return false;
    out.already_moving = !target_uid.empty() && moves.count(target_uid);
    std::map<std::string, std::string> owners; // UID -> store key
    bool complete = true;
    auto result = store.visit(str_cat({"/registry/pods/", ns, "/"}), [&](const std::string&, const std::string& raw) {
        JsonValue pod;
        std::string err;
        if (!models::parse_json(raw, pod, err) || !pod.get("metadata")) return complete = false;
        const auto& meta = *pod.get("metadata");
        if (!models::matches_labels(selector, meta.get("labels"))) return true;
        if (!budget.needs_scale()) ++out.expected;
        else {
            const auto* owner = models::deployment_owner(meta);
            const char* prefix = "/registry/deployments/";
            if (!owner) {
                const auto* refs = meta.get("ownerReferences");
                if (refs) for (const auto& ref : refs->arr_val) {
                    if (ref.get_bool("controller") && ref.get_string("apiVersion") == "apps/v1" &&
                        ref.get_string("kind") == "StatefulSet") {
                        prefix = models::kStatefulSets;
                        owner = &ref;
                        break;
                    }
                }
            }
            if (!owner || owner->get_string("uid").empty() || owner->get_string("name").empty()) out.scale_known = false;
            else owners.emplace(owner->get_string("uid"), str_cat({prefix, ns, "/", owner->get_string("name")}));
        }
        if (models::deleting(&meta)) return true;
        const auto* spec = pod.get("spec");
        const auto* board = spec ? spec->get("nodeName") : nullptr;
        const bool on_node = board && !target_node.empty() && board->str_val == target_node;
        auto move = moves.find(meta.get_string("uid"));
        if (move != moves.end()) {
            if (on_node) out.moving_on_node = true;
            if (!move->second.empty()) {
                out.disrupted.type = JsonType::Object;
                out.disrupted.set(meta.get_string("name"), text(move->second));
            }
        } else if (board && std::find(maintenance.begin(), maintenance.end(), board->str_val) != maintenance.end()) {
            if (!target_uid.empty() && target_uid == meta.get_string("uid")) out.updating = true;
        } else if (models::pod_ready_condition(pod)) {
            ++out.healthy;
            if (on_node) ++out.healthy_on_node;
        } else if (on_node) {
            const auto* st = pod.get("status");
            if (st && st->get_string("phase") == "Running") out.unhealthy_on_node = true;
        }
        return true;
    });
    if (!result.ok() || !complete) return false;
    for (const auto& [uid, key] : owners) {
        std::string raw, err;
        JsonValue workload;
        auto status = store.get(key, raw);
        if (status.code == storage::StatusCode::NotFound) { out.scale_known = false; break; }
        if (!status.ok() || !models::parse_json(raw, workload, err)) return false;
        const auto* meta = workload.get("metadata");
        const auto* spec = workload.get("spec");
        if (!meta || !spec || meta->get_string("uid") != uid) { out.scale_known = false; break; }
        const auto* replicas = spec->get("replicas");
        if (replicas && !replicas->is_null() && !models::valid_replica_count(*replicas)) return false;
        out.expected += spec->get_int("replicas", 1);
        if (out.expected > INT32_MAX) { out.scale_known = false; break; }
    }
    if (!out.scale_known) { out.expected = 0; return true; }
    const int64_t amount = budget.target.count(out.expected, true);
    out.desired = budget.maximum_unavailable ? std::max<int64_t>(0, out.expected - amount) : amount;
    if (out.expected > 0) out.allowed = std::max<int64_t>(0, out.healthy - out.desired);
    return true;
}

JsonValue budget_status(const JsonValue& budget, Counts& counts) {
    const auto gen = budget.get("metadata")->get_int("generation", 1);
    JsonValue st;
    st.type = JsonType::Object;
    st.set("observedGeneration", number(gen));
    st.set("expectedPods", number(counts.expected));
    st.set("currentHealthy", number(counts.healthy));
    st.set("desiredHealthy", number(counts.desired));
    st.set("disruptionsAllowed", number(counts.allowed));
    if (counts.disrupted.is_object()) st.set("disruptedPods", std::move(counts.disrupted));

    const std::string allowed = counts.allowed > 0 ? "True" : "False";
    const auto* prev = budget.get("status");
    const auto* conditions = prev ? prev->get("conditions") : nullptr;
    std::string transition;
    if (conditions) {
        for (const auto& c : conditions->arr_val) {
            if (c.get_string("type") == "DisruptionAllowed" && c.get_string("status") == allowed)
                transition = c.get_string("lastTransitionTime");
        }
    }
    if (transition.empty()) transition = models::now_rfc3339();
    JsonValue condition, list;
    condition.type = JsonType::Object;
    condition.set("type", text("DisruptionAllowed"));
    condition.set("status", text(allowed));
    condition.set("observedGeneration", number(gen));
    condition.set("reason", text(!counts.scale_known ? "SyncFailed" : counts.allowed ? "SufficientPods" : "InsufficientPods"));
    condition.set("message", text(counts.scale_known ? "" : "Cannot determine workload scale. Use an integer minAvailable for unmanaged Pods."));
    if (!transition.empty()) condition.set("lastTransitionTime", text(transition));
    list.type = JsonType::Array;
    list.arr_val.push_back(std::move(condition));
    st.set("conditions", std::move(list));
    return st;
}

} // namespace

osal::Mutex& disruption_mutex() {
    static osal::Mutex mutex;
    return mutex;
}

EvictionCheck check_eviction(storage::Store& store, const std::string& ns, const JsonValue& pod) {
    const auto& meta = *pod.get("metadata");
    const auto* st = pod.get("status");
    const auto phase = st ? st->get_string("phase") : "";
    if (models::deleting(&meta) || phase == "Pending" || phase == "Succeeded" || phase == "Failed")
        return {};

    JsonValue matched;
    bool overlap = false, complete = true;
    auto read = store.visit(str_cat({kBudgetPrefix, ns, "/"}), [&](const std::string&, const std::string& raw) {
        JsonValue doc;
        std::string err;
        if (!models::parse_json(raw, doc, err) || !doc.get("spec") || !doc.get("metadata")) return complete = false;
        if (!models::matches_labels(doc.get("spec")->get("selector"), meta.get("labels"))) return true;
        if (!matched.is_null()) { overlap = true; return false; }
        matched = std::move(doc);
        return true;
    });
    if (!read.ok() || !complete) return {EvictionCheck::Unavailable, "Cannot read PodDisruptionBudgets"};
    if (overlap) return {EvictionCheck::Overlap, "Cannot evict a Pod selected by multiple PodDisruptionBudgets"};
    if (matched.is_null()) return {};

    models::DisruptionBudget budget;
    Counts counts;
    Maintenance maintenance;
    if (!budget.parse(matched).empty() || !read_maintenance(store, maintenance) ||
        !count(store, ns, matched.get("spec")->get("selector"), budget, counts, maintenance, meta.get_string("uid")))
        return {EvictionCheck::Unavailable, "Cannot determine the number of healthy Pods"};
    if (counts.already_moving) return {EvictionCheck::InProgress, {}};
    if (counts.updating) return {EvictionCheck::Exhausted, "The Pod's node is updating firmware"};
    if (phase == "Running" && !models::pod_ready_condition(pod)) {
        if (budget.always_allow_unhealthy || (counts.scale_known && counts.healthy >= counts.desired)) return {};
    } else if (counts.allowed > 0) return {};

    const auto name = matched.get("metadata")->get_string("name");
    const auto why = counts.scale_known ?
        str_cat({std::to_string(counts.healthy), " healthy, ", std::to_string(counts.desired), " required"}) :
        "cannot determine Deployment scale, use integer minAvailable for unmanaged Pods";
    return {EvictionCheck::Exhausted, str_cat({"Cannot evict pod as it would violate the pod's disruption budget \"", name, "\" (", why, ")"})};
}

static bool budget_keys(storage::Store& store, std::vector<std::string>& keys) {
    return store.visit(kBudgetPrefix, [&](const std::string& key, const std::string&) {
        keys.push_back(key);
        return true;
    }).ok();
}

EvictionCheck check_node_disruption(storage::Store& store, const std::string& node) {
    std::vector<std::string> keys;
    Maintenance maintenance;
    if (!budget_keys(store, keys) || (!keys.empty() && !read_maintenance(store, maintenance)))
        return {EvictionCheck::Unavailable, "Cannot read PodDisruptionBudgets or Nodes"};
    for (const auto& key : keys) {
        JsonValue doc;
        std::string raw, err;
        models::DisruptionBudget budget;
        if (!store.get(key, raw).ok() || !models::parse_json(raw, doc, err) || !doc.get("metadata") || !budget.parse(doc).empty())
            return {EvictionCheck::Unavailable, "Cannot read PodDisruptionBudget " + key};
        const auto ns = doc.get("metadata")->get_string("namespace", "default");
        const auto name = ns + "/" + doc.get("metadata")->get_string("name");
        Counts counts;
        if (!count(store, ns, doc.get("spec")->get("selector"), budget, counts, maintenance, {}, node))
            return {EvictionCheck::Unavailable, "Cannot determine availability for PodDisruptionBudget " + name};
        if (counts.moving_on_node)
            return {EvictionCheck::InProgress, "PodDisruptionBudget " + name + " has a Pod moving from " + node};
        if (!counts.healthy_on_node && (!counts.unhealthy_on_node || budget.always_allow_unhealthy)) continue;
        if (!counts.scale_known)
            return {EvictionCheck::Exhausted, "Cannot determine Deployment scale for PodDisruptionBudget " + name};
        if (counts.healthy_on_node > counts.allowed || counts.healthy - counts.healthy_on_node < counts.desired)
            return {EvictionCheck::Exhausted, str_cat({"PodDisruptionBudget ", name, " would have ",
                    std::to_string(counts.healthy - counts.healthy_on_node), " healthy Pods, ", std::to_string(counts.desired),
                    " required during the reboot of ", node})};
    }
    return {};
}

bool reconcile_disruption_budgets(storage::Store& store) {
    std::vector<std::string> keys;
    Maintenance maintenance;
    if (!budget_keys(store, keys) || (!keys.empty() && !read_maintenance(store, maintenance))) return true;
    for (const auto& key : keys) {
        JsonValue doc;
        std::string raw, err;
        uint64_t revision = 0;
        models::DisruptionBudget budget;
        if (!store.get_extended(key, raw, &revision).ok() || !models::parse_json(raw, doc, err) || !doc.get("metadata") ||
            !budget.parse(doc).empty()) continue;
        Counts counts;
        if (!count(store, doc.get("metadata")->get_string("namespace", "default"), doc.get("spec")->get("selector"), budget, counts, maintenance)) continue;
        auto st = budget_status(doc, counts);
        if (const auto* prev = doc.get("status"); prev && prev->to_string() == st.to_string()) continue;
        doc.set("status", std::move(st));
        // A concurrent spec update wakes another pass. Never publish our
        // observation over a different generation or a same-name replacement.
        store.put_extended(key, doc.to_string(), true, true, revision);
    }
    return !keys.empty();
}

} // namespace kube32::controller
