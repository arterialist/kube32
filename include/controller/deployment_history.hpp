#pragma once

#include "models/deployment.hpp"
#include "storage/store.hpp"

#include <map>
#include <set>

namespace kube32::controller {

// Only counts and identities survive the scan. Read at most one retained
// template at a time, even for a Deployment with a long rollout history.
struct ReplicaCounts {
    int64_t active{0}, ready{0}, available{0}, terminating{0};
};

class DeploymentHistory {
public:
    explicit DeploymentHistory(storage::Store& store) : store_(store) {}

    // Establish the revision before taking down a working replica. A
    // rollback reuses the matching set with a newer revision number.
    storage::Status open(const models::JsonValue& deployment, bool paused, std::string& hash);
    const std::string& current_uid() const { return current_->uid; }
    bool stamp(models::JsonValue& deployment) const;
    storage::Status sync(const std::map<std::string, ReplicaCounts>& counts, const models::DeploymentPolicy& policy,
                         int64_t desired, bool complete);
    static void collect_orphans(storage::Store& store, const std::set<std::string>& live);

private:
    struct Revision {
        std::string key, uid;
        uint64_t version{0};
        int64_t revision{0}, desired{0}, min_ready_seconds{0};
        ReplicaCounts observed;
    };
    storage::Store& store_;
    std::map<std::string, Revision> sets_;
    Revision* current_{nullptr};
};

} // namespace kube32::controller
