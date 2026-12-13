#include "api/metrics_registry.hpp"
#include "models/kube_models.hpp"
#include "models/json_view.hpp"
#include "models/label_selector.hpp"
#include "osal/system.hpp"
#include "storage/store.hpp"

#include <charconv>
#include <cmath>
#include <type_traits>

namespace kube32::api {

MetricsRegistry::MetricsRegistry(uint32_t stale_after_ms) : stale_after_ms_(stale_after_ms) {}

bool MetricsRegistry::fresh(uint64_t received_uptime_ms, uint64_t now) const {
    return now - received_uptime_ms <= stale_after_ms_;
}

namespace {
using models::JsonValue;
using models::member_view;

// Names enter both registry keys and JSON output. The local simulator
// also accepts upper-case names and underscores.
bool identifier(std::string_view s) {
    return !s.empty() && s.size() <= 253 && s != "." && s != ".." &&
        s.find_first_not_of("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789.-_") == std::string_view::npos;
}

bool number(const JsonValue& obj, const char* key, uint64_t& out) {
    const auto* v = obj.get(key);
    if (!v) return true;
    if (!v->is_number() || !std::isfinite(v->number()) || v->number() < 0 ||
        v->number() >= static_cast<double>(INT64_MAX) || v->number() != std::trunc(v->number())) return false;
    out = static_cast<uint64_t>(v->number());
    return true;
}

template<class Sample>
bool usage(const JsonValue& obj, Sample& out) {
    out.has_cpu = obj.get("cpu_nanocores") != nullptr;
    out.has_memory = obj.get("memory_bytes") != nullptr;
    return obj.is_object() && number(obj, "cpu_nanocores", out.cpu_nanocores) &&
           number(obj, "memory_bytes", out.memory_bytes);
}

std::string_view string_field(std::string_view obj, std::string_view key) {
    const auto text = member_view(obj, key);
    if (text.size() < 2 || text.front() != '"' || text.back() != '"') return {};
    return text.substr(1, text.size() - 2);
}

// The store owns the JSON during the visit. Inspect just the identity and
// binding, even for a Pod with a large inline module. Never nest this lock
// inside the metrics lock.
template<class Sample>
bool matches(storage::Store& store, const std::string& key, const Sample& s, std::string* capture) {
    bool found = false;
    store.visit(key, [&](const std::string& name, const std::string& raw) {
        if (name != key) return true;
        const auto meta = member_view(raw, "metadata");
        const auto uid = string_field(meta, "uid");
        if (uid.empty() || (!s.uid.empty() && uid != s.uid)) return false;
        auto deleting = member_view(meta, "deletionTimestamp");
        if (!deleting.empty() && deleting != "null") return false;
        if constexpr (std::is_same_v<Sample, PodUsageSample>) {
            const auto status = member_view(raw, "status");
            if (string_field(status, "phase") != "Running" || string_field(member_view(raw, "spec"), "nodeName") != s.node)
                return false;
            if (s.verified) {
                auto cs = member_view(status, "containerStatuses");
                const auto start = cs.find('{');
                uint32_t restarts = 0;
                if (start != cs.npos) {
                    const auto value = member_view(cs.substr(start), "restartCount");
                    if (!value.empty()) {
                        const auto result = std::from_chars(value.data(), value.data() + value.size(), restarts);
                        if (result.ec != std::errc{} || result.ptr != value.data() + value.size()) return false;
                    }
                }
                if (restarts != s.restart_count) return false;
            }
        }
        if (capture) capture->assign(uid);
        found = true;
        return false;
    });
    return found;
}
} // namespace

bool MetricsRegistry::current(storage::Store& store, const NodeUsageSample& s) {
    return matches(store, "/registry/nodes/" + s.node, s, nullptr);
}

bool MetricsRegistry::current(storage::Store& store, const PodUsageSample& s) {
    return matches(store, "/registry/pods/" + s.namespace_name + "/" + s.name, s, nullptr);
}

bool MetricsRegistry::ingest(const std::string& json, std::string& err, std::string_view target, storage::Store* store) {
    JsonValue doc;
    if (!models::parse_json(json, doc, err) || !doc.is_object()) return false;
    NodeUsageSample ns;
    ns.node = doc.get_string("node");
    auto invalid = [&](const char* why) { err = why; return false; };
    if (!identifier(ns.node) || (!target.empty() && ns.node != target)) return invalid("node must match the requested Node");
    if (!number(doc, "window_ms", ns.window_ms)) return invalid("invalid sample window");
    if (doc.get("timestamp") && !models::parse_rfc3339(doc.get_string("timestamp"), ns.sample_unix_ms))
        return invalid("invalid sample timestamp");
    if (const auto* u = doc.get("usage"); u && !usage(*u, ns)) return invalid("invalid Node usage");
    if (store && !matches(*store, "/registry/nodes/" + ns.node, ns, &ns.uid)) return invalid("unregistered Node");

    // Validate the entire sample before replacing the last good readings.
    // Build the new map entries off-lock, then transfer their nodes directly.
    std::map<std::string, PodUsageSample> next;
    if (const auto* pods = doc.get("pods")) {
        if (!pods->is_array()) return invalid("pods must be an array");
        for (const auto& p : pods->items()) {
            auto name = p.get_string("name");
            auto space = p.get_string("namespace", "default");
            if (!identifier(name) || !models::valid_namespace_name(space)) return invalid("invalid Pod identity");
            auto [it, inserted] = next.try_emplace(space + "/" + name);
            if (!inserted) return invalid("duplicate Pod");
            auto& ps = it->second;
            ps.name = std::move(name);
            ps.namespace_name = std::move(space);
            ps.uid = p.get_string("uid");
            ps.node = ns.node;
            ps.sample_unix_ms = ns.sample_unix_ms;
            ps.window_ms = ns.window_ms;
            uint64_t restarts = 0;
            if (!number(p, "window_ms", ps.window_ms) || !number(p, "restartCount", restarts) || restarts > UINT32_MAX ||
                (p.get("uid") && !p.get("uid")->is_string())) return invalid("invalid Pod sample");
            ps.verified = !ps.uid.empty() && p.get("restartCount");
            ps.restart_count = static_cast<uint32_t>(restarts);
            if (const auto* cs = p.get("containers")) {
                if (!cs->is_array()) return invalid("containers must be an array");
                for (const auto& c : cs->items()) {
                    ContainerUsage cu;
                    cu.name = c.get_string("name", ps.name);
                    if (!identifier(cu.name) || !usage(c, cu)) return invalid("invalid container usage");
                    for (const auto& other : ps.containers)
                        if (other.name == cu.name) return invalid("duplicate container");
                    ps.containers.push_back(std::move(cu));
                }
            }
            // A delayed heartbeat can race a move, deletion or restart.
            // Retain a marker so it cannot erase a newer valid sample.
            if (store && !matches(*store, "/registry/pods/" + it->first, ps, &ps.uid)) ps.name.clear();
        }
    }

    osal::LockGuard guard(mutex_);
    const auto now = osal::System::get_uptime_ms();
    ns.received_uptime_ms = now;
    auto& node = nodes_[ns.node];
    node = std::move(ns);
    for (auto it = pods_.begin(); it != pods_.end();) {
        const bool gone = (it->second.node == node.node && !next.count(it->first)) || !fresh(it->second.received_uptime_ms, now);
        it = gone ? pods_.erase(it) : std::next(it);
    }
    for (auto it = nodes_.begin(); it != nodes_.end();)
        it = fresh(it->second.received_uptime_ms, now) ? std::next(it) : nodes_.erase(it);
    for (auto it = next.begin(); it != next.end();) {
        if (it->second.name.empty()) it = next.erase(it);
        else {
            it->second.received_uptime_ms = now;
            pods_.erase(it->first);
            ++it;
        }
    }
    pods_.merge(next);
    return true;
}

bool MetricsRegistry::node(const std::string& name, NodeUsageSample& out) const {
    osal::LockGuard guard(mutex_);
    auto it = nodes_.find(name);
    if (it == nodes_.end() || !fresh(it->second.received_uptime_ms, osal::System::get_uptime_ms())) return false;
    out = it->second;
    return true;
}

std::vector<NodeUsageSample> MetricsRegistry::nodes() const {
    osal::LockGuard guard(mutex_);
    uint64_t now = osal::System::get_uptime_ms();
    std::vector<NodeUsageSample> out;
    for (const auto& kv : nodes_) if (fresh(kv.second.received_uptime_ms, now)) out.push_back(kv.second);
    return out;
}

bool MetricsRegistry::pod(const std::string& ns, const std::string& name, PodUsageSample& out) const {
    osal::LockGuard guard(mutex_);
    auto it = pods_.find(ns + "/" + name);
    if (it == pods_.end() || !fresh(it->second.received_uptime_ms, osal::System::get_uptime_ms())) return false;
    out = it->second;
    return true;
}

std::vector<PodUsageSample> MetricsRegistry::pods(const std::string& ns) const {
    osal::LockGuard guard(mutex_);
    uint64_t now = osal::System::get_uptime_ms();
    std::vector<PodUsageSample> out;
    for (const auto& kv : pods_) {
        if (!fresh(kv.second.received_uptime_ms, now)) continue;
        if (!ns.empty() && kv.second.namespace_name != ns) continue;
        out.push_back(kv.second);
    }
    return out;
}

void MetricsRegistry::forget_pod(const std::string& ns, const std::string& name) {
    osal::LockGuard guard(mutex_);
    pods_.erase(ns + "/" + name);
}

std::string MetricsRegistry::quantity_cpu(uint64_t nanocores) {
    return std::to_string(nanocores) + "n";
}

std::string MetricsRegistry::quantity_memory(uint64_t bytes) {
    if (bytes != 0 && bytes % 1024 == 0) return std::to_string(bytes / 1024) + "Ki";
    return std::to_string(bytes);
}

static void append_usage(std::string& out, bool has_cpu, uint64_t cpu, bool has_mem, uint64_t mem) {
    out += "\"usage\":{";
    if (has_cpu) out += "\"cpu\":\"" + MetricsRegistry::quantity_cpu(cpu) + "\"";
    if (has_mem) { if (has_cpu) out += ","; out += "\"memory\":\"" + MetricsRegistry::quantity_memory(mem) + "\""; }
    out += "}";
}

static std::string window_field(uint64_t window_ms) {
    char buf[40];
    snprintf(buf, sizeof(buf), "\"window\":\"%llu.%03us\"", static_cast<unsigned long long>(window_ms / 1000ULL),
             static_cast<unsigned>(window_ms % 1000ULL));
    return buf;
}

std::string MetricsRegistry::node_metrics_json(const NodeUsageSample& s) {
    std::string out = "{\"kind\":\"NodeMetrics\",\"apiVersion\":\"metrics.k8s.io/v1beta1\",\"metadata\":{\"name\":\"" + s.node + "\"";
    if (!s.uid.empty()) out += ",\"uid\":\"" + s.uid + "\"";
    if (s.sample_unix_ms) out += ",\"creationTimestamp\":\"" + models::format_rfc3339(s.sample_unix_ms) + "\"";
    out += "},";
    if (s.sample_unix_ms) out += "\"timestamp\":\"" + models::format_rfc3339(s.sample_unix_ms) + "\",";
    out += window_field(s.window_ms) + ",";
    append_usage(out, s.has_cpu, s.cpu_nanocores, s.has_memory, s.memory_bytes);
    out += "}";
    return out;
}

std::string MetricsRegistry::pod_metrics_json(const PodUsageSample& s) {
    std::string out = "{\"kind\":\"PodMetrics\",\"apiVersion\":\"metrics.k8s.io/v1beta1\",\"metadata\":{\"name\":\"" + s.name +
                      "\",\"namespace\":\"" + s.namespace_name + "\"";
    if (!s.uid.empty()) out += ",\"uid\":\"" + s.uid + "\"";
    if (s.sample_unix_ms) out += ",\"creationTimestamp\":\"" + models::format_rfc3339(s.sample_unix_ms) + "\"";
    out += "},";
    if (s.sample_unix_ms) out += "\"timestamp\":\"" + models::format_rfc3339(s.sample_unix_ms) + "\",";
    out += window_field(s.window_ms) + ",\"containers\":[";
    for (size_t i = 0; i < s.containers.size(); ++i) {
        if (i) out += ",";
        out += "{\"name\":\"" + s.containers[i].name + "\",";
        append_usage(out, s.containers[i].has_cpu, s.containers[i].cpu_nanocores, s.containers[i].has_memory, s.containers[i].memory_bytes);
        out += "}";
    }
    out += "]}";
    return out;
}

} // namespace kube32::api
