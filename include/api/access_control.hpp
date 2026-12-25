#pragma once

#include "api/http_types.hpp"
#include "models/rbac.hpp"
#include "osal/sha256.hpp"
#include "storage/store.hpp"

#include <atomic>
#include <list>
#include <memory>
#include <mutex>

namespace kube32::api {

enum class RouteCategory;
struct RouteMatch;

// A stream keeps the expiry and the policy version it was authorized
// against. It never retains a bearer token or a pointer to the HTTP worker.
struct StreamGrant {
    std::shared_ptr<std::atomic<uint32_t>> policy;
    std::shared_ptr<std::atomic<bool>> revoked;
    uint32_t version{0};
    uint64_t deadline_ms{0}, expires_ms{0};

    bool valid() const;
};

struct Account {
    std::string ns, name, uid;
    StreamGrant grant;
};

std::string_view bearer_value(const HttpRequest& req);

// Only present when the operator configured the administrative token.
// Delegated credentials are opaque and boot-local. Only digests reside
// in RAM and every use checks the current account UID and current Roles.
class AccessControl {
public:
    explicit AccessControl(storage::Store& store);
    ~AccessControl();
    bool authenticate(const HttpRequest& req, Account& result);
    bool permits(const Account& account, const HttpRequest& req, const RouteMatch& route);
    HttpResponse issue(const HttpRequest& req, const RouteMatch& route, bool dry_run);
    static HttpResponse review(const HttpRequest& req, RouteCategory category, AccessControl* access, const Account* account);

private:
    struct Credential {
        osal::Sha256::Digest digest;
        Account account;
        std::string key, bound_key, bound_uid;
    };
    struct RulesCacheEntry {
        std::string account_ns;
        std::string account_name;
        std::string target_ns;
        std::shared_ptr<const std::vector<models::JsonValue>> rules;
    };

    bool allows(const Account& account, const models::ResourceAccess& request);
    bool rules(const Account& account, std::string_view ns, const models::ResourceAccess* request, std::string* summary);
    storage::Store& store_;
    std::shared_ptr<std::atomic<uint32_t>> policy_;
    uint32_t observer_{0};
    std::mutex mutex_;
    std::list<Credential> credentials_;
    uint32_t rules_cache_version_{0};
    std::vector<RulesCacheEntry> rules_cache_;
};

} // namespace kube32::api
