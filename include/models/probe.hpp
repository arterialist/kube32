#pragma once

#include "models/kube_models.hpp"

#include <array>

namespace kube32::models {

enum class ProbeKind { Startup, Readiness, Liveness };

struct HttpProbe {
    std::string path; // empty when absent
    uint32_t initial_delay{0};
    uint32_t period{10};
    uint32_t timeout{1};
    uint32_t successes{1};
    uint32_t failures{3};
    uint16_t port{0};
};

struct ProbePlan {
    std::array<HttpProbe, 3> checks;
    const HttpProbe& operator[](ProbeKind kind) const { return checks[static_cast<size_t>(kind)]; }
};

// Admission and the kubelet resolve the same logical port and defaults.
std::string parse_probes(const JsonValue& spec, std::shared_ptr<const ProbePlan>& out);
bool same_probes(const ProbePlan* a, const ProbePlan* b);

} // namespace kube32::models
