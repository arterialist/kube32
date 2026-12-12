#pragma once

#include "models/kube_models.hpp"

namespace kube32::models {

inline constexpr char kClaimProtection[] = "kubernetes.io/pvc-protection";

// A supplied allow-list means deletion has begun. It may be empty.
std::string validate_finalizers(const JsonValue* list, const JsonValue* allowed = nullptr, bool namespace_spec = false);
bool has_finalizers(const JsonValue* metadata, std::string_view except = {});
bool has_finalizer(const JsonValue* metadata, std::string_view name);
bool release_finalizer(JsonValue& metadata, std::string_view name);
bool pod_stopped(const JsonValue& pod);
void mark_pod_stopped(JsonValue& pod, const char* reason);

// Capture only the protected fields before an in-place JSON patch.
class FinalizerGuard {
public:
    explicit FinalizerGuard(const JsonValue* before, bool pod = false);
    std::string validate(const JsonValue* after) const;
    bool released(const JsonValue* after) const;
private:
    bool deleting_{false};
    bool pod_{false};
    std::string job_uid_;
    std::string timestamp_;
    int64_t grace_{-1};
    JsonValue allowed_;
};

} // namespace kube32::models
