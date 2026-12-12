#pragma once

#include "api/route_handler.hpp"
#include "controller/namespace_controller.hpp"
#include "mem/monotonic_arena.hpp"
#include "storage/flash_log.hpp"

#include <cassert>
#include <iostream>

namespace kube32::test {

using api::HttpMethod;
using models::JsonValue;

inline JsonValue parse(const std::string& raw) {
    JsonValue doc;
    std::string error;
    assert(models::parse_json(raw, doc, error));
    return doc;
}

inline auto open_store(storage::FlashRegion* region = nullptr) {
    storage::StoreOptions options;
    options.enable_flash_persistence = region != nullptr;
    options.flash_region = region;
    auto store = storage::create_radix_store(options);
    if (region) assert(store->recover().ok());
    return store;
}

struct Cluster {
    std::unique_ptr<storage::Store> store;
    api::RouteHandler api;

    explicit Cluster(storage::FlashRegion* region = nullptr) : store(open_store(region)), api(*store) {}

    api::HttpResponse call(HttpMethod method, const std::string& path, const std::string& body = "") {
        mem::MonotonicArena arena;
        api::HttpRequest req;
        req.method = method;
        req.body = body;
        req.content_type = method == HttpMethod::Patch ? "application/merge-patch+json" : "application/json";
        api::normalize_uri(path, req.path, req.query_string);
        return api.handle_request(req, arena);
    }

    JsonValue ok(HttpMethod method, const std::string& path, const std::string& body = "") {
        auto reply = call(method, path, body);
        if (reply.status_code >= 300) std::cerr << path << " -> " << reply.body << "\n";
        assert(reply.status_code >= 200 && reply.status_code < 300);
        return parse(reply.body);
    }

    bool present(const std::string& key) {
        std::string json;
        return store->get(key, json).ok();
    }

    size_t count(const std::string& prefix) {
        std::vector<std::string> items;
        assert(store->list(prefix, items).ok());
        return items.size();
    }

    void drain() {
        for (int i = 0; i < 40; ++i)
            if (!controller::reconcile_namespaces(*store)) return;
        assert(false && "namespace did not finish deletion");
    }
};

} // namespace kube32::test
