#pragma once

// Request bodies in the Kubernetes protobuf encoding
// (application/vnd.kubernetes.protobuf) converted to the JSON the API server
// works with. Typed clients such as `kubectl create configmap`, `create
// secret`, `create namespace`, `create deployment`, `create job` and `create
// service` send them and do not fall back to JSON.
// Supported kinds: v1 Pod, PersistentVolumeClaim, DeleteOptions, ConfigMap, Secret, Namespace and Service, apps/v1
// Deployment and DaemonSet, batch/v1 Job and CronJob, policy/v1 Eviction and PodDisruptionBudget.

#include <string>
#include <string_view>

namespace kube32::api {

// False with `out_error` for other kinds or a malformed message.
bool protobuf_body_to_json(std::string_view body, std::string& out_json, std::string& out_error,
                           std::string* out_kind = nullptr);

} // namespace kube32::api
