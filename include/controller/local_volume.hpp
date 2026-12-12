#pragma once

#include "models/volume.hpp"
#include "osal/mutex.hpp"
#include "storage/store.hpp"

#include <map>

namespace kube32::controller {

// Protect the interval between a claim check and the conditional Pod write.
// The API uses the same lock when changing a claim or requesting deletion.
osal::Mutex& volume_mutex();

bool claim_in_use(storage::Store& store, const models::JsonValue& claim, const std::string& exclude_pod = {});
void finalize_volume_claims(storage::Store& store);

// One scheduling attempt. Only Pods with explicit volume mounts need the
// claim lookup, capacity accounting and binding.
class LocalVolume {
public:
    LocalVolume(storage::Store& store, const models::JsonValue& pod, const std::string& exclude_pod);
    bool fits(const models::JsonValue& node, const std::string& name, std::string& reason) const;
    bool bind(storage::Store& store, const std::string& node, models::JsonValue& pod);

private:
    models::ClaimSpec request_;
    std::string unavailable_;
    std::string key_, uid_, selected_, medium_;
    uint64_t version_{0};
    std::map<std::string, uint64_t> reserved_;
};

} // namespace kube32::controller
