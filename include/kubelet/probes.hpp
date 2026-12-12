#pragma once

#include "models/probe.hpp"

namespace kube32::runtime { struct ProbeRequest; }

namespace kube32::kubelet {

// Owned by one container incarnation. Only the kubelet mutates the
// schedule. A worker publishes one HTTP status on its request.
class ContainerProbes {
public:
    using Kind = models::ProbeKind;
    struct Update {
        Kind kind{Kind::Startup};
        int code{0};
        bool warning{false};
        bool stop{false};
        bool changed{false};
        std::string message() const;
    };

    ContainerProbes(std::shared_ptr<const models::ProbePlan> plan, uint64_t now_ms);
    bool started() const { return started_; }
    bool ready() const { return ready_; }
    const char* waiting_reason() const;
    Update observe(uint64_t now_ms, bool frozen);
    std::shared_ptr<runtime::ProbeRequest> start_due(uint64_t now_ms);
    uint64_t next_check(uint64_t now_ms) const;

private:
    struct Check {
        uint64_t due{UINT64_MAX};
        int32_t streak{0}; // positive for successes, negative for failures
        std::shared_ptr<runtime::ProbeRequest> pending;
    };
    Check& check(Kind k) { return checks_[static_cast<size_t>(k)]; }
    void enable(Kind k, uint64_t now_ms);
    void after_startup(uint64_t now_ms);

    std::shared_ptr<const models::ProbePlan> plan_;
    std::array<Check, 3> checks_;
    bool started_{false};
    bool ready_{false};
    bool frozen_{false};
};

} // namespace kube32::kubelet
