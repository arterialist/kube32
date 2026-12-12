#pragma once

#include "models/kube_models.hpp"

namespace kube32::models {

inline constexpr char kJobIndex[] = "batch.kubernetes.io/job-completion-index";
inline constexpr char kJobFailures[] = "batch.kubernetes.io/job-index-failure-count";
inline constexpr char kJobTracking[] = "batch.kubernetes.io/job-tracking";

std::string_view tracked_job_uid(const JsonValue& metadata);
inline bool job_tracking(const JsonValue& metadata) { return !tracked_job_uid(metadata).empty(); }
// Preserve per-index attempts when a client removes failed Pods during
// backoff. Only unfinished indexes that have failed need an entry.
std::string job_retries(const JsonValue& job);
bool set_job_retries(JsonValue& job, const std::string& encoded);

// An explicit parallelism with no completions makes a work queue Job.
// Negative values here mean unspecified, never a value from the wire.
struct JobPolicy {
    int64_t parallelism{1};
    int64_t completions{1};
    int64_t backoff_limit{6};
    int64_t backoff_per_index{-1};
    int64_t max_failed_indexes{-1};
    int64_t ttl_seconds{-1};
    uint64_t deadline_ms{0};
    bool suspended{false};
    bool indexed{false};
    bool on_failure{false};
};

std::string job_policy(const JsonValue& doc, JobPolicy& out);
// Applied after stamping the UID, and to the result of a PATCH or PUT.
std::string prepare_job(JsonValue& doc, const JsonValue* old = nullptr);

} // namespace kube32::models
