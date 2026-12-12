#include "controller/workload_controller.hpp"
#include "controller/controller_revision.hpp"
#include "models/daemonset.hpp"
#include "models/volume.hpp"

#include <algorithm>
#include <charconv>
#include <set>

namespace kube32::controller {
namespace {
using models::JsonValue;
using models::JsonType;
using storage::Status;

JsonValue object() { JsonValue o; o.type = JsonType::Object; return o; }
JsonValue text(const std::string& value) { return {JsonType::String, false, 0, value, {}, {}}; }
JsonValue number(int64_t n) { return {JsonType::Number, false, static_cast<double>(n), {}, {}, {}}; }

// A retained claim survives the set UID. The annotation disambiguates
// templates and set names containing dashes that generate the same name.
Status ensure_claim(storage::Store& store, const JsonValue& spec, const std::string& ns, const std::string& name,
                    const std::string& claim, int32_t index, std::string& uid) {
    const auto& tmpl = spec.get("volumeClaimTemplates")->arr_val.front();
    const auto pod = name + "-" + std::to_string(index);
    const auto volume = claim + "-" + pod;
    const auto key = models::kClaimPrefix + ns + "/" + volume;
    const auto owner = name + "/" + claim;
    std::string raw, error;
    auto read = store.get(key, raw);
    JsonValue doc;
    if (read.ok()) {
        if (!models::parse_json(raw, doc, error) || !doc.get("metadata"))
            return Status::InternalError("Cannot read claim " + volume);
        if (models::claim_deleting(doc)) return Status::Forbidden("Claim " + volume + " is being deleted");
        uid = doc.get("metadata")->get_string("uid");
        models::ClaimSpec have, want;
        if (uid.empty() || models::volume_annotation(doc, models::kClaimOwner) != owner ||
            !have.parse(doc).empty() || !want.parse(tmpl).empty() || have.card != want.card ||
            have.single_pod != want.single_pod || have.bytes < want.bytes)
            return Status::Forbidden("Existing claim " + volume + " does not match this StatefulSet");
        return Status::Ok();
    }
    if (read.code != storage::StatusCode::NotFound) return read;
    auto meta = object(), labels = object();
    uid = models::generate_uid();
    meta.set("uid", text(uid));
    meta.set("name", text(volume));
    meta.set("namespace", text(ns));
    meta.set("generation", number(1));
    if (auto now = models::now_rfc3339(); !now.empty()) meta.set("creationTimestamp", text(now));
    const auto* tm = tmpl.get("metadata");
    if (auto* a = tm->get("annotations"); a && a->is_object()) meta.set("annotations", *a);
    if (auto* l = tm->get("labels"); l && l->is_object()) labels = *l;
    if (const auto* match = spec.get("selector")->get("matchLabels"))
        for (const auto& [k, v] : match->obj_val) labels.set(k, v);
    labels.set(models::kStatefulPodName, text(pod));
    labels.set(models::kPodIndex, text(std::to_string(index)));
    meta.set("labels", std::move(labels));
    doc = object();
    doc.set("kind", text("PersistentVolumeClaim"));
    doc.set("apiVersion", text("v1"));
    doc.set("metadata", std::move(meta));
    doc.set("spec", *tmpl.get("spec"));
    models::set_volume_annotation(doc, models::kClaimOwner, owner);
    if (auto why = models::admit_claim(doc); !why.empty()) return Status::InvalidArgument(why);
    return store.put_extended(key, doc.to_string(), false, true);
}

bool load_template(storage::Store& store, const std::string& ns, const std::string& uid,
                   const std::string& revision, JsonValue& tmpl) {
    std::string raw, error;
    JsonValue doc;
    if (!store.get(models::kControllerRevisions + ns + "/" + revision, raw).ok() ||
        !models::parse_json(raw, doc, error) || !models::has_owner(doc, "StatefulSet", uid)) return false;
    auto* data = doc.get_mut("data");
    auto* spec = data ? data->get_mut("spec") : nullptr;
    auto* saved = spec ? spec->get_mut("template") : nullptr;
    if (!saved || saved->get_string("$patch") != "replace") return false;
    tmpl = std::move(*saved);
    tmpl.remove("$patch");
    return true;
}

int32_t ordinal(const std::string& key, const std::string& prefix) {
    if (key.compare(0, prefix.size(), prefix) || key.size() == prefix.size()) return -1;
    auto first = key.data() + prefix.size(), last = key.data() + key.size();
    if (*first == '0' && first + 1 != last) return -1;
    int32_t n = -1;
    const auto parsed = std::from_chars(first, last, n);
    return parsed.ec == std::errc{} && parsed.ptr == last && *first != '-' ? n : -1;
}

} // namespace

void WorkloadController::reconcile_statefulset(const std::string& key, JsonValue& set, uint64_t version,
                                               std::vector<PodView>& pods, uint64_t now_ms) {
    models::StatefulSetPolicy policy;
    if (!models::statefulset_policy(set, policy).empty()) return;
    const auto& meta = *set.get("metadata");
    const auto name = meta.get_string("name"), ns = meta.get_string("namespace", "default"), uid = meta.get_string("uid");
    if (uid.empty()) return;
    const auto prefix = "/registry/pods/" + ns + "/" + name + "-";
    const auto* previous = set.get("status");
    auto current = previous ? previous->get_string("currentRevision") : std::string();
    std::set<std::string> in_use;
    if (!current.empty()) in_use.insert(current);

    // Storage is proportional to actual Pods. A very large requested
    // scale cannot allocate a desired-size array on the control board.
    std::map<int32_t, PodView*> members;
    for (auto& p : pods) {
        if (p.owner_kind != "StatefulSet" || p.owner_uid != uid) continue;
        const auto n = ordinal(p.key, prefix);
        if (n < 0) continue;
        members.emplace(n, &p);
        if (!p.revision.empty()) in_use.insert(p.revision);
        if (p.terminating || p.node.empty() || p.node == "<none>" || p.phase != "Running") p.ready = false;
        if (p.ready) p.available = availability_.available(p.ready_id, now_ms, policy.min_ready_ms, trigger_);
    }
    const auto failed = [&](const std::string& why) {
        record("StatefulSet", "apps/v1", name, ns, uid, "FailedCreate", why, true);
        trigger_.wake_at(now_ms + 5000);
    };
    std::string update;
    auto saved = record_controller_revision(store_, set, "StatefulSet", policy.history_limit, in_use, update);
    if (!saved.ok()) return failed("Could not record ControllerRevision: " + saved.message);
    if (current.empty()) current = update;

    const auto within = [&](int32_t n) { return n >= policy.start && n < policy.end(); };
    const auto partition = policy.start + (policy.on_delete ? 0 : std::min(policy.partition, policy.replicas));
    int64_t ready = 0, available = 0, updated = 0, old = 0, desired_available = 0, updated_available = 0;
    for (const auto& [n, p] : members) {
        if (p->terminating) continue;
        ready += p->ready;
        available += p->available;
        updated += p->revision == update;
        old += p->revision == current;
        if (within(n) && p->available) {
            ++desired_available;
            if (n >= partition) ++updated_available;
        }
    }
    const auto count = static_cast<int64_t>(members.size());
    if (count == policy.replicas && updated == count && desired_available == count) {
        current = update;
        old = updated;
    }
    auto status = object();
    status.set("observedGeneration", number(meta.get_int("generation", 1)));
    status.set("replicas", number(count));
    status.set("readyReplicas", number(ready));
    status.set("availableReplicas", number(available));
    status.set("currentReplicas", number(old));
    status.set("updatedReplicas", number(updated));
    status.set("currentRevision", text(current));
    status.set("updateRevision", text(update));
    if (!previous || !models::json_equal(status, *previous)) {
        set.set("status", std::move(status));
        if (!store_.put_extended(key, set.to_string(), true, true, version, &version).ok()) return;
    }

    // Limit writes per pass even under Parallel management. Pod watches
    // drive the next batch. Recheck the controller before mutating Pods.
    int remaining = 4;
    const auto unchanged = [&] {
        std::string raw;
        uint64_t seen = 0;
        return store_.get_extended(key, raw, &seen).ok() && seen == version;
    };
    const auto retire = [&](const PodView& p) {
        if (!remaining || !unchanged() || !delete_pod(p)) return false;
        --remaining;
        record("StatefulSet", "apps/v1", name, ns, uid, "SuccessfulDelete",
               "Deleted pod: " + p.key.substr(p.key.rfind('/') + 1), false);
        return true;
    };
    bool scaling_down = false;
    for (auto it = members.rbegin(); it != members.rend(); ++it) {
        if (within(it->first)) continue;
        scaling_down = true;
        if (!it->second->terminating && !retire(*it->second)) return;
        if (!policy.parallel || !remaining) return;
    }

    const auto& desired = *set.get("spec");
    JsonValue retained;
    bool settling = scaling_down;
    for (auto i = policy.start; i < policy.end(); ++i) {
        const auto n = static_cast<int32_t>(i);
        const auto it = members.find(n);
        const auto* p = it == members.end() ? nullptr : it->second;
        if (p && p->available) continue;
        const auto& target = i < partition ? current : update;
        const auto retry_key = ReconcileTrigger::hash({uid, std::to_string(n), target});
        auto retry = pod_retries_.find(retry_key);
        if (retry != pod_retries_.end()) retry->second.seen = true;
        settling = true;
        if (!p) {
            if (!remaining || !unchanged()) return;
            if (target != update && !retained.is_object() && !load_template(store_, ns, uid, current, retained))
                return failed("Could not read retained ControllerRevision " + current);
            const auto& tmpl = target == update ? *desired.get("template") : retained;
            std::string claim_uid;
            if (!policy.claim.empty()) {
                auto result = ensure_claim(store_, desired, ns, name, policy.claim, n, claim_uid);
                if (!result.ok()) return failed("Could not prepare volume: " + result.message);
            }
            if (create_pod("StatefulSet", "apps/v1", name, uid, ns, tmpl, {}, target, n, -1, &policy, claim_uid).empty())
                return;
            --remaining;
        } else if (!p->terminating && (p->phase == "Failed" || p->phase == "Succeeded")) {
            auto& backoff = pod_retries_[retry_key];
            backoff.seen = true;
            const auto token = ReconcileTrigger::hash({p->tracked_uid});
            if (backoff.failed_pod != token) {
                backoff.failed_pod = token;
                backoff.due_ms = now_ms + backoff.delay_ms;
                backoff.delay_ms = std::min<uint32_t>(backoff.delay_ms * 2, 300000);
            }
            if (p->revision == target && now_ms < backoff.due_ms) trigger_.wake_at(backoff.due_ms);
            else if (!retire(*p)) return;
        } else if (!p->terminating && !p->ready && !policy.on_delete && i >= partition && p->revision != update) {
            // A rollback must recover a candidate that never became Ready.
            // Replacing it cannot reduce available capacity.
            if (!retire(*p)) return;
        }
        if (!policy.parallel || !remaining) return;
    }
    if (policy.on_delete || (settling && !policy.parallel) || scaling_down) return;

    // The update range starts at a zero-based offset into the replica
    // sequence even when the first ordinal is nonzero.
    const auto range = policy.end() - partition;
    auto budget = policy.unavailable.count(range, true) - (range - updated_available);
    for (auto it = members.rbegin(); it != members.rend() && budget > 0 && remaining; ++it) {
        if (it->first < partition) break;
        const auto& p = *it->second;
        if (p.revision == update || !p.available) continue;
        if (!retire(p)) return;
        --budget;
    }
}

} // namespace kube32::controller
