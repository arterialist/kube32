#pragma once

#include "models/autoscaler.hpp"
#include "models/cronjob.hpp"
#include "models/daemonset.hpp"
#include "models/deployment.hpp"
#include "models/migration.hpp"
#include "models/rbac.hpp"
#include "models/statefulset.hpp"
#include "models/volume.hpp"

#include <string_view>

namespace kube32::controller {

inline constexpr char kQuotaRoot[] = "/registry/resourcequotas/";
inline constexpr char kLimitRangeRoot[] = "/registry/limitranges/";

// The same set of registry prefixes drives namespace discovery at boot,
// write admission, object count quotas and ordered cleanup. A name matches
// the resource in Kubernetes' count/<resource>.<group> quota syntax.
enum class SweepStage { Owners, Pods, Remaining };
struct NamespacedResource {
    const char* prefix;
    const char* resource;
    SweepStage stage;
};
inline constexpr NamespacedResource kNamespacedResources[] = {
    {models::kAutoscalers, "horizontalpodautoscalers.autoscaling", SweepStage::Owners},
    {models::kCronPrefix, "cronjobs.batch", SweepStage::Owners},
    {"/registry/jobs/", "jobs.batch", SweepStage::Owners},
    {"/registry/daemonsets/", "daemonsets.apps", SweepStage::Owners},
    {models::kStatefulSets, "statefulsets.apps", SweepStage::Owners},
    {"/registry/deployments/", "deployments.apps", SweepStage::Owners},
    {models::kReplicaSets, "replicasets.apps", SweepStage::Owners},
    {models::kControllerRevisions, "controllerrevisions.apps", SweepStage::Owners},
    {models::kRoleBindings, "rolebindings.rbac.authorization.k8s.io", SweepStage::Owners},
    {models::kRoles, "roles.rbac.authorization.k8s.io", SweepStage::Owners},
    {models::kServiceAccounts, "serviceaccounts", SweepStage::Owners},
    {"/registry/devices/", "devices.kube32.io", SweepStage::Owners},
    {models::kCheckpointPrefix, "checkpoints.kube32.io", SweepStage::Owners},
    {"/registry/pods/", "pods", SweepStage::Pods},
    {"/registry/services/", "services", SweepStage::Remaining},
    {"/registry/ingresses/", "ingresses.networking.k8s.io", SweepStage::Remaining},
    {"/registry/networkpolicies/", "networkpolicies.networking.k8s.io", SweepStage::Remaining},
    {"/registry/poddisruptionbudgets/", "poddisruptionbudgets.policy", SweepStage::Remaining},
    {models::kClaimPrefix, "persistentvolumeclaims", SweepStage::Remaining},
    {"/registry/configmaps/", "configmaps", SweepStage::Remaining},
    {"/registry/secrets/", "secrets", SweepStage::Remaining},
    {"/registry/leases/", "leases.coordination.k8s.io", SweepStage::Remaining},
    {"/registry/events/", "events", SweepStage::Remaining},
    {kQuotaRoot, "resourcequotas", SweepStage::Remaining},
    {kLimitRangeRoot, "limitranges", SweepStage::Remaining},
};

struct NamespacedKey {
    const NamespacedResource* collection{nullptr};
    std::string_view ns;
};

inline NamespacedKey namespaced_key(std::string_view key) {
    for (const auto& c : kNamespacedResources) {
        if (key.rfind(c.prefix, 0) != 0) continue;
        key.remove_prefix(std::char_traits<char>::length(c.prefix));
        const auto slash = key.find('/');
        if (slash != std::string_view::npos && slash) return {&c, key.substr(0, slash)};
        break;
    }
    return {};
}

} // namespace kube32::controller
