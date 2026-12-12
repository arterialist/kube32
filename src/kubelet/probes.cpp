#include "kubelet/probes.hpp"
#include "runtime/app_pod.hpp"

#include <algorithm>

namespace kube32::kubelet {
using runtime::ProbeRequest;

ContainerProbes::ContainerProbes(std::shared_ptr<const models::ProbePlan> plan, uint64_t now_ms)
    : plan_(std::move(plan)) {
    if ((*plan_)[Kind::Startup].path.empty()) after_startup(now_ms);
    else enable(Kind::Startup, now_ms);
}

void ContainerProbes::enable(Kind k, uint64_t now_ms) {
    const auto& spec = (*plan_)[k];
    if (!spec.path.empty()) check(k).due = now_ms + spec.initial_delay * 1000ULL;
}

void ContainerProbes::after_startup(uint64_t now_ms) {
    started_ = true;
    ready_ = (*plan_)[Kind::Readiness].path.empty();
    check(Kind::Startup).due = UINT64_MAX;
    enable(Kind::Readiness, now_ms);
    enable(Kind::Liveness, now_ms);
}

const char* ContainerProbes::waiting_reason() const {
    if (!started_) return "StartupProbePending";
    return checks_[static_cast<size_t>(Kind::Readiness)].streak < 0 ? "ReadinessProbeFailed" : "ReadinessProbePending";
}

std::string ContainerProbes::Update::message() const {
    std::string msg = kind == Kind::Startup ? "Startup" : kind == Kind::Readiness ? "Readiness" : "Liveness";
    msg += " probe failed: ";
    if (code == ProbeRequest::kNoHandler) return msg + "the module does not export k32_handle";
    if (code == ProbeRequest::kTimeout) return msg + "request timed out";
    if (code < 0) return msg + "handler produced no response";
    return msg + "HTTP status " + std::to_string(code);
}

ContainerProbes::Update ContainerProbes::observe(uint64_t now_ms, bool frozen) {
    Update out;
    if (frozen != frozen_) {
        frozen_ = frozen;
        out.changed = true;
        // Checkpoint time is neither a failure nor evidence of health.
        // Require a fresh readiness check after thaw.
        for (auto& c : checks_) {
            if (c.pending) c.pending->finish(ProbeRequest::kCancelled);
            c.pending.reset();
            c.streak = 0;
            if (!frozen && c.due != UINT64_MAX) c.due = now_ms;
        }
        if (!(*plan_)[Kind::Readiness].path.empty()) ready_ = false;
    }
    if (frozen) return out;
    // Resolve a possible stop before advertising new readiness.
    for (const auto kind : {Kind::Startup, Kind::Liveness, Kind::Readiness}) {
        auto& pending = check(kind).pending;
        if (!pending) continue;
        if (now_ms >= pending->deadline_ms) pending->finish(ProbeRequest::kTimeout);
        const int result = pending->status.load();
        if (result == ProbeRequest::kPending) continue;
        pending.reset();
        if (result == ProbeRequest::kCancelled) continue;
        out.code = result;
        out.kind = kind;
        break;
    }
    if (!out.code) return out;
    const auto& spec = (*plan_)[out.kind];
    auto& streak = check(out.kind).streak;
    const bool was_ready = ready_, was_started = started_;
    if (out.code >= 200 && out.code < 400) {
        if (streak < 0) streak = 0;
        if (streak < static_cast<int32_t>(spec.successes)) ++streak;
        if (streak >= static_cast<int32_t>(spec.successes)) {
            if (out.kind == Kind::Startup) after_startup(now_ms);
            else if (out.kind == Kind::Readiness) ready_ = true;
        }
    } else {
        if (streak > 0) streak = 0;
        out.warning = streak == 0;
        if (streak > -static_cast<int32_t>(spec.failures)) --streak;
        if (streak <= -static_cast<int32_t>(spec.failures)) {
            if (out.kind == Kind::Readiness) ready_ = false;
            else out.stop = true;
        }
    }
    out.changed = ready_ != was_ready || started_ != was_started ||
                  (out.warning && out.kind == Kind::Readiness && !ready_);
    return out;
}

std::shared_ptr<ProbeRequest> ContainerProbes::start_due(uint64_t now_ms) {
    if (frozen_) return {};
    for (const auto kind : {Kind::Startup, Kind::Readiness, Kind::Liveness}) {
        auto& c = check(kind);
        if (c.pending || c.due > now_ms) continue;
        const auto& spec = (*plan_)[kind];
        c.pending = std::make_shared<ProbeRequest>(spec.path, now_ms + spec.timeout * 1000ULL, kind == Kind::Readiness);
        c.due = now_ms + spec.period * 1000ULL;
        return c.pending;
    }
    return {};
}

uint64_t ContainerProbes::next_check(uint64_t now_ms) const {
    if (frozen_) return UINT64_MAX;
    uint64_t next = UINT64_MAX;
    for (const auto& c : checks_) {
        if (c.pending) next = std::min({next, now_ms + 100, c.pending->deadline_ms});
        else next = std::min(next, c.due);
    }
    return next;
}

} // namespace kube32::kubelet
