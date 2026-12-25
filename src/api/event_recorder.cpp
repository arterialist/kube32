#include "api/event_recorder.hpp"
#include "models/kube_models.hpp"
#include "models/finalizers.hpp"
#include "models/label_selector.hpp"
#include "osal/system.hpp"
#include "osal/thread.hpp"

#include <cstdio>

namespace kube32::api {

using models::jstr;
using models::jnum;

EventRecorder::EventRecorder(storage::Store& store, size_t max_events)
    : store_(store), max_(max_events == 0 ? 1 : max_events) {}

size_t EventRecorder::count() const {
    size_t n = 0;
    store_.visit("/registry/events/", [&n](const std::string&, const std::string&) { ++n; return true; });
    return n;
}

// The events are read in place: only the one found is copied
bool EventRecorder::find_duplicate(const std::string& ns, const EventSpec& spec, std::string& out_key, std::string& out_json, uint64_t& version) const {
    const std::string reason_needle = "\"reason\":\"" + spec.reason + "\"";
    const std::string name_needle = "\"name\":\"" + spec.involved.name + "\"";
    bool found = false;
    store_.visit_versioned("/registry/events/" + ns + "/", [&](const std::string& key, const std::string& j, uint64_t rv) {
        if (j.find(reason_needle) == std::string::npos || j.find(name_needle) == std::string::npos) return true;
        models::JsonValue doc;
        std::string err;
        if (!models::parse_json(j, doc, err) || !doc.is_object()) return true;
        const models::JsonValue* inv = doc.get("involvedObject");
        if (!inv || inv->get_string("kind", "") != spec.involved.kind || inv->get_string("name", "") != spec.involved.name) return true;
        // A replacement Pod can keep its name, but has its own events.
        if (inv->get_string("uid") != spec.involved.uid) return true;
        if (doc.get_string("reason", "") != spec.reason || doc.get_string("message", "") != spec.message) return true;
        if (doc.get_string("reportingComponent", "") != spec.component) return true;
        version = rv;
        out_key = key;
        out_json = j;
        found = true;
        return false;
    });
    return found;
}

// Drops the oldest events (lowest resourceVersion, the first in key order
// among equals) until `max_` are left; one key is copied per event dropped
bool EventRecorder::enforce_bound() {
    bool pruned = false;
    std::string oldest;
    for (;;) {
        size_t n = 0;
        uint64_t oldest_rv = ~0ULL;
        oldest.clear();
        store_.visit_versioned("/registry/events/", [&](const std::string& key, const std::string&, uint64_t rv) {
            ++n;
            if (rv < oldest_rv) {
                oldest_rv = rv;
                oldest = key;
            }
            return true;
        });
        if (n <= max_ || oldest.empty() || !store_.remove(oldest, oldest_rv).ok()) break;
        pruned = true;
        if (n == max_ + 1) break;
    }
    return pruned;
}

static std::string event_name_for(const std::string& involved_name) {
    // kube-apiserver names events "<object>.<hex nanotime>"; hex of the wall
    // clock (or uptime before it is set) keeps them unique and sortable.
    uint64_t stamp = osal::System::get_unix_time_ms();
    if (stamp == 0) stamp = osal::System::get_uptime_ms();
    char buf[24];
    snprintf(buf, sizeof(buf), "%llx", static_cast<unsigned long long>(stamp * 1000ULL + (osal::Thread::get_time_us() % 1000ULL)));
    return involved_name.substr(0, 253 - sizeof(buf)) + "." + buf;
}

std::string EventRecorder::record(const EventSpec& spec, uint64_t* out_version) {
    std::string out;
    if (out_version) *out_version = 0;
    store_event(spec.involved.namespace_name.empty() ? "default" : spec.involved.namespace_name, spec, out, out_version);
    return out;
}

storage::Status EventRecorder::store_event(const std::string& ns, const EventSpec& spec, std::string& stored, uint64_t* out_version) {
    stored.clear();
    if (out_version) *out_version = 0;
    if (!models::valid_namespace_name(ns) || spec.involved.name.empty() ||
        spec.involved.name.find_first_of("/%?#") != std::string::npos)
        return storage::Status::InvalidArgument("invalid involvedObject name or namespace");
    for (const unsigned char c : spec.involved.name)
        if (c <= 32 || c == 127) return storage::Status::InvalidArgument("invalid involvedObject name");
    std::string now = models::now_rfc3339();

    osal::LockGuard guard(mutex_);
    std::string dup_key, existing;
    uint64_t written = 0, version = 0;
    if (find_duplicate(ns, spec, dup_key, existing, version)) {
        models::JsonValue doc;
        std::string err;
        if (models::parse_json(existing, doc, err) && doc.is_object()) {
            doc.set("count", jnum(static_cast<double>(doc.get_int("count", 1) + 1)));
            if (!now.empty()) doc.set("lastTimestamp", jstr(now));
            std::string merged = doc.to_string();
            auto s = store_.put_extended(dup_key, merged, true, false, version, &written);
            if (s.ok()) {
                stored = storage::inject_resource_version(merged, written);
                if (out_version) *out_version = written;
            }
            return s;
        }
    }

    std::string name = event_name_for(spec.involved.name);
    std::string key = "/registry/events/" + ns + "/" + name;

    models::JsonValue doc(models::JsonType::Object);
    doc.set("kind", jstr("Event"));
    doc.set("apiVersion", jstr("v1"));
    models::JsonValue meta(models::JsonType::Object);
    meta.set("name", jstr(name));
    meta.set("namespace", jstr(ns));
    meta.set("uid", jstr(models::generate_uid()));
    if (!now.empty()) meta.set("creationTimestamp", jstr(now));
    doc.set("metadata", std::move(meta));
    models::JsonValue inv(models::JsonType::Object);
    inv.set("kind", jstr(spec.involved.kind));
    if (!spec.involved.namespace_name.empty()) inv.set("namespace", jstr(spec.involved.namespace_name));
    inv.set("name", jstr(spec.involved.name));
    if (!spec.involved.uid.empty()) inv.set("uid", jstr(spec.involved.uid));
    inv.set("apiVersion", jstr(spec.involved.api_version));
    doc.set("involvedObject", std::move(inv));
    doc.set("reason", jstr(spec.reason));
    doc.set("message", jstr(spec.message));
    models::JsonValue src(models::JsonType::Object);
    src.set("component", jstr(spec.component));
    if (!spec.host.empty()) src.set("host", jstr(spec.host));
    doc.set("source", std::move(src));
    if (!now.empty()) {
        doc.set("firstTimestamp", jstr(now));
        doc.set("lastTimestamp", jstr(now));
    }
    doc.set("count", jnum(1));
    doc.set("type", jstr(spec.warning ? "Warning" : "Normal"));
    doc.set("reportingComponent", jstr(spec.component));
    if (!spec.host.empty()) doc.set("reportingInstance", jstr(spec.host));
    if (spec.passthrough.is_object()) {
        for (const auto& kv : spec.passthrough.members()) doc.set(kv.first, kv.second);
    }

    std::string json = doc.to_string();
    auto s = store_.put_extended(key, json, false, false, 0, &written);
    if (s.ok()) {
        stored = storage::inject_resource_version(json, written);
        const bool pruned = enforce_bound();
        if (out_version && !pruned) *out_version = written;
    }
    return s;
}

bool EventRecorder::admit(const std::string& event_json, std::string& out_stored, std::string& err) {
    auto s = admit_in_namespace("", event_json, out_stored);
    err = std::move(s.message);
    return s.ok();
}

storage::Status EventRecorder::admit_in_namespace(const std::string& ns, const std::string& event_json, std::string& out_stored) {
    models::JsonValue doc;
    std::string err;
    if (!models::parse_json(event_json, doc, err) || !doc.is_object()) return storage::Status::InvalidArgument("expected an Event object");
    const models::JsonValue* inv = doc.get("involvedObject");
    const models::JsonValue* meta = doc.get("metadata");
    if (models::has_finalizers(meta)) return storage::Status::InvalidArgument("ephemeral Events do not support finalizers");
    if (!inv || !inv->is_object()) return storage::Status::InvalidArgument("involvedObject is required");
    EventSpec spec;
    spec.involved.kind = inv->get_string("kind", "");
    spec.involved.name = inv->get_string("name", "");
    spec.involved.namespace_name = inv->get_string("namespace", "");
    spec.involved.uid = inv->get_string("uid", "");
    spec.involved.api_version = inv->get_string("apiVersion", "v1");
    if (spec.involved.name.empty()) return storage::Status::InvalidArgument("involvedObject.name is required");
    spec.reason = doc.get_string("reason", "");
    spec.message = doc.get_string("message", "");
    spec.warning = doc.get_string("type", "Normal") == "Warning";
    const models::JsonValue* src = doc.get("source");
    spec.component = doc.get_string("reportingComponent", src ? src->get_string("component", "") : "");
    spec.host = doc.get_string("reportingInstance", src ? src->get_string("host", "") : "");
    spec.passthrough.reset(models::JsonType::Object);
    for (const char* field : {"action", "related", "eventTime", "series"}) {
        if (const models::JsonValue* v = doc.get(field)) spec.passthrough.set(field, *v);
    }
    const auto declared = meta ? meta->get_string("namespace") : "";
    auto space = ns.empty() ? declared : ns;
    if (space.empty()) space = spec.involved.namespace_name.empty() ? "default" : spec.involved.namespace_name;
    if ((!declared.empty() && space != declared) ||
        (!spec.involved.namespace_name.empty() && space != spec.involved.namespace_name))
        return storage::Status::InvalidArgument("Event and involvedObject must match the requested namespace");
    return store_event(space, spec, out_stored);
}

std::string EventRecorder::to_events_v1(const std::string& core_json) {
    models::JsonValue doc;
    std::string err;
    if (!models::parse_json(core_json, doc, err) || !doc.is_object()) return core_json;
    models::JsonValue out(models::JsonType::Object);
    out.set("kind", jstr("Event"));
    out.set("apiVersion", jstr("events.k8s.io/v1"));
    if (const auto* m = doc.get("metadata")) out.set("metadata", *m);
    if (const auto* inv = doc.get("involvedObject")) out.set("regarding", *inv);
    if (const auto* rel = doc.get("related")) out.set("related", *rel);
    if (!doc.get_string("action", "").empty()) out.set("action", jstr(doc.get_string("action", "")));
    out.set("reason", jstr(doc.get_string("reason", "")));
    out.set("note", jstr(doc.get_string("message", "")));
    out.set("type", jstr(doc.get_string("type", "Normal")));
    out.set("reportingController", jstr(doc.get_string("reportingComponent", "")));
    out.set("reportingInstance", jstr(doc.get_string("reportingInstance", "")));
    std::string first = doc.get_string("firstTimestamp", "");
    std::string last = doc.get_string("lastTimestamp", "");
    int64_t count = doc.get_int("count", 1);
    const std::string event_time = doc.get_string("eventTime", first);
    if (!event_time.empty()) out.set("eventTime", jstr(event_time));
    if (count > 1) {
        models::JsonValue series(models::JsonType::Object);
        series.set("count", jnum(static_cast<double>(count)));
        if (!last.empty()) series.set("lastObservedTime", jstr(last));
        out.set("series", std::move(series));
    }
    if (!first.empty()) out.set("deprecatedFirstTimestamp", jstr(first));
    if (!last.empty()) out.set("deprecatedLastTimestamp", jstr(last));
    out.set("deprecatedCount", jnum(static_cast<double>(count)));
    if (const auto* src = doc.get("source")) out.set("deprecatedSource", *src);
    return out.to_string();
}

} // namespace kube32::api
