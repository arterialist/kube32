#pragma once

#include "models/kube_models.hpp"

namespace kube32::models {

inline constexpr char kCronPrefix[] = "/registry/cronjobs/";
inline constexpr char kCronScheduled[] = "batch.kubernetes.io/cronjob-scheduled-timestamp";

// The time-zone tables live entirely in flash. Evaluating a schedule does
// not allocate, change the process TZ or iterate once per missed minute.
class CronSchedule {
public:
    std::string parse(std::string_view schedule, std::string_view zone = "Etc/UTC");
    static bool clock_supported(uint64_t unix_ms);
    // Most recent match in (after_ms, now_ms], or 0. More than 100
    // matches also warrant a TooManyMissedTimes Event.
    uint64_t latest(uint64_t after_ms, uint64_t now_ms, bool& many) const;

private:
    uint64_t masks_[5]{};
    uint8_t rule_{0};
    bool intersect_days_{false};
};

enum class Concurrency : uint8_t { Allow, Forbid, Replace };
struct CronJobPolicy {
    CronSchedule schedule;
    Concurrency concurrency{Concurrency::Allow};
    int64_t deadline_ms{-1};
    uint32_t success_history{3};
    uint32_t failure_history{1};
    bool suspended{false};

    std::string parse(const JsonValue& doc);
};

std::string prepare_cronjob(JsonValue& doc);

} // namespace kube32::models
