#include "controller/limit_range.hpp"

#include "models/resources.hpp"
#include "models/image.hpp"
#include "runtime/wasm_runtime.hpp"
#include "scheduler/scheduler.hpp"

#include <algorithm>

namespace kube32::controller {
namespace {

using models::JsonType;
using models::JsonValue;
using models::byte_quantity;
using models::str_cat;
using storage::Status;
using storage::Store;

enum Target { Container, Pod, Claim };
constexpr const char* targets[] = {"Container", "Pod", "PersistentVolumeClaim"};
constexpr const char* resources[] = {"memory", "esp32.io/psram", "storage"};
constexpr const char* fields[] = {"min", "max", "default", "defaultRequest", "maxLimitRequestRatio"};
enum Field { Min, Max, Default, Request, Ratio, Fields };
constexpr uint64_t absent = UINT64_MAX;

JsonValue text(const std::string& s) {
    return {JsonType::String, false, 0, s, {}, {}};
}

JsonValue& object(JsonValue& parent, const char* name) {
    auto* child = parent.get_mut(name);
    if (!child || child->is_null()) {
        JsonValue empty;
        empty.type = JsonType::Object;
        parent.set(name, std::move(empty));
        child = parent.get_mut(name);
    }
    return *child;
}

// Compare in thousandths without truncating the observed ratio or
// multiplying a potentially very large allowed ratio by the request.
// The operands are 32-bit byte counts, including for the whole Pod.
bool exceeds_ratio(uint64_t request, uint64_t limit, uint64_t ratio) {
    return !request || !limit || (limit * 1000 + request - 1) / request > ratio;
}

struct Bounds {
    uint64_t values[Fields]{absent, absent, absent, absent, absent};

    std::string validate(Target type, bool psram) {
        auto& low = values[Min];
        auto& high = values[Max];
        auto& limit = values[Default];
        auto& request = values[Request];
        auto ratio = values[Ratio];
        if (low != absent && low > high) return "min exceeds max";
        if (type != Container) return {};
        if (limit == absent) limit = high;
        if (request == absent) request = limit == absent ? low : limit;
        if (psram && limit == absent) limit = request;
        if (limit != absent && !limit && !psram) return "memory limit must be positive";
        if (request == absent) return {};
        if (low != absent && request < low) return "defaultRequest is below min";
        if (request > limit) return "defaultRequest exceeds default";
        if (limit != absent && limit > high) return "default exceeds max";
        if (psram && request != limit) return "PSRAM defaultRequest must equal default";
        if (limit != absent && ratio != absent && exceeds_ratio(request, limit, ratio))
            return "defaults violate maxLimitRequestRatio";
        return {};
    }

    void emit(JsonValue& item, const char* resource) const {
        for (int i = 0; i < Fields; ++i) {
            const auto v = values[i];
            if (v == absent) continue;
            const auto amount = i != Ratio ? byte_quantity(v) :
                v % 1000 ? std::to_string(v) + "m" : std::to_string(v / 1000);
            object(item, fields[i]).set(resource, text(amount));
        }
    }
};

struct Item {
    Target type{Container};
    Bounds memory, psram; // Claims use the first slot for storage.

    std::string read(const JsonValue& item) {
        const auto target = item.get_string("type");
        if (target == targets[Pod]) type = Pod;
        else if (target == targets[Claim]) type = Claim;
        else if (target != targets[Container]) return "type must be Container, Pod or PersistentVolumeClaim";
        bool any = false;
        for (const auto& [key, map] : item.obj_val) {
            if (key == "type" || map.is_null()) continue;
            int i = 0;
            while (i < Fields && fields[i] != key) ++i;
            if (i == Fields || !map.is_object()) return "invalid field " + key;
            if (map.obj_val.empty()) continue;
            if ((type != Container && (i == Default || i == Request)) || (type == Claim && i == Ratio))
                return key + " is not supported for " + target;
            for (const auto& [resource, value] : map.obj_val) {
                const bool external = resource == resources[1] || resource == "esp.io/psram";
                if (type == Claim ? resource != resources[2] : resource != resources[0] && !external)
                    return "unsupported " + target + " resource " + resource;
                auto& dest = (external ? psram : memory).values[i];
                if (dest != absent) return "duplicate " + key + " resource " + resource;
                const auto q = i == Ratio ? models::milli_quantity(&value) : models::quantity(&value);
                if (i == Ratio) {
                    if (!q.valid || q.value < 1000 || q.value > UINT64_C(1000) * UINT32_MAX || q.fractional)
                        return "maxLimitRequestRatio must be at least 1 with at most three decimal places";
                } else if (!q.valid || q.value > (type == Claim ? uint64_t(INT64_MAX) : uint64_t(UINT32_MAX)))
                    return key + "." + resource + " must be a non-negative byte quantity in range";
                dest = q.value;
                any = true;
            }
        }
        if (!any) return "at least one resource constraint is required";
        if (auto error = memory.validate(type, false); !error.empty()) return error;
        return psram.validate(type, true);
    }

    JsonValue normalized() const {
        JsonValue item;
        item.type = JsonType::Object;
        item.set("type", text(targets[type]));
        memory.emit(item, resources[type == Claim ? 2 : 0]);
        psram.emit(item, resources[1]);
        return item;
    }
};

// Walk one stored policy at a time. The store's visitor keeps a stable
// view through the last item. There is no separate policy cache to reset.
template<class Fn>
Status visit_items(Store& store, std::string_view ns, bool claims, Fn fn) {
    const auto prefix = str_cat({kLimitRangeRoot, ns, "/"});
    auto status = Status::Ok();
    auto scan = store.visit(prefix, [&](const std::string& key, const std::string& json) {
        JsonValue doc;
        std::string error;
        const auto* spec = models::parse_json(json, doc, error) ? doc.get("spec") : nullptr;
        const auto* items = spec ? spec->get("limits") : nullptr;
        if (!items || !items->is_array() || items->arr_val.empty()) {
            status = Status::InternalError("cannot read " + key);
            return false;
        }
        for (const auto& source : items->arr_val) {
            Item item;
            if (!item.read(source).empty()) {
                status = Status::InternalError("invalid stored LimitRange " + key);
                return false;
            }
            if ((item.type == Claim) != claims) continue;
            status = fn(item);
            if (!status.ok()) {
                status.message = str_cat({"LimitRange ", std::string_view(key).substr(prefix.size()), ": ", status.message});
                return false;
            }
        }
        return true;
    });
    return scan.ok() ? status : scan;
}

const JsonValue* resource_value(const JsonValue* res, const char* field, bool external) {
    const auto* list = res ? res->get(field) : nullptr;
    if (!list) return nullptr;
    if (!external) return list->get("memory");
    if (const auto* p = list->get("esp32.io/psram")) return p;
    return list->get("esp.io/psram");
}

// An explicit memory limit implies a matching request before LimitRange
// applies. Either spelling of an existing PSRAM reservation takes priority
// over the default for this non-overcommittable resource.
void apply_defaults(JsonValue& container, const Bounds& bounds, bool external) {
    const auto limit = bounds.values[Default];
    const auto request = bounds.values[Request];
    if (limit == absent && request == absent) return;
    auto& res = object(container, "resources");
    const auto* old_limit = resource_value(&res, "limits", external);
    const auto* old_request = resource_value(&res, "requests", external);
    const bool add_limit = !old_limit && limit != absent;
    const char* name = resources[external ? 1 : 0];
    if (external && (old_request || old_limit)) return;
    if (!old_request && request != absent) {
        auto value = old_limit ? *old_limit : text(byte_quantity(request));
        // The hardware grant list falls back to limits only when there is
        // no requests map. Carry those existing grants across when creating
        // the map. An explicit map, even an empty one, stays authoritative.
        const auto* req = res.get("requests");
        const auto* lim = res.get("limits");
        if ((!req || req->is_null()) && lim && lim->is_object()) res.set("requests", *lim);
        object(res, "requests").set(name, std::move(value));
    }
    if (add_limit) object(res, "limits").set(name, text(byte_quantity(limit)));
}

struct Consumption {
    uint64_t request{0}, limit{0};
    bool has_request{false}, has_limit{false};

    void read(const JsonValue& container, bool external) {
        const auto* res = container.get("resources");
        const auto* req = resource_value(res, "requests", external);
        const auto* lim = resource_value(res, "limits", external);
        if (!req) req = lim;
        if (external && !lim) lim = req;
        has_request = req != nullptr;
        has_limit = lim != nullptr;
        request = models::quantity(req).value;
        limit = models::quantity(lim).value;
    }

    std::string check(const Bounds& b, bool creating, bool external) const {
        const auto* v = b.values;
        if (creating && ((!has_limit && v[Default] != absent) || (!has_request && v[Request] != absent)))
            return "missing default resources";
        if (v[Min] != absent && ((!has_request && !external) || request < v[Min]))
            return "minimum request is " + byte_quantity(v[Min]);
        if (v[Max] != absent && ((!has_limit && !external) || limit > v[Max] || request > v[Max]))
            return "maximum limit is " + byte_quantity(v[Max]);
        if (v[Ratio] != absent && exceeds_ratio(request, limit, v[Ratio]))
            return "request and limit must be positive and satisfy maxLimitRequestRatio";
        return {};
    }
};

Status check_pod(const JsonValue& pod, const Item& item, bool creating) {
    const auto* spec = pod.get("spec");
    const auto* containers = spec ? spec->get("containers") : nullptr;
    if (!containers || !containers->is_array() || containers->arr_val.empty())
        return Status::InvalidArgument("cannot account for Pod containers");
    for (int i = 0; i < 2; ++i) {
        const auto& b = i ? item.psram : item.memory;
        if (b.values[Min] == absent && b.values[Max] == absent && b.values[Ratio] == absent &&
            (!creating || (b.values[Default] == absent && b.values[Request] == absent))) continue;
        Consumption total;
        total.has_limit = true;
        for (const auto& c : containers->arr_val) {
            Consumption one;
            one.read(c, i != 0);
            if (one.request > UINT32_MAX - total.request || one.limit > UINT32_MAX - total.limit)
                return Status::InvalidArgument("Pod exceeds 32-bit memory capacity");
            if (item.type == Container) {
                auto reason = one.check(b, creating, i != 0);
                if (!reason.empty())
                    return Status::Forbidden(str_cat({"container ", c.get_string("name"), " ", resources[i], ": ", reason}));
            } else {
                total.has_request |= one.has_request;
                total.has_limit &= one.has_limit;
                total.request += one.request;
                total.limit += one.limit;
            }
        }
        if (item.type == Pod) {
            auto reason = total.check(b, false, i != 0);
            if (!reason.empty()) return Status::Forbidden(str_cat({"Pod ", resources[i], ": ", reason}));
        }
    }
    return Status::Ok();
}

bool same_resources(const JsonValue& a, const JsonValue& b) {
    auto containers = [](const JsonValue& doc) {
        const auto* spec = doc.get("spec");
        return spec ? spec->get("containers") : nullptr;
    };
    auto* left = containers(a);
    auto* right = containers(b);
    if (!left || !right || left->arr_val.size() != right->arr_val.size()) return false;
    for (size_t i = 0; i < left->arr_val.size(); ++i) {
        const auto* x = left->arr_val[i].get("resources");
        const auto* y = right->arr_val[i].get("resources");
        if (x != y && (!x || !y || !models::json_equal(*x, *y))) return false;
    }
    return true;
}

} // namespace

Status prepare_limit_range(JsonValue& doc) {
    auto* spec = doc.get_mut("spec");
    auto* items = spec ? spec->get_mut("limits") : nullptr;
    if (!items || !items->is_array() || items->arr_val.empty())
        return Status::InvalidArgument("spec.limits must be a non-empty array");
    if (spec->obj_val.size() != 1) return Status::InvalidArgument("spec supports only limits");
    bool seen[3]{};
    for (size_t i = 0; i < items->arr_val.size(); ++i) {
        auto& source = items->arr_val[i];
        Item item;
        auto error = item.read(source);
        if (!error.empty()) return Status::InvalidArgument("spec.limits[" + std::to_string(i) + "]: " + error);
        if (seen[item.type]) return Status::InvalidArgument(str_cat({"duplicate LimitRange type ", targets[item.type]}));
        seen[item.type] = true;
        source = item.normalized();
    }
    doc.remove("status");
    return Status::Ok();
}

void set_admitted_overhead(Store& store, JsonValue& pod) {
    const auto image = models::required_image(pod);
    size_t remote = 0;
    if (image.required() && image.valid) {
        const auto* spec = pod.get("spec");
        const auto& ref = spec->get("containers")->arr_val.front().get("image")->str_val;
        const auto* local = runtime::ImageRegistry::instance().resolve(ref);
        // The same bytes may be embedded under a second module name.
        // Skip only an exact name/digest pair for this workload.
        const std::string identical = local && local->sha256
            ? std::string("\"embedded/") + local->name + "@sha256:" + local->sha256 + "\"" : "";
        const auto target = spec->get_string("nodeName");
        // Use one conservative estimate until binding. The common case is
        // a homogeneous fleet. Skip parsing Nodes with the same digest.
        store.visit("/registry/nodes/", [&](const std::string& key, const std::string& raw) {
            if ((!target.empty() && target != "<none>" && key != "/registry/nodes/" + target) ||
                raw.find(image.name) == std::string::npos || (!identical.empty() && raw.find(identical) != std::string::npos))
                return true;
            JsonValue node;
            std::string err;
            size_t size = 0;
            if (models::parse_json(raw, node, err) && models::match_image(image, node, &size) == models::ImageMatch::Available &&
                (!local || size > local->len)) remote = std::max(remote, size);
            return true;
        });
    }
    runtime::set_pod_overhead(pod, remote);
}

Status create_admitted_pod(Store& store, scheduler::Scheduler* scheduler, const std::string& key,
                           JsonValue&& pod, std::string* response, uint64_t* version, bool bind) {
    auto* spec = pod.get_mut("spec");
    auto* containers = spec ? spec->get_mut("containers") : nullptr;
    bool changed = false;
    auto applied = visit_items(store, namespaced_key(key).ns, false, [&](const Item& item) {
        if (item.type == Container && containers) {
            for (auto& c : containers->arr_val) {
                apply_defaults(c, item.memory, false);
                apply_defaults(c, item.psram, true);
            }
            changed = true;
        }
        return Status::Ok();
    });
    if (!applied.ok()) return applied;
    if (changed) {
        auto error = models::validate_pod_resources(*spec);
        if (!error.empty()) return Status::Forbidden("LimitRange defaults conflict with " + error);
    }
    set_admitted_overhead(store, pod);
    std::string manifest = pod.to_string();
    // The scheduler parses the admitted manifest while visiting existing
    // Pods. Release this tree first, especially for large env lists.
    pod = JsonValue{};
    auto result = scheduler ? scheduler->create_pod(key, manifest, version, bind) :
        store.put_extended(key, manifest, false, true, 0, version);
    if (result.ok() && response) *response = std::move(manifest);
    return result;
}

Status check_limit_ranges(Store& store, const NamespacedKey& scope,
                          const std::string& key, const std::string& json, bool exists) {
    const bool claim = scope.collection->prefix == std::string_view(models::kClaimPrefix);
    if (scope.collection->stage != SweepStage::Pods && (!claim || exists)) return Status::Ok();
    JsonValue next;
    bool loaded = false, unchanged = false;
    return visit_items(store, scope.ns, claim, [&](const Item& item) {
        if (!loaded) {
            std::string error;
            if (!models::parse_json(json, next, error)) return Status::InvalidArgument("cannot read resources");
            loaded = true;
            if (exists) {
                std::string old;
                JsonValue previous;
                auto read = store.get(key, old);
                if (!read.ok()) return read;
                if (!models::parse_json(old, previous, error)) return Status::InternalError("cannot read stored Pod");
                unchanged = same_resources(previous, next);
            }
        }
        if (unchanged) return Status::Ok();
        if (!claim) return check_pod(next, item, !exists);
        models::ClaimSpec pvc;
        if (auto error = pvc.parse(next); !error.empty()) return Status::InvalidArgument(error);
        Consumption storage{pvc.bytes, pvc.bytes, true, true};
        auto reason = storage.check(item.memory, false, false);
        return reason.empty() ? Status::Ok() : Status::Forbidden("PersistentVolumeClaim storage: " + reason);
    });
}

} // namespace kube32::controller
