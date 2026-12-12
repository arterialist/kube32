#include "controller/firmware_rollout_controller.hpp"
#include "controller/disruption_budget.hpp"
#include "models/firmware.hpp"
#include "models/placement.hpp"
#include "models/kube_models.hpp"
#include "osal/system.hpp"

#include <algorithm>
#include <cstdio>

namespace kube32::controller {

namespace {

constexpr const char* kNodePrefix = "/registry/nodes/";

models::JsonValue jstr(const std::string& v) { return models::JsonValue{models::JsonType::String, false, 0, v, {}, {}}; }
models::JsonValue jnum(int64_t v) { return models::JsonValue{models::JsonType::Number, false, static_cast<double>(v), "", {}, {}}; }

std::string lower(std::string s) {
    for (char& c : s) if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
    return s;
}

std::string short_sha(const std::string& sha) { return sha.substr(0, 12); }

} // namespace

FirmwareRolloutController::FirmwareRolloutController(storage::Store& store, std::function<api::StagedFirmware()> staged,
                                                     FirmwareRolloutConfig config)
    : store_(store), staged_(std::move(staged)), config_(config), events_(store, 64) {}

bool FirmwareRolloutController::load_nodes(std::vector<NodeView>& nodes, const models::JsonValue* spec) {
    bool complete = true;
    auto read = store_.visit_versioned(kNodePrefix, [&](const std::string&, const std::string& json, uint64_t revision) {
        // With no rollout, only orphan targets require any work.
        if (!spec && json.find("\"kube32.io/firmware\"") == std::string::npos) return true;
        models::JsonValue doc;
        std::string err;
        if (!models::parse_json(json, doc, err) || !doc.is_object()) return complete = false;
        const models::JsonValue* meta = doc.get("metadata");
        if (!meta) return complete = false;
        NodeView n;
        n.revision = revision;
        n.matches = spec && models::matches_node_selector(*spec, doc);
        n.name = meta->get_string("name", "");
        n.uid = meta->get_string("uid", "");
        if (const models::JsonValue* labels = meta->get("labels")) n.control_plane = labels->get("node-role.kubernetes.io/control-plane") != nullptr;
        if (const models::JsonValue* a = meta->get("annotations")) {
            n.target = lower(a->get_string(models::kAnnotationFirmwareTarget, ""));
            n.running = a->get_string(models::kAnnotationFirmwareSha256, "");
            n.version = a->get_string(models::kAnnotationFirmwareVersion, "");
            n.chip = a->get_string(models::kAnnotationFirmwareChip, "");
            if (const auto* v = a->get(models::kAnnotationFirmwareSlotBytes)) {
                n.slot_bytes = 0;
                for (char c : v->str_val) {
                    if (c < '0' || c > '9') { n.slot_bytes = 0; break; }
                    n.slot_bytes = n.slot_bytes * 10 + c - '0';
                    if (n.slot_bytes > UINT32_MAX) { n.slot_bytes = 0; break; }
                }
            }
            n.state = a->get_string(models::kAnnotationFirmwareState, "");
            n.failed = a->get_string(models::kAnnotationFirmwareFailed, "");
        }
        if (!n.matches && (n.target.empty() || n.target == n.running)) return true;
        const models::JsonValue* st = doc.get("status");
        const models::JsonValue* conds = st ? st->get("conditions") : nullptr;
        if (conds && conds->is_array()) {
            for (const auto& c : conds->arr_val) {
                if (c.get_string("type") == "Ready") n.ready = c.get_string("status") == "True";
                if (c.get_string("type", "") == models::kConditionFirmwareUpdate) n.condition = c.get_string("message", "");
            }
        }
        if (n.name.empty()) return complete = false;
        nodes.push_back(std::move(n));
        return true;
    });
    if (!read.ok() || !complete) return false;
    std::sort(nodes.begin(), nodes.end(), [](const NodeView& a, const NodeView& b) {
        if (a.control_plane != b.control_plane) return !a.control_plane;
        return a.name < b.name;
    });
    return true;
}

bool FirmwareRolloutController::set_node_target(const NodeView& node, const std::string& sha256) {
    const std::string key = kNodePrefix + node.name;
    std::string json;
    uint64_t version = 0;
    if (!store_.get_extended(key, json, &version).ok() || (node.revision && node.revision != version)) return false;
    models::JsonValue doc;
    std::string err;
    if (!models::parse_json(json, doc, err) || !doc.is_object()) return false;
    models::JsonValue* meta = doc.get_mut("metadata");
    if (!meta || meta->get_string("uid") != node.uid) return false;
    models::JsonValue* ann = meta->get_mut("annotations");
    if (!ann) {
        if (sha256.empty()) return true;
        models::JsonValue obj;
        obj.type = models::JsonType::Object;
        meta->set("annotations", std::move(obj));
        ann = meta->get_mut("annotations");
    }
    if (sha256.empty()) ann->remove(models::kAnnotationFirmwareTarget);
    else ann->set(models::kAnnotationFirmwareTarget, jstr(sha256));
    // Only over the version read: a heartbeat written in between is kept,
    // and the next pass tries again
    return store_.put_extended(key, doc.to_string(), true, true, version, nullptr).ok();
}

void FirmwareRolloutController::node_event(const NodeView& node, const char* reason, const std::string& message, bool warning) {
    api::EventSpec ev;
    ev.involved.kind = "Node";
    ev.involved.name = node.name;
    ev.involved.uid = node.uid;
    ev.reason = reason;
    ev.message = message;
    ev.warning = warning;
    ev.component = "firmware-controller";
    events_.record(ev);
}

void FirmwareRolloutController::rollout_event(const std::string& name, const std::string& uid, const char* reason,
                                              const std::string& message, bool warning) {
    api::EventSpec ev;
    ev.involved.kind = "FirmwareRollout";
    ev.involved.api_version = "kube32.io/v1";
    ev.involved.name = name;
    ev.involved.uid = uid;
    ev.reason = reason;
    ev.message = message;
    ev.warning = warning;
    ev.component = "firmware-controller";
    events_.record(ev);
    printf("[FIRMWARE] %s: %s\n", name.c_str(), message.c_str());
}

void FirmwareRolloutController::reconcile(uint64_t now) {
    if (!now) now = osal::System::get_uptime_ms();
    // Keep pause, deletion and eviction ordered with installing a target.
    // The worker downloads and reboots independently, outside this guard.
    osal::LockGuard<osal::Mutex> guard(disruption_mutex());
    std::string name;
    if (!api::active_firmware_rollout(store_, name)) return;
    std::vector<NodeView> nodes;
    if (name.empty()) {
        uid_.clear();
        updating_.clear();
        if (!load_nodes(nodes)) return;
        for (const auto& n : nodes) {
            // A reported failure stays visible until that rollout is
            // deleted. A timeout or deletion must not leave an instruction
            // to flash a board when it eventually comes back online.
            if (n.failed == n.target) {
                bool keep = false;
                auto read = store_.visit(api::kRolloutPrefix, [&](const std::string&, const std::string& raw) {
                    models::JsonValue ro;
                    std::string err;
                    if (!models::parse_json(raw, ro, err)) { keep = true; return false; }
                    const auto* st = ro.get("status");
                    const auto* spec = ro.get("spec");
                    keep = st && spec && st->get_string("phase") == "Failed" && st->get_string("node") == n.name &&
                           lower(spec->get_string("sha256")) == n.failed;
                    return !keep;
                });
                if (!read.ok() || keep) continue;
            }
            set_node_target(n, {});
        }
        return;
    }

    const auto key = api::kRolloutPrefix + name;
    std::string raw, err;
    uint64_t revision = 0;
    models::JsonValue doc;
    if (!store_.get_extended(key, raw, &revision).ok() || !models::parse_json(raw, doc, err) || !doc.get("metadata")) return;
    if (!doc.get("status") || !doc.get("status")->is_object()) {
        models::JsonValue status;
        status.type = models::JsonType::Object;
        doc.set("status", std::move(status));
    }
    auto& status = *doc.get_mut("status");
    const auto* meta = doc.get("metadata");
    const auto* spec = doc.get("spec");
    const auto uid = meta->get_string("uid");
    const auto generation = meta->get_int("generation", 1);
    const auto phase = status.get_string("phase");
    if (phase == "Complete" || phase == "Failed") return;
    if (uid_ != uid) {
        uid_ = uid;
        updating_.clear();
    }
    const auto sha = lower(spec ? spec->get_string("sha256") : "");
    const auto previous = phase == "Progressing" ? status.get_string("node") : "";
    std::string version = status.get_string("version");
    int64_t total = status.get_int("totalNodes"), updated = 0;
    const bool selecting = !status.get("targets");
    auto publish = [&](const std::string& next, const std::string& node, const std::string& message) {
        if (!selecting && phase == next && status.get_string("message") == message && status.get_string("node") == node &&
            status.get_int("updatedNodes") == updated && status.get_int("totalNodes") == total &&
            status.get_int("observedGeneration") == generation && status.get_string("version") == version) return true;
        status.set("phase", jstr(next));
        if (node.empty()) status.remove("node");
        else status.set("node", jstr(node));
        if (!version.empty()) status.set("version", jstr(version));
        status.set("observedGeneration", jnum(generation));
        status.set("updatedNodes", jnum(updated));
        status.set("totalNodes", jnum(total));
        status.set("message", jstr(message));
        // Publish only over the exact rollout used for this decision.
        if (!store_.put_extended(key, doc.to_string(), true, true, revision).ok()) return false;
        if (phase.empty() && next != "Failed")
            rollout_event(name, uid, "FirmwareRolloutStarted", "selected " + std::to_string(total) +
                          " node(s) for image " + short_sha(sha), false);
        return true;
    };
    auto fail = [&](const std::string& node, const std::string& message) {
        if (!publish("Failed", node, message)) return;
        rollout_event(name, uid, "FirmwareRolloutFailed", message, true);
        for (const auto& n : nodes) {
            if (n.target == sha && n.running != sha && n.failed != sha) set_node_target(n, {});
        }
    };
    if (auto why = models::validate_firmware_rollout(doc); !why.empty()) {
        fail({}, why);
        return;
    }
    if (!load_nodes(nodes, spec)) return;

    // Freeze the selected identities before the first assignment, even
    // when paused. Newly registered or relabelled boards require a new
    // rollout. A replacement must never inherit another board's approval.
    if (selecting) {
        models::JsonValue selected;
        selected.type = models::JsonType::Object;
        for (const auto& n : nodes) {
            if (n.matches) selected.set(n.name, jstr(n.uid));
        }
        status.set("targets", std::move(selected));
    }
    const auto& targets = *status.get("targets");
    total = static_cast<int64_t>(targets.obj_val.size());
    if (!targets.is_object() || total == 0) {
        fail({}, "no Nodes match the rollout selection");
        return;
    }
    for (const auto& entry : targets.obj_val) {
        const auto& node = entry.first;
        const auto& id = entry.second;
        const auto it = std::find_if(nodes.begin(), nodes.end(), [&](const NodeView& n) { return n.name == node; });
        if (it == nodes.end() || !it->matches || id.str_val.empty() || it->uid != id.str_val) {
            fail(node, "node " + node + " is missing, has been replaced, or no longer matches spec.nodeSelector");
            return;
        }
    }
    for (const auto& n : nodes) {
        if (n.target.empty() || n.running == n.target) continue;
        if (n.name == previous && n.target == sha && targets.get(n.name)) continue;
        // A deleted attempt can still have a pending target. Clear it
        // before beginning another operation, even for the same image.
        set_node_target(n, {});
        return;
    }
    nodes.erase(std::remove_if(nodes.begin(), nodes.end(), [&](const NodeView& n) { return !targets.get(n.name); }), nodes.end());

    const auto staged = staged_ ? staged_() : api::StagedFirmware{};
    const bool available = staged.phase == "Staged" && staged.sha256 == sha;
    if (available && !staged.version.empty()) version = staged.version;
    const NodeView* current = nullptr;
    const NodeView* next = nullptr;
    for (const auto& n : nodes) {
        if (n.running == sha && n.state == "Confirmed" && n.ready) {
            ++updated;
            if (version.empty()) version = n.version;
            continue;
        }
        if (n.name == previous && (n.target == sha || n.running == sha || n.failed == sha)) current = &n;
        if (!next) next = &n;
    }

    // Track an in-flight board before evaluating pause or any new work.
    // Rebooting the control plane resets the monotonic timeout, not the
    // target set or the board that is already updating.
    if (current) {
        const auto& n = *current;
        if (n.failed == sha) {
            const auto why = "node " + n.name + ": " + (n.condition.empty() ? "image " + short_sha(sha) + " failed" : n.condition);
            node_event(n, "FirmwareUpdateFailed", why, true);
            fail(n.name, why);
            return;
        }
        if (updating_ != n.name) {
            updating_ = n.name;
            started_ms_ = now;
        }
        const auto timeout = spec->get_int("nodeTimeoutSeconds");
        const uint64_t limit = timeout > 0 ? static_cast<uint64_t>(timeout) * 1000 : config_.node_timeout_ms;
        if (now - started_ms_ >= limit) {
            fail(n.name, "node " + n.name + " did not confirm image " + short_sha(sha) + " and report Ready within " +
                 std::to_string(limit / 1000) + " s" + (n.condition.empty() ? std::string() : " (" + n.condition + ")"));
            return;
        }
        const auto message = n.running == sha ? "waiting for node " + n.name + " to confirm the image and report Ready" :
                             "updating node " + n.name + (n.condition.empty() ? std::string() : ": " + n.condition);
        publish("Progressing", n.name, message);
        return;
    }
    updating_.clear();

    // Check the whole selection before assigning even the first board.
    // Older kubelets without capacity metadata still verify locally.
    if (next && !available && next->running != sha) {
        fail({}, "image " + short_sha(sha) + " is not staged on the control plane");
        return;
    }
    for (const auto& n : nodes) {
        if (n.running == sha) continue;
        std::string why;
        if (n.slot_bytes == 0) why = "no second app slot for firmware updates";
        else if (n.slot_bytes > 0 && staged.size > static_cast<uint64_t>(n.slot_bytes))
            why = "image of " + std::to_string(staged.size) + " bytes exceeds the " + std::to_string(n.slot_bytes) + "-byte app slot";
        else if (!config_.chip.empty() && !n.chip.empty() && n.chip != config_.chip)
            why = "image for " + config_.chip + " cannot run on " + n.chip;
        if (!why.empty()) {
            fail(n.name, "node " + n.name + ": " + why);
            return;
        }
    }
    if (spec->get_bool("paused")) {
        publish("Paused", {}, "paused before assigning another node");
        return;
    }
    if (!next) {
        const auto message = std::to_string(total) + " node(s) run " + (version.empty() ? short_sha(sha) : version);
        if (publish("Complete", {}, message)) rollout_event(name, uid, "FirmwareRolloutComplete", message, false);
        return;
    }
    const auto& n = *next;
    if (!n.ready || n.running == sha) {
        publish("Blocked", n.name, "waiting for node " + n.name + " to report Ready with a confirmed image");
        return;
    }
    if (n.failed == sha) {
        publish("Blocked", n.name, "waiting for node " + n.name + " to clear an earlier failure of image " + short_sha(sha));
        return;
    }
    const auto check = check_node_disruption(store_, n.name);
    if (check.result != EvictionCheck::Allow) {
        publish("Blocked", n.name, check.message);
        return;
    }
    // The status names the node before the node is told. If a heartbeat
    // changed the Node after preflight, retry the decision on a fresh read.
    if (!publish("Progressing", n.name, "updating node " + n.name) || !set_node_target(n, sha)) return;
    updating_ = n.name;
    started_ms_ = now;
    node_event(n, "FirmwareUpdateStarted", "updating to " + (version.empty() ? std::string("image") : version) +
               " (" + short_sha(sha) + ")", false);
}

} // namespace kube32::controller
