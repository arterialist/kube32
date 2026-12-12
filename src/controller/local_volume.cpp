#include "controller/local_volume.hpp"
#include "models/finalizers.hpp"
#include "models/kube_models.hpp"
#include "models/resources.hpp"

#include <algorithm>
#include <vector>

namespace kube32::controller {
namespace {
using models::JsonValue;
using models::JsonType;
using models::volume_annotation;

JsonValue text(const std::string& value) { return {JsonType::String, false, 0, value, {}, {}}; }

bool load(storage::Store& store, const std::string& key, JsonValue& doc, uint64_t& version) {
    std::string raw, err;
    return store.get_extended(key, raw, &version).ok() && models::parse_json(raw, doc, err);
}

uint64_t bytes(const JsonValue& node, const char* key) {
    const auto* meta = node.get("metadata");
    const auto* ann = meta ? meta->get("annotations") : nullptr;
    return models::quantity(ann ? ann->get(key) : nullptr).value;
}
} // namespace

osal::Mutex& volume_mutex() {
    static osal::Mutex mutex;
    return mutex;
}

bool claim_in_use(storage::Store& store, const JsonValue& claim, const std::string& exclude_pod) {
    const auto* meta = claim.get("metadata");
    if (!meta) return true;
    const auto uid = meta->get_string("uid");
    const auto prefix = "/registry/pods/" + meta->get_string("namespace") + "/";
    bool used = false;
    auto status = store.visit(prefix, [&](const std::string& key, const std::string& raw) {
        if (key == exclude_pod || raw.find(models::kClaimUid) == std::string::npos) return true;
        JsonValue pod;
        std::string err;
        if (!models::parse_json(raw, pod, err)) { used = true; return false; }
        if (volume_annotation(pod, models::kClaimUid) != uid) return true;
        const auto* st = pod.get("status");
        const auto phase = st ? st->get_string("phase") : "";
        if (phase == "Succeeded" || phase == "Failed") return true;
        // A terminating or temporarily disconnected writer still owns its mount.
        used = true;
        return false;
    });
    return !status.ok() || used;
}

void finalize_volume_claims(storage::Store& store) {
    std::vector<std::string> retiring;
    store.visit(models::kClaimPrefix, [&](const std::string& key, const std::string& raw) {
        if (raw.find("\"deletionGracePeriodSeconds\"") != std::string::npos) retiring.push_back(key);
        return true;
    });
    for (const auto& key : retiring) {
        osal::LockGuard lock(volume_mutex());
        JsonValue claim;
        uint64_t version = 0;
        if (!load(store, key, claim, version) || !models::claim_deleting(claim)) continue;
        auto* meta = claim.get_mut("metadata");
        if (!meta || !models::has_finalizer(meta, models::kClaimProtection) || claim_in_use(store, claim)) continue;
        models::release_finalizer(*meta, models::kClaimProtection);
        if (models::has_finalizers(meta)) store.put_extended(key, claim.to_string(), true, true, version);
        else store.remove(key, version);
    }
}

LocalVolume::LocalVolume(storage::Store& store, const JsonValue& pod, const std::string& exclude_pod) {
    const auto* spec = pod.get("spec");
    const auto* meta = pod.get("metadata");
    if (!spec) return;
    models::PodVolume volume;
    unavailable_ = models::parse_volume(*spec, volume);
    if (!unavailable_.empty()) return;
    if (volume.requires_card) medium_ = "sd";
    if (!volume.managed()) return;
    key_ = models::kClaimPrefix + (meta ? meta->get_string("namespace", "default") : "default") + "/" + volume.claim;
    JsonValue claim;
    if (!load(store, key_, claim, version_) || !claim.get("metadata")) {
        unavailable_ = "persistentvolumeclaim \"" + volume.claim + "\" not found";
        return;
    }
    if (models::claim_deleting(claim)) {
        unavailable_ = "persistentvolumeclaim \"" + volume.claim + "\" is being deleted";
        return;
    }
    uid_ = claim.get("metadata")->get_string("uid");
    const auto prior = volume_annotation(pod, models::kClaimUid);
    if (uid_.empty() || (!prior.empty() && prior != uid_)) {
        unavailable_ = "persistentvolumeclaim identity changed";
        return;
    }
    unavailable_ = request_.parse(claim);
    if (!unavailable_.empty()) return;
    if (request_.single_pod && claim_in_use(store, claim, exclude_pod)) {
        unavailable_ = "persistentvolumeclaim \"" + volume.claim + "\" is already used by a Pod with ReadWriteOncePod access";
        return;
    }
    selected_ = volume_annotation(claim, models::kSelectedNode);
    if (!selected_.empty()) {
        medium_ = volume_annotation(claim, models::kClaimMedium);
        if (medium_.empty()) unavailable_ = "persistentvolumeclaim has no recorded storage medium";
        else if ((volume.requires_card || request_.card) && medium_ != "sd")
            unavailable_ = "persistentvolumeclaim is on flash but the Pod requires a microSD card";
        return;
    }
    if (request_.card) medium_ = "sd";
    bool valid = true;
    auto result = store.visit(models::kClaimPrefix, [&](const std::string&, const std::string& raw) {
        if (raw.find(models::kSelectedNode) == std::string::npos) return true;
        JsonValue other;
        std::string err;
        models::ClaimSpec other_request;
        if (!models::parse_json(raw, other, err) || !other_request.parse(other).empty()) return valid = false;
        const auto node = volume_annotation(other, models::kSelectedNode);
        if (!node.empty()) {
            auto& total = reserved_[node];
            total += std::min(other_request.bytes, UINT64_MAX - total);
        }
        return true;
    });
    if (!result.ok() || !valid) unavailable_ = "could not account for local volume reservations";
}

bool LocalVolume::fits(const JsonValue& node, const std::string& name, std::string& reason) const {
    if (!unavailable_.empty()) reason = unavailable_;
    else if (!selected_.empty() && selected_ != name) reason = "node(s) had volume node affinity conflict";
    else if (!medium_.empty() && medium_ != volume_annotation(node, models::kStorageMedium))
        reason = "node(s) lack the required " + medium_ + " storage";
    else if (!key_.empty() && selected_.empty()) {
        const auto total = bytes(node, models::kStorageCapacity);
        const auto free = bytes(node, models::kStorageFree);
        const auto it = reserved_.find(name);
        const auto reserved = it == reserved_.end() ? 0 : it->second;
        if (request_.bytes <= free && reserved <= total && request_.bytes <= total - reserved) return true;
        reason = "Insufficient local storage";
    } else return true;
    return false;
}

bool LocalVolume::bind(storage::Store& store, const std::string& node, JsonValue& pod) {
    if (key_.empty()) return true;
    if (selected_.empty()) {
        JsonValue claim, board;
        uint64_t version = 0;
        std::string why;
        if (!load(store, "/registry/nodes/" + node, board, version) || !fits(board, node, why) ||
            !load(store, key_, claim, version) || version != version_) return false;
        medium_ = volume_annotation(board, models::kStorageMedium);
        if (medium_ != "sd" && medium_ != "flash") return false;
        auto* spec = claim.get_mut("spec");
        spec->set("volumeName", text("pvc-" + uid_));
        JsonValue status;
        status.type = JsonType::Object;
        status.set("phase", text("Bound"));
        status.set("accessModes", *spec->get("accessModes"));
        status.set("capacity", *spec->get("resources")->get("requests"));
        claim.set("status", std::move(status));
        models::set_volume_annotation(claim, models::kSelectedNode, node);
        models::set_volume_annotation(claim, models::kClaimMedium, medium_);
        if (!store.put_extended(key_, claim.to_string(), true, true, version, nullptr).ok()) return false;
    }
    // A reboot must never restore a scheduled writer without its durable
    // board selection. A failed sync stays pending and is retried.
    if (!store.commit().ok()) return false;
    models::set_volume_annotation(pod, models::kClaimUid, uid_);
    models::set_volume_annotation(pod, models::kClaimMedium, medium_);
    models::set_volume_annotation(pod, models::kClaimAccess, request_.single_pod ? "ReadWriteOncePod" : "ReadWriteOnce");
    models::set_volume_annotation(pod, models::kClaimCapacity, std::to_string(request_.bytes));
    return true;
}
} // namespace kube32::controller
