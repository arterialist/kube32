#include "api/access_control.hpp"
#include "api/route_handler.hpp"
#include "api/selectors.hpp"
#include "models/json_view.hpp"
#include "models/label_selector.hpp"
#include "osal/system.hpp"
#include "osal/tls.hpp"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <set>

namespace kube32::api {
namespace {

using models::JsonValue;
using models::ResourceAccess;
using osal::Sha256;
using osal::System;
using Cat = RouteCategory;
constexpr size_t kMaxCredentials = 32;
constexpr std::string_view kPrefix = "k32sa.";
constexpr std::string_view kAudience = "https://kube32-apiserver";

HttpResponse invalid(std::string_view reason) {
    return RouteHandler::make_status(422, "Invalid", reason);
}

HttpResponse unavailable(std::string_view reason) {
    return RouteHandler::make_status(503, "ServiceUnavailable", reason);
}

std::string_view field(const JsonValue& v, std::string_view key) {
    const auto* item = v.get(key);
    return item && item->is_string() ? std::string_view(item->string()) : std::string_view();
}

std::string json_text(std::string_view s) {
    return models::jstr(s).to_string();
}

bool active(const StreamGrant& grant, uint64_t uptime, uint64_t utc) {
    return !grant.revoked->load() && utc && utc < grant.expires_ms && uptime < grant.deadline_ms;
}

// UID lookups never need the Pod template or a Secret's data.
storage::Status identity(storage::Store& store, const std::string& key, std::string& uid) {
    auto result = storage::Status::NotFound();
    auto read = store.visit(key, [&](const std::string& path, const std::string& raw) {
        if (path != key) return true;
        JsonValue meta;
        std::string err;
        if (!models::parse_json(models::member_view(raw, "metadata"), meta, err) || (uid = meta.get_string("uid")).empty())
            result = storage::Status::InternalError("Cannot read identity");
        else if (!models::deleting(&meta)) result = storage::Status::Ok();
        return false;
    });
    return read.ok() ? result : read;
}

bool equal_digest(const Sha256::Digest& a, const Sha256::Digest& b) {
    unsigned diff = 0;
    for (size_t i = 0; i < a.size(); ++i) diff |= a[i] ^ b[i];
    return !diff;
}

bool valid_digest(const Sha256::Digest& bytes) {
    // A failed hardware operation must never become a usable credential.
    return std::any_of(bytes.begin(), bytes.end(), [](auto b) { return b != 0; });
}

bool read_only(HttpMethod method) { return method == HttpMethod::Get || method == HttpMethod::Head; }

bool review_resource(const ResourceAccess& a) {
    return a.verb == "create" && a.subresource.empty() &&
        ((a.group == "authentication.k8s.io" && a.resource == "selfsubjectreviews") ||
         (a.group == "authorization.k8s.io" && (a.resource == "selfsubjectaccessreviews" ||
                                                 a.resource == "selfsubjectrulesreviews")));
}

bool discovery(Cat c) {
    switch (c) {
        case Cat::DiscoveryVersion: case Cat::DiscoveryApi: case Cat::DiscoveryApis: case Cat::DiscoveryApiV1:
        case Cat::DiscoveryGroup: case Cat::DiscoveryGroupVersion: case Cat::DiscoveryOpenApiV3: case Cat::Health:
            return true;
        default: return false;
    }
}

} // namespace

std::string_view bearer_value(const HttpRequest& req) {
    std::string_view h = req.authorization;
    while (!h.empty() && h.front() == ' ') h.remove_prefix(1);
    constexpr std::string_view scheme = "bearer ";
    if (h.size() < scheme.size()) return {};
    for (size_t i = 0; i < scheme.size(); ++i)
        if (std::tolower(static_cast<unsigned char>(h[i])) != scheme[i]) return {};
    h.remove_prefix(scheme.size());
    while (!h.empty() && h.front() == ' ') h.remove_prefix(1);
    while (!h.empty() && h.back() == ' ') h.remove_suffix(1);
    return h;
}

bool StreamGrant::valid() const {
    return !policy || (policy->load() == version && active(*this, System::get_uptime_ms(), System::get_unix_time_ms()));
}

AccessControl::AccessControl(storage::Store& store) : store_(store), policy_(std::make_shared<std::atomic<uint32_t>>(0)) {
    uint64_t revision = 0;
    // Invalidate grants at the same revision boundary as the store change.
    // The observer runs under the store lock. Never call the store while
    // holding the credential lock, including in issue() and authenticate().
    observer_ = store_.observe_revisions("/registry/", [this](const storage::RevisionEvent& event) {
        const auto& key = event->key;
        if (key.rfind(models::kRoles, 0) == 0 || key.rfind(models::kRoleBindings, 0) == 0) {
            policy_->fetch_add(1);
            return;
        }
        if (key.rfind(models::kServiceAccounts, 0) != 0 && key.rfind("/registry/pods/", 0) != 0 &&
            key.rfind("/registry/secrets/", 0) != 0) return;
        std::lock_guard<std::mutex> guard(mutex_);
        for (const auto& token : credentials_) {
            if (token.key != key && token.bound_key != key) continue;
            if (event->type != storage::WatchEventType::Deleted) {
                const auto meta = models::member_view(event->json, "metadata");
                const auto stamp = models::member_view(meta, "deletionTimestamp");
                const auto grace = models::member_view(meta, "deletionGracePeriodSeconds");
                const auto uid = models::member_view(meta, "uid");
                const auto& expected = token.key == key ? token.account.uid : token.bound_uid;
                if ((stamp.empty() || stamp == "null" || stamp == "\"\"") && (grace.empty() || grace == "null") &&
                    uid.size() == expected.size() + 2 && uid.front() == '"' && uid.back() == '"' &&
                    uid.substr(1, expected.size()) == expected) continue;
            }
            token.account.grant.revoked->store(true);
        }
    }, revision);
}

AccessControl::~AccessControl() {
    store_.unwatch(observer_);
    policy_->fetch_add(1);
}

bool AccessControl::authenticate(const HttpRequest& req, Account& result) {
    if (!req.tls || !observer_) return false;
    auto raw = bearer_value(req);
    if (raw.size() != kPrefix.size() + 64 || raw.substr(0, kPrefix.size()) != kPrefix) return false;
    const auto digest = Sha256::of(raw.data(), raw.size());
    if (!valid_digest(digest)) return false;
    Credential candidate;
    bool found = false;
    {
        std::lock_guard<std::mutex> guard(mutex_);
        for (const auto& token : credentials_) {
            if (!equal_digest(token.digest, digest)) continue;
            candidate = token;
            found = true;
            break;
        }
    }
    if (!found) return false;
    auto& grant = candidate.account.grant;
    grant.version = policy_->load();
    if (!grant.valid()) return false;
    std::string uid;
    if (!identity(store_, candidate.key, uid).ok() || uid != candidate.account.uid) return false;
    if (!candidate.bound_key.empty() && (!identity(store_, candidate.bound_key, uid).ok() || uid != candidate.bound_uid)) return false;
    if (!grant.valid()) return false;
    result = std::move(candidate.account);
    return true;
}

HttpResponse AccessControl::issue(const HttpRequest& req, const RouteMatch& route, bool dry_run) {
    if (req.method != HttpMethod::Post)
        return RouteHandler::make_status(405, "MethodNotAllowed", "TokenRequest requires POST");
    if (!req.tls) return RouteHandler::make_status(403, "Forbidden", "Use HTTPS to request a token");
    if (!observer_) return unavailable("The policy observer is unavailable");
    if (dry_run) return RouteHandler::make_status(400, "BadRequest", "TokenRequest does not support dryRun");
    JsonValue doc;
    std::string err;
    if (!models::parse_json(req.body, doc, err) || !doc.is_object() || doc.get_string("kind", "TokenRequest") != "TokenRequest" ||
        doc.get_string("apiVersion", "authentication.k8s.io/v1") != "authentication.k8s.io/v1")
        return RouteHandler::make_status(400, "BadRequest", "Expected an authentication.k8s.io/v1 TokenRequest");
    const auto* spec = doc.get("spec");
    if (!spec || !spec->is_object()) return invalid("spec is required");
    if (const auto* claims = spec->get("attestations"); claims && !claims->is_null() &&
        (!claims->is_object() || !claims->members().empty())) return invalid("spec.attestations is not supported");
    if (const auto* aud = spec->get("audiences"); aud && !aud->is_null()) {
        if (!aud->is_array() || aud->items().size() > 1 ||
            (!aud->items().empty() && aud->items().front().string() != kAudience))
            return invalid("spec.audiences must be empty or contain only https://kube32-apiserver");
    }
    int64_t seconds = 3600;
    if (const auto* duration = spec->get("expirationSeconds"); duration && !duration->is_null()) {
        if (!duration->is_number() || duration->number() < 1 || duration->number() != std::floor(duration->number()))
            return invalid("spec.expirationSeconds must be a positive integer");
        seconds = std::min<int64_t>(86400, spec->get_int("expirationSeconds"));
    }
    Credential token;
    std::string bound_ref;
    auto& account = token.account;
    account.ns = route.namespace_name;
    account.name = route.resource_name;
    token.key = models::kServiceAccounts + account.ns + "/" + account.name;
    auto read = identity(store_, token.key, account.uid);
    if (read.code == storage::StatusCode::NotFound)
        return RouteHandler::make_status(404, "NotFound", "ServiceAccount not found", account.name, "serviceaccounts");
    if (!read.ok()) return unavailable("Cannot verify the ServiceAccount");
    if (const auto* bound = spec->get("boundObjectRef"); bound && !bound->is_null()) {
        const auto kind = bound->get_string("kind");
        const auto name = bound->get_string("name");
        if ((kind != "Pod" && kind != "Secret") || (bound->get("apiVersion") && field(*bound, "apiVersion") != "v1") ||
            name.empty() || name.find('/') != std::string::npos)
            return invalid("spec.boundObjectRef must identify a Pod or Secret in the account namespace");
        token.bound_key = (kind == "Pod" ? "/registry/pods/" : "/registry/secrets/") + account.ns + "/" + name;
        read = identity(store_, token.bound_key, token.bound_uid);
        if (read.code == storage::StatusCode::NotFound)
            return RouteHandler::make_status(404, "NotFound", "Bound object not found");
        if (!read.ok()) return unavailable("Cannot verify the bound object");
        const auto* uid = bound->get("uid");
        if (uid && (!uid->is_string() || (!uid->string().empty() && uid->string() != token.bound_uid)))
            return RouteHandler::make_status(409, "Conflict", "Bound object UID does not match");
        bound_ref = R"(,"boundObjectRef":{"kind":")" + kind + R"(","apiVersion":"v1","name":)" +
                          json_text(name) + R"(,"uid":)" + json_text(token.bound_uid) + "}";
    }
    const auto utc = System::get_unix_time_ms(), uptime = System::get_uptime_ms();
    if (!utc) return unavailable("Set the control plane clock before requesting a token");
    const auto duration_ms = static_cast<uint64_t>(seconds) * 1000;
    auto& grant = account.grant;
    grant.policy = policy_;
    grant.revoked = std::make_shared<std::atomic<bool>>(false);
    grant.expires_ms = utc + duration_ms;
    grant.deadline_ms = uptime + duration_ms;
    Sha256::Digest random{};
    if (!req.tls->random_bytes(random.data(), random.size()) || !valid_digest(random)) return unavailable("Token generator unavailable");
    auto value = std::string(kPrefix) + Sha256::hex(random);
    token.digest = Sha256::of(value.data(), value.size());
    if (!valid_digest(token.digest)) return unavailable("Cannot register a credential");
    HttpResponse result;
    result.status_code = 201;
    result.no_store = true;
    result.body = R"({"kind":"TokenRequest","apiVersion":"authentication.k8s.io/v1","spec":{"audiences":[")" +
        std::string(kAudience) + R"("],"expirationSeconds":)" + std::to_string(seconds) +
        bound_ref + R"(},"status":{"expirationTimestamp":")" + models::format_rfc3339(grant.expires_ms) +
        R"(","token":")" + value + R"("}})";
    {
        std::lock_guard<std::mutex> guard(mutex_);
        credentials_.remove_if([&](const auto& t) { return !active(t.account.grant, uptime, utc); });
        if (credentials_.size() >= kMaxCredentials)
            return RouteHandler::make_status(429, "TooManyRequests", "All 32 token slots are occupied");
        for (const auto& old : credentials_)
            if (equal_digest(old.digest, token.digest)) return unavailable("Token generator returned duplicate data");
        credentials_.push_back(std::move(token));
    }
    return result;
}

// Snapshot one binding or role at a time. A version change between the
// scans invalidates the result, including a role deletion and re-creation.
bool AccessControl::rules(const Account& account, std::string_view ns, const ResourceAccess* request, std::string* summary) {
    if (!models::valid_namespace_name(ns)) return false;
    const uint32_t pv = policy_->load();
    std::shared_ptr<const std::vector<JsonValue>> cached;
    {
        std::lock_guard<std::mutex> guard(mutex_);
        if (rules_cache_version_ != pv) {
            rules_cache_.clear();
            rules_cache_version_ = pv;
        } else {
            for (const auto& entry : rules_cache_) {
                if (entry.account_ns == account.ns && entry.account_name == account.name && entry.target_ns == ns) {
                    cached = entry.rules;
                    break;
                }
            }
        }
    }
    if (!cached) {
        std::set<std::string> roles;
        bool valid = true;
        auto scan = store_.visit(models::kRoleBindings + std::string(ns) + "/", [&](const auto&, const std::string& raw) {
            JsonValue binding;
            std::string why;
            if (!models::parse_json(raw, binding, why)) return valid = false;
            if (models::applies_to(binding, account.ns, account.name))
                roles.insert(binding.get("roleRef")->get_string("name"));
            return true;
        });
        if (!scan.ok() || !valid) return false;
        auto collected = std::make_shared<std::vector<JsonValue>>();
        for (const auto& role_name : roles) {
            if (role_name.empty() || role_name.find('/') != std::string::npos) return false;
            std::string raw, why;
            auto read = store_.get(models::kRoles + std::string(ns) + "/" + role_name, raw);
            if (read.code == storage::StatusCode::NotFound) continue;
            JsonValue role;
            if (!read.ok() || !models::parse_json(raw, role, why) || !role.get("metadata")) return false;
            if (models::deleting(role.get("metadata"))) continue;
            const auto* list = role.get("rules");
            if (!list) continue;
            for (const auto& rule : list->items()) collected->push_back(rule);
        }
        cached = collected;
        if (policy_->load() == pv) {
            std::lock_guard<std::mutex> guard(mutex_);
            if (rules_cache_version_ != pv) {
                rules_cache_.clear();
                rules_cache_version_ = pv;
            }
            bool exists = false;
            for (const auto& entry : rules_cache_) {
                if (entry.account_ns == account.ns && entry.account_name == account.name && entry.target_ns == ns) {
                    exists = true;
                    break;
                }
            }
            if (!exists) {
                constexpr size_t kMaxRulesCache = 16;
                if (rules_cache_.size() >= kMaxRulesCache) rules_cache_.erase(rules_cache_.begin());
                rules_cache_.push_back({account.ns, account.name, std::string(ns), cached});
            }
        }
    }
    for (const auto& rule : *cached) {
        if (request && models::rule_allows(rule, *request)) return account.grant.valid();
        if (summary) {
            if (!summary->empty()) *summary += ',';
            *summary += rule.to_string();
        }
    }
    return !request && account.grant.valid();
}

bool AccessControl::allows(const Account& account, const ResourceAccess& request) {
    if (review_resource(request)) return account.grant.valid();
    if (models::administrator_only(request)) return false;
    return rules(account, request.ns, &request, nullptr);
}

bool AccessControl::permits(const Account& account, const HttpRequest& req, const RouteMatch& route) {
    const auto cat = route.category;
    if (discovery(cat)) return read_only(req.method);
    if (cat == Cat::SelfSubjectAccessReviews || cat == Cat::SelfSubjectRulesReviews || cat == Cat::SelfSubjectReviews)
        return req.method == HttpMethod::Post;
    // Only explicitly described namespaced resources are delegable.
    // Derive attributes from the same match the handler will dispatch.
    ResourceAccess a{route.namespace_name, {}, {}, {}, route.subresource, route.resource_name};
    if (!models::valid_namespace_name(a.ns) || a.name.find('/') != std::string_view::npos) return false;
    ResourceInfo info;
    const bool stored = RouteHandler::resource_info(cat, info);
    if (stored) {
        if (!info.namespaced) return false;
        const std::string_view version = info.api_version;
        if (auto slash = version.find('/'); slash != std::string_view::npos) a.group = version.substr(0, slash);
        if (route.api_group == "events.k8s.io") a.group = route.api_group;
        a.resource = info.plural;
    } else {
        switch (cat) {
            case Cat::PodEviction: a.resource = "pods"; break;
            case Cat::DeviceActivate: a.group = "kube32.io"; a.resource = "devices"; break;
            case Cat::EndpointsCollection: case Cat::EndpointsItem: a.resource = "endpoints"; break;
            case Cat::EndpointSlicesCollection: case Cat::EndpointSliceItem:
                a.group = "discovery.k8s.io"; a.resource = "endpointslices"; break;
            case Cat::MetricsPods: case Cat::MetricsPodItem: a.group = "metrics.k8s.io"; a.resource = "pods"; break;
            default: return false;
        }
    }
    switch (cat) {
        case Cat::QuotaStatus: case Cat::ClaimStatus: case Cat::ReplicaSetStatus: case Cat::DaemonSetStatus:
        case Cat::JobStatus: case Cat::CronJobStatus: case Cat::PodDisruptionBudgetStatus:
        case Cat::DeviceStatus: case Cat::CheckpointStatus: case Cat::PodStatus: case Cat::DeploymentStatus:
            a.subresource = "status";
            break;
        default: break;
    }
    if (a.name.empty() && !a.subresource.empty()) return false;
    ListSelector selector;
    if (read_only(req.method)) {
        const bool watch = req.method == HttpMethod::Get && query_flag(req.query_string, "watch");
        if (watch && (!a.name.empty() || !stored)) return false;
        a.verb = watch ? "watch" : a.name.empty() ? "list" : "get";
        // A name-restricted Role can list/watch only with an exact
        // metadata.name selector enforced by the storage list/stream.
        if (a.name.empty() && stored && !req.query_string.empty()) {
            std::string error;
            if (!ListSelector::from_query(req.query_string, selector, error)) return false;
            for (const auto& f : selector.fields()) {
                if (f.path == "metadata.name" && f.equals) { a.name = f.value; break; }
            }
        }
    } else if (req.method == HttpMethod::Post) a.verb = "create";
    else if (req.method == HttpMethod::Patch) a.verb = "patch";
    else if (req.method == HttpMethod::Put) a.verb = "update";
    else if (req.method == HttpMethod::Delete) a.verb = a.name.empty() ? "deletecollection" : "delete";
    else return false;
    return allows(account, a);
}

HttpResponse AccessControl::review(const HttpRequest& req, RouteCategory category, AccessControl* access, const Account* account) {
    if (req.method != HttpMethod::Post)
        return RouteHandler::make_status(405, "MethodNotAllowed", "Reviews require POST");
    HttpResponse resp;
    resp.status_code = 201;
    if (category == Cat::SelfSubjectReviews) {
        std::string info;
        if (account) {
            auto name = "system:serviceaccount:" + account->ns + ":" + account->name;
            info = R"({"username":)" + json_text(name) + R"(,"uid":)" + json_text(account->uid) +
                R"(,"groups":["system:serviceaccounts","system:serviceaccounts:)" + account->ns + R"(","system:authenticated"]})";
        } else if (access) {
            info = R"({"username":"kube32:admin","groups":["system:authenticated"]})";
        } else info = R"({"username":"system:anonymous","groups":["system:unauthenticated"]})";
        resp.body = R"({"apiVersion":"authentication.k8s.io/v1","kind":"SelfSubjectReview","status":{"userInfo":)" + info + "}}";
        return resp;
    }
    JsonValue doc;
    std::string why;
    if (!models::parse_json(req.body, doc, why) || !doc.get("spec"))
        return RouteHandler::make_status(400, "BadRequest", "Expected a review with spec");
    const auto& spec = *doc.get("spec");
    if (category == Cat::SelfSubjectRulesReviews) {
        std::string list, urls;
        if (account) {
            const auto ns = field(spec, "namespace");
            if (!models::valid_namespace_name(ns)) return invalid("spec.namespace is required");
            if (!access->rules(*account, ns, nullptr, &list)) return unavailable("Cannot read effective permissions");
            if (!list.empty()) list += ',';
            list += R"({"verbs":["create"],"apiGroups":["authorization.k8s.io"],"resources":["selfsubjectaccessreviews","selfsubjectrulesreviews"]},)"
                    R"({"verbs":["create"],"apiGroups":["authentication.k8s.io"],"resources":["selfsubjectreviews"]})";
            urls = R"({"verbs":["get"],"nonResourceURLs":["/api","/api/v1","/apis","/apis/*","/openapi/*","/version","/healthz","/livez","/readyz"]})";
        } else {
            list = R"({"verbs":["*"],"apiGroups":["*"],"resources":["*"]})";
            urls = R"({"verbs":["*"],"nonResourceURLs":["*"]})";
        }
        resp.body = R"({"kind":"SelfSubjectRulesReview","apiVersion":"authorization.k8s.io/v1","status":{"resourceRules":[)" +
            list + R"(],"nonResourceRules":[)" + urls + R"(],"incomplete":false}})";
        return resp;
    }
    const auto* resource = spec.get("resourceAttributes");
    const auto* nonresource = spec.get("nonResourceAttributes");
    if ((resource == nullptr) == (nonresource == nullptr) || (resource && !resource->is_object()) ||
        (nonresource && !nonresource->is_object()))
        return invalid("Set exactly one of resourceAttributes or nonResourceAttributes");
    bool allowed = !account;
    if (account && resource) {
        ResourceAccess a{field(*resource, "namespace"), field(*resource, "verb"), field(*resource, "group"),
                         field(*resource, "resource"), field(*resource, "subresource"), field(*resource, "name")};
        allowed = access->allows(*account, a);
    } else if (account && nonresource) {
        allowed = field(*nonresource, "verb") == "get" && discovery(RouteHandler::match_route(field(*nonresource, "path")).category);
    }
    resp.body = R"({"kind":"SelfSubjectAccessReview","apiVersion":"authorization.k8s.io/v1","status":{"allowed":)";
    resp.body += allowed ? R"(true,"reason":"Allowed"}})" : R"(false,"reason":"No matching permission"}})";
    return resp;
}

} // namespace kube32::api
