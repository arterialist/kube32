#pragma once

#include "api/event_recorder.hpp"
#include "controller/reconcile_trigger.hpp"
#include "models/cronjob.hpp"

#include <map>

namespace kube32::controller {

// Serialize changes to a CronJob with selecting and publishing its next Job.
osal::Mutex& cronjob_mutex();

// One pass on the existing workload task. Read parents before Jobs so a
// completion can advance lastSuccessfulTime even with a zero TTL.
class CronJobPass {
public:
    CronJobPass(storage::Store& store, api::EventRecorder& events, ReconcileTrigger& trigger)
        : store_(store), events_(events), trigger_(trigger) {}
    void reconcile(uint64_t now_ms, uint64_t unix_ms);
    bool runnable(const std::string& key, const models::JsonValue& job, uint64_t version);

private:
    struct Parent { std::string uid; bool ready{false}; };
    bool reconcile_one(const std::string& key, models::JsonValue& doc, uint64_t version, uint64_t now_ms, uint64_t unix_ms);
    storage::Store& store_;
    api::EventRecorder& events_;
    ReconcileTrigger& trigger_;
    std::map<std::string, Parent> parents_;
    bool listed_{false};
};

} // namespace kube32::controller
