#include "controller/resource_quota.hpp"

#include "models/resources.hpp"
#include "osal/thread.hpp"
#include "scheduler/peripheral_placement.hpp"
#include "scheduler/scheduler.hpp"

#include <algorithm>

namespace kube32::controller {
namespace {

using models::JsonType;
using models::JsonValue;
using models::str_cat;
using storage::Status;
using storage::Store;

enum Metric : uint8_t {
    Objects, ActivePods, RequestMemory, LimitMemory, PSRAM, GPIO, ADC, I2C, UART, RmtTx, RmtRx,
    RequestCpu, LimitCpu, Storage, LocalStorage, CardStorage, LocalClaims, CardClaims, Metrics
};

struct Rule {
    std::string_view name;
    const NamespacedResource* collection{nullptr};
    Metric metric{Objects};
    uint64_t limit{0}, used{0};
};

bool bytes(Metric metric) {
    return metric == RequestMemory || metric == LimitMemory || metric == PSRAM ||
           metric == Storage || metric == LocalStorage || metric == CardStorage;
}

bool cpu(Metric metric) { return metric == RequestCpu || metric == LimitCpu; }

std::string amount(uint64_t value, Metric metric) {
    if (cpu(metric)) return models::milli_text(value);
    return bytes(metric) ? models::byte_quantity(value) : std::to_string(value);
}

JsonValue text(const std::string& s) {
    return {JsonType::String, false, 0, s, {}, {}};
}

const NamespacedResource* lookup(std::string_view resource) {
    for (const auto& c : kNamespacedResources) if (c.resource == resource) return &c;
    return nullptr;
}

bool describe(std::string_view name, Rule& rule) {
    rule.name = name;
    if (name.rfind("count/", 0) == 0) {
        rule.collection = lookup(name.substr(6));
        return rule.collection != nullptr;
    }
    if (name == "configmaps" || name == "secrets" || name == "services" ||
        name == "persistentvolumeclaims" || name == "resourcequotas") {
        rule.collection = lookup(name);
        return true;
    }
    constexpr struct { const char* name; Metric metric; } fields[] = {
        {"pods", ActivePods}, {"memory", RequestMemory}, {"requests.memory", RequestMemory},
        {"limits.memory", LimitMemory}, {"requests.storage", Storage},
        {"cpu", RequestCpu}, {"requests.cpu", RequestCpu}, {"limits.cpu", LimitCpu},
        {"kube32-local.storageclass.storage.k8s.io/requests.storage", LocalStorage},
        {"kube32-sd.storageclass.storage.k8s.io/requests.storage", CardStorage},
        {"kube32-local.storageclass.storage.k8s.io/persistentvolumeclaims", LocalClaims},
        {"kube32-sd.storageclass.storage.k8s.io/persistentvolumeclaims", CardClaims},
    };
    for (const auto& f : fields) {
        if (name != f.name) continue;
        rule.collection = lookup(f.metric >= Storage ? "persistentvolumeclaims" : "pods");
        rule.metric = f.metric;
        return true;
    }

    // Both spellings cover the same physical resources, including explicit
    // pin and bus numbers. Extended resources have requests only.
    if (name.rfind("requests.esp32.io/", 0) != 0 && name.rfind("requests.esp.io/", 0) != 0) return false;
    name.remove_prefix(name.find('/') + 1);
    constexpr struct { const char* name; Metric metric; } devices[] = {
        {"psram", PSRAM}, {"gpio", GPIO}, {"adc", ADC}, {"i2c", I2C},
        {"uart", UART}, {"rmt-tx", RmtTx}, {"rmt-rx", RmtRx},
    };
    for (const auto& d : devices) {
        if (name != d.name) continue;
        rule.collection = lookup("pods");
        rule.metric = d.metric;
        return true;
    }
    return false;
}

// Rule names borrow the hard map until the current check finishes.
Status parse_rules(const JsonValue& quota, std::vector<Rule>& rules) {
    const auto* spec = quota.get("spec");
    const auto* hard = spec ? spec->get("hard") : nullptr;
    if (!hard || !hard->is_object() || hard->obj_val.empty())
        return Status::InvalidArgument("spec.hard must contain at least one resource");
    for (const auto& [name, field] : spec->obj_val) {
        if (name == "hard" || field.is_null()) continue;
        if (name == "scopes" && field.is_array() && field.arr_val.empty()) continue;
        return Status::InvalidArgument(str_cat({"unsupported ResourceQuota field spec.", name}));
    }
    for (const auto& [name, value] : hard->obj_val) {
        Rule r;
        if (!describe(name, r)) return Status::InvalidArgument(str_cat({"unsupported quota resource ", name}));
        auto q = cpu(r.metric) ? models::milli_quantity(&value) : models::quantity(&value);
        if (!q.valid || q.value > INT64_MAX || (q.fractional && !bytes(r.metric)))
            return Status::InvalidArgument(str_cat({"spec.hard[", name, "] must be a non-negative ",
                                                     bytes(r.metric) ? "quantity" :
                                                     cpu(r.metric) ? "quantity in whole millicores" : "whole number"}));
        r.limit = q.value;
        rules.push_back(r);
    }
    return Status::Ok();
}

void add(uint64_t& total, uint64_t n) {
    total += std::min(UINT64_MAX - total, n);
}

// One fixed-size accumulator, regardless of the numbers of Pods and
// containers. Terminal Pods retain their object count until deleted.
struct Charge {
    uint64_t units[Metrics]{};
    bool missing_request{false}, missing_limit{false};
    bool missing_cpu_request{false}, missing_cpu_limit{false};

    bool read(const NamespacedResource& c, const std::string& json, bool need_spec) {
        units[Objects] = 1;
        if (!need_spec) return true;
        JsonValue doc;
        std::string error;
        if (!models::parse_json(json, doc, error) || !doc.is_object()) return false;
        if (c.stage != SweepStage::Pods) {
            models::ClaimSpec claim;
            if (!claim.parse(doc).empty()) return false;
            units[Storage] = claim.bytes;
            units[claim.card ? CardStorage : LocalStorage] = claim.bytes;
            units[claim.card ? CardClaims : LocalClaims] = 1;
            return true;
        }
        const auto* status = doc.get("status");
        const auto phase = status ? status->get_string("phase") : "";
        if (phase == "Succeeded" || phase == "Failed") return true;
        units[ActivePods] = 1;
        const auto* spec = doc.get("spec");
        const auto* containers = spec ? spec->get("containers") : nullptr;
        if (!containers || !containers->is_array()) return false;
        for (const auto& ctn : containers->arr_val) {
            const auto mem = models::container_memory(ctn);
            const auto cores = models::container_cpu(ctn);
            const auto* res = ctn.get("resources");
            const auto* requests = res ? res->get("requests") : nullptr;
            if (!mem.limit) {
                missing_limit = true;
                if (!requests || !requests->get("memory")) missing_request = true;
            }
            if (!cores.limit) {
                missing_cpu_limit = true;
                if (!requests || !requests->get("cpu")) missing_cpu_request = true;
            }
            add(units[RequestCpu], cores.request);
            add(units[LimitCpu], cores.limit);
            add(units[RequestMemory], mem.request);
            add(units[LimitMemory], mem.limit);
            add(units[PSRAM], mem.psram);
        }
        // Include the same fallback and runtime overhead as the scheduler.
        if (!units[RequestMemory]) units[RequestMemory] = models::kDefaultLinearMemory;
        if (const auto* overhead = spec->get("overhead")) {
            const auto extra = models::quantity(overhead->get("memory")).value;
            add(units[RequestMemory], extra);
            if (units[LimitMemory]) add(units[LimitMemory], extra);
            const auto cpu_extra = models::milli_quantity(overhead->get("cpu")).value;
            add(units[RequestCpu], cpu_extra);
            if (units[LimitCpu]) add(units[LimitCpu], cpu_extra);
        }
        scheduler::ResourceSpec totals;
        scheduler::PeripheralRequest io;
        io.read(doc, totals);
        units[GPIO] = uint64_t(totals.gpio_pins) + __builtin_popcountll(io.input & ~io.gpio);
        units[ADC] = totals.adc_channels;
        units[I2C] = totals.i2c_buses;
        units[UART] = totals.uart_ports;
        units[RmtTx] = totals.rmt_tx_channels;
        units[RmtRx] = totals.rmt_rx_channels;
        return !io.invalid;
    }

    bool missing(Metric metric) const {
        return (metric == RequestMemory && missing_request) || (metric == LimitMemory && missing_limit) ||
               (metric == RequestCpu && missing_cpu_request) || (metric == LimitCpu && missing_cpu_limit);
    }
};

bool applies(const std::vector<Rule>& rules, const NamespacedResource& c, bool& need_spec) {
    bool found = false;
    need_spec = false;
    for (const auto& r : rules) {
        if (r.collection != &c) continue;
        found = true;
        if (r.metric != Objects) need_spec = true;
    }
    return found;
}

// No snapshot of all Pods is required. Walk the relevant namespace once
// per charged collection and retain only totals. A partial read cannot
// authorize a write.
Status measure(Store& store, const NamespacedResource& c, std::string_view ns, bool need_spec, std::vector<Rule>& rules) {
    bool valid = true;
    auto status = store.visit(str_cat({c.prefix, ns, "/"}), [&](const std::string&, const std::string& json) {
        Charge usage;
        if (!usage.read(c, json, need_spec)) {
            valid = false;
            return false;
        }
        for (auto& rule : rules) if (rule.collection == &c) add(rule.used, usage.units[rule.metric]);
        return true;
    });
    if (!valid) return Status::InternalError(str_cat({"cannot account for ", c.resource, " in namespace ", ns}));
    return status;
}

Status admit(Store& store, const NamespacedKey& scope, const std::string& key, const std::string& json,
             bool exists, const std::string& name, std::vector<Rule>& rules) {
    const NamespacedResource& c = *scope.collection;
    bool need_spec = false;
    if (!applies(rules, c, need_spec) || (exists && !need_spec)) return Status::Ok();
    Charge next, previous;
    if (!next.read(c, json, need_spec)) return Status::InvalidArgument("cannot calculate resource requests");
    if (exists) {
        std::string current;
        auto status = store.get(key, current);
        if (!status.ok()) return status;
        if (!previous.read(c, current, need_spec)) return Status::InternalError("cannot calculate previous resource requests");
    }
    // A quota can be lowered below current use. Keep status updates,
    // reductions and completion working even while over capacity.
    bool growth = false;
    for (const auto& rule : rules) {
        if (rule.collection != &c) continue;
        if (next.missing(rule.metric) && !previous.missing(rule.metric))
            return Status::Forbidden(str_cat({"failed quota: ", name, ": must specify ", rule.name, " for every container"}));
        if (next.units[rule.metric] > previous.units[rule.metric]) growth = true;
    }
    if (!growth) return Status::Ok();
    auto measured = measure(store, c, scope.ns, need_spec, rules);
    if (!measured.ok()) return measured;
    for (const auto& rule : rules) {
        const auto m = rule.metric;
        if (rule.collection != &c || next.units[m] <= previous.units[m]) continue;
        const uint64_t delta = next.units[m] - previous.units[m];
        if (rule.used <= rule.limit && delta <= rule.limit - rule.used) continue;
        return Status::Forbidden(str_cat({"exceeded quota: ", name, ", requested: ", rule.name, "=", amount(delta, m),
            ", used: ", rule.name, "=", amount(rule.used, m), ", limited: ", rule.name, "=", amount(rule.limit, m)}));
    }
    return Status::Ok();
}

Status project(Store& store, JsonValue& quota, bool creating, bool& changed) {
    std::vector<Rule> rules;
    auto status = parse_rules(quota, rules);
    if (!status.ok()) return status;
    const auto* meta = quota.get("metadata");
    const auto ns = meta ? meta->get_string("namespace") : "";
    if (ns.empty()) return Status::InvalidArgument("ResourceQuota requires a namespace");
    for (const auto& c : kNamespacedResources) {
        bool need_spec = false;
        if (!applies(rules, c, need_spec)) continue;
        status = measure(store, c, ns, need_spec, rules);
        if (!status.ok()) return status;
    }
    JsonValue desired, hard, used;
    desired.type = hard.type = used.type = JsonType::Object;
    for (const auto& r : rules) {
        const auto metric = r.metric;
        const auto n = r.used + (creating && r.collection == lookup("resourcequotas") ? 1u : 0u);
        const std::string name(r.name);
        hard.set(name, text(amount(r.limit, metric)));
        used.set(name, text(amount(n, metric)));
    }
    desired.set("hard", hard);
    desired.set("used", std::move(used));
    const auto* prior = quota.get("status");
    changed = !prior || !models::json_equal(*prior, desired);
    quota.get_mut("spec")->set("hard", std::move(hard));
    if (changed) quota.set("status", std::move(desired));
    return Status::Ok();
}

} // namespace

Status prepare_quota(Store& store, JsonValue& quota, bool creating) {
    bool changed = false;
    return project(store, quota, creating, changed);
}

Status check_quota(Store& store, const NamespacedKey& scope, const std::string& key, const std::string& json, bool exists) {
    // A PVC's spec is immutable. No other existing object except a Pod
    // can increase its charge without adding a new registry key.
    if (!scope.collection || (exists && scope.collection->stage != SweepStage::Pods)) return Status::Ok();
    auto result = Status::Ok();
    const auto prefix = str_cat({kQuotaRoot, scope.ns, "/"});
    auto read = store.visit(prefix, [&](const std::string& id, const std::string& stored) {
        JsonValue quota;
        std::string error;
        std::vector<Rule> rules;
        if (!models::parse_json(stored, quota, error) || !parse_rules(quota, rules).ok()) {
            result = Status::InternalError(str_cat({"cannot read ResourceQuota ", id}));
            return false;
        }
        result = admit(store, scope, key, json, exists, id.substr(prefix.size()), rules);
        return result.ok();
    });
    return read.ok() ? result : read;
}

bool reconcile_quotas(Store& store) {
    std::vector<std::string> keys;
    const auto read = store.visit(kQuotaRoot, [&](const std::string& key, const std::string&) {
        keys.push_back(key);
        return true;
    });
    if (!read.ok()) return true;
    for (const auto& key : keys) {
        osal::Thread::yield();
        uint64_t version = 0;
        std::string json, error;
        JsonValue quota;
        if (!store.get_extended(key, json, &version).ok() || !version || !models::parse_json(json, quota, error)) continue;
        bool changed = false;
        if (project(store, quota, false, changed).ok() && changed)
            store.put_extended(key, quota.to_string(), true, true, version);
    }
    return !keys.empty();
}

} // namespace kube32::controller
