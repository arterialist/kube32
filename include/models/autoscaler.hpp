#pragma once

#include "models/kube_models.hpp"

namespace kube32::models {

inline constexpr char kAutoscalers[] = "/registry/horizontalpodautoscalers/";
inline constexpr char kHpaVersion[] = "autoscaling/v2";
inline constexpr char kHpaKind[] = "HorizontalPodAutoscaler";

struct ResourceTarget {
    bool cpu{true};
    bool utilization{true};
    uint64_t target{80};  // percent, millicores, or bytes
    const char* name() const { return cpu ? "cpu" : "memory"; }
};

struct ScalingRule {
    bool percent;
    int32_t value;
    uint32_t period_ms;
};

struct ScalingDirection {
    enum Selection { Max, Min, Disabled } selection{Max};
    uint32_t window_ms{0};
    uint32_t tolerance_milli{100};
    std::vector<ScalingRule> policies;
};

struct AutoscalerPolicy {
    std::string kind;
    std::string name;
    int32_t minimum{1};
    int32_t maximum{0};
    std::vector<ResourceTarget> metrics;
    ScalingDirection up, down;

    std::string target_key(const std::string& ns) const;
};

void default_autoscaler(JsonValue& doc);
std::string autoscaler_policy(const JsonValue& doc, AutoscalerPolicy& out);

} // namespace kube32::models
