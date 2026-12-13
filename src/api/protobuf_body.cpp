// Request bodies in the Kubernetes protobuf encoding, converted to JSON.
//
// Typed clients send them for built-in kinds: kubectl create configmap,
// secret, namespace, deployment, job and service post
// application/vnd.kubernetes.protobuf and do not retry as JSON. The encoding
// is the "k8s\0" magic followed by a runtime.Unknown message (typeMeta = 1,
// raw = 2) whose raw bytes are the object (field numbers from the
// generated.proto files of k8s.io/api and k8s.io/apimachinery).

#include "api/protobuf_body.hpp"
#include "api/discovery.hpp"
#include "models/kube_models.hpp"

#include <cstdint>

namespace kube32::api {

namespace {

struct Reader {
    const uint8_t* p;
    const uint8_t* end;
    bool ok{true};
    uint8_t wire{0};

    bool more() const { return ok && p < end; }
    uint64_t varint() {
        uint64_t v = 0;
        for (int shift = 0; shift < 64; shift += 7) {
            if (p >= end) { ok = false; return 0; }
            uint8_t b = *p++;
            if (shift == 63 && b > 1) { ok = false; return 0; }
            v |= static_cast<uint64_t>(b & 0x7f) << shift;
            if (!(b & 0x80)) return v;
        }
        ok = false;
        return 0;
    }
    // Next field: number and wire type; length-delimited payload in `out`
    // (null data for the other wire types), varint in `value`
    bool field(uint32_t& number, std::string_view& out, uint64_t& value) {
        out = {};
        value = 0;
        uint64_t key = varint();
        if (!ok || key < 8 || key > UINT32_MAX) { ok = false; return false; }
        number = static_cast<uint32_t>(key >> 3);
        wire = key & 7;
        switch (wire) {
            case 0: value = varint(); out = {}; break;
            case 1: if (end - p < 8) { ok = false; break; } p += 8; break;
            case 5: if (end - p < 4) { ok = false; break; } p += 4; break;
            case 2: {
                uint64_t len = varint();
                if (!ok || len > static_cast<uint64_t>(end - p)) { ok = false; break; }
                out = std::string_view(reinterpret_cast<const char*>(p), static_cast<size_t>(len));
                p += len;
                break;
            }
            default: ok = false;
        }
        return ok;
    }
};

Reader reader(std::string_view s) {
    auto* begin = reinterpret_cast<const uint8_t*>(s.data());
    return Reader{begin, s.empty() ? begin : begin + s.size()};
}

using models::jbool;
using models::jstr;

models::JsonValue jobject() {
    models::JsonValue v(models::JsonType::Object);
    return v;
}

std::string base64(std::string_view in) {
    static const char kAlphabet[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    std::string out;
    out.reserve((in.size() + 2) / 3 * 4);
    size_t i = 0;
    for (; i + 2 < in.size(); i += 3) {
        uint32_t n = (static_cast<uint8_t>(in[i]) << 16) | (static_cast<uint8_t>(in[i + 1]) << 8) | static_cast<uint8_t>(in[i + 2]);
        out += kAlphabet[n >> 18]; out += kAlphabet[(n >> 12) & 63]; out += kAlphabet[(n >> 6) & 63]; out += kAlphabet[n & 63];
    }
    if (i < in.size()) {
        uint32_t n = static_cast<uint8_t>(in[i]) << 16;
        if (i + 1 < in.size()) n |= static_cast<uint8_t>(in[i + 1]) << 8;
        out += kAlphabet[n >> 18];
        out += kAlphabet[(n >> 12) & 63];
        out += (i + 1 < in.size()) ? kAlphabet[(n >> 6) & 63] : '=';
        out += '=';
    }
    return out;
}

// map<string, string|bytes> entry: key = 1, value = 2
bool map_entry(std::string_view entry, models::JsonValue& map, bool bytes) {
    Reader r = reader(entry);
    std::string_view key, value, payload;
    uint32_t n;
    uint64_t v;
    while (r.more() && r.field(n, payload, v)) {
        if ((n == 1 || n == 2) && r.wire != 2) return false;
        if (n == 1) key = payload;
        else if (n == 2) value = payload;
    }
    if (!r.ok) return false;
    if (map.type() != models::JsonType::Object) map = jobject();
    map.set(key, jstr(bytes ? std::string_view(base64(value)) : value));
    return true;
}

models::JsonValue jnumber(int64_t n) {
    return models::jnum(static_cast<double>(n));
}

models::JsonValue jarray() {
    models::JsonValue v(models::JsonType::Array);
    return v;
}

// int32 and int64 fields travel as the varint of the sign-extended value
int64_t as_int(uint64_t v) { return static_cast<int64_t>(v); }

void append_string(std::string_view s, const char* name, models::JsonValue& out) {
    models::JsonValue* arr = out.get_mut(name);
    if (!arr) {
        out.set(name, jarray());
        arr = out.get_mut(name);
    }
    arr->mutable_items().push_back(jstr(s));
}

// A typed drain can carry a zero grace period, preconditions, or a server
// dry run. Never discard those fields on a malformed request.
bool delete_options(std::string_view in, models::JsonValue& out) {
    out = jobject();
    Reader r = reader(in);
    uint32_t n;
    uint64_t v;
    std::string_view s;
    while (r.more() && r.field(n, s, v)) {
        if (n == 1) {
            if (r.wire != 0 || v > 9007199254740991ULL) return false;
            out.set("gracePeriodSeconds", jnumber(as_int(v)));
        } else if (n == 2) {
            if (r.wire != 2 || out.get("preconditions")) return false;
            Reader p = reader(s);
            models::JsonValue conditions = jobject();
            while (p.more() && p.field(n, s, v)) {
                if (n != 1 && n != 2) continue;
                if (p.wire != 2) return false;
                conditions.set(n == 1 ? "uid" : "resourceVersion", jstr(s));
            }
            if (!p.ok) return false;
            out.set("preconditions", std::move(conditions));
        } else if (n == 3 || n == 6) {
            if (r.wire != 0) return false;
            out.set(n == 3 ? "orphanDependents" : "ignoreStoreReadErrorWithClusterBreakingPotential", jbool(v != 0));
        } else if (n == 4) {
            if (r.wire != 2) return false;
            out.set("propagationPolicy", jstr(s));
        } else if (n == 5) {
            if (r.wire != 2) return false;
            append_string(s, "dryRun", out);
        }
    }
    return r.ok;
}

// IntOrString: type = 1 (0 int, 1 string), intVal = 2, strVal = 3
bool int_or_string(std::string_view in, models::JsonValue& out) {
    Reader r = reader(in);
    std::string_view s, str;
    uint32_t n;
    uint64_t v, type = 0, num = 0;
    while (r.more() && r.field(n, s, v)) {
        if ((n == 1 || n == 2) && r.wire != 0) return false;
        if (n == 3 && r.wire != 2) return false;
        if (n == 1) type = v;
        else if (n == 2) num = v;
        else if (n == 3) str = s;
    }
    if (!r.ok || type > 1 || as_int(num) < INT32_MIN || as_int(num) > INT32_MAX) return false;
    out = type == 1 ? jstr(str) : jnumber(static_cast<int32_t>(num));
    return true;
}

bool quantity_value(std::string_view bytes, models::JsonValue& out, const std::string& key) {
    Reader q = reader(bytes);
    std::string_view text, s;
    uint32_t n;
    uint64_t v;
    while (q.more() && q.field(n, s, v)) {
        if (n == 1 && q.wire != 2) return false;
        if (n == 1) text = s;
    }
    if (!q.ok) return false;
    out.set(key, jstr(text));
    return true;
}

// map<string, Quantity> entry: key = 1, value = 2 (Quantity: string = 1)
bool quantity_entry(std::string_view entry, models::JsonValue& map) {
    Reader r = reader(entry);
    std::string_view key, value, s;
    uint32_t n;
    uint64_t v;
    while (r.more() && r.field(n, s, v)) {
        if ((n == 1 || n == 2) && r.wire != 2) return false;
        if (n == 1) key = s;
        else if (n == 2) value = s;
    }
    if (!r.ok) return false;
    if (!map.is_object()) map = jobject();
    return quantity_value(value, map, std::string(key));
}

// Field numbers follow k8s.io/api and k8s.io/apimachinery generated.proto.
// The acyclic tables live in flash. Only a known nested message can descend
// another level, so an unknown field cannot increase stack depth.
enum class F : uint8_t {
    Text, OptionalText, Strings, Labels, Quantities, Int, Nonzero, Bool, TrueOnly,
    IntOrString, Message, Repeated, Inline, Time, Quantity
};

struct Field {
    uint8_t number;
    const char* name;
    F kind;
    const Field* fields{nullptr};
};

constexpr Field owner[] = {
    {1, "kind", F::Text}, {3, "name", F::Text}, {4, "uid", F::Text}, {5, "apiVersion", F::Text},
    {6, "controller", F::Bool}, {7, "blockOwnerDeletion", F::Bool}, {}
};
constexpr Field metadata[] = {
    {1, "name", F::Text}, {2, "generateName", F::Text}, {3, "namespace", F::Text},
    {5, "uid", F::Text}, {6, "resourceVersion", F::Text}, {11, "labels", F::Labels},
    {12, "annotations", F::Labels}, {13, "ownerReferences", F::Repeated, owner}, {14, "finalizers", F::Strings}, {}
};
constexpr Field requirement[] = {
    {1, "key", F::Text}, {2, "operator", F::Text}, {3, "values", F::Strings}, {}
};
constexpr Field selector[] = {
    {1, "matchLabels", F::Labels}, {2, "matchExpressions", F::Repeated, requirement}, {}
};
constexpr Field toleration[] = {
    {1, "key", F::Text}, {2, "operator", F::Text}, {3, "value", F::Text}, {4, "effect", F::Text},
    {5, "tolerationSeconds", F::Int}, {}
};
constexpr Field spread[] = {
    {1, "maxSkew", F::Int}, {2, "topologyKey", F::Text}, {3, "whenUnsatisfiable", F::Text},
    {4, "labelSelector", F::Message, selector}, {5, "minDomains", F::Int},
    {6, "nodeAffinityPolicy", F::Text}, {7, "nodeTaintsPolicy", F::Text}, {8, "matchLabelKeys", F::Strings}, {}
};
constexpr auto required = "requiredDuringSchedulingIgnoredDuringExecution";
constexpr auto preferred = "preferredDuringSchedulingIgnoredDuringExecution";
constexpr Field node_term[] = {
    {1, "matchExpressions", F::Repeated, requirement}, {2, "matchFields", F::Repeated, requirement}, {}
};
constexpr Field node_selector[] = {{1, "nodeSelectorTerms", F::Repeated, node_term}, {}};
constexpr Field node_preference[] = {{1, "weight", F::Int}, {2, "preference", F::Message, node_term}, {}};
constexpr Field node_affinity[] = {
    {1, required, F::Message, node_selector}, {2, preferred, F::Repeated, node_preference}, {}
};
constexpr Field pod_term[] = {
    {1, "labelSelector", F::Message, selector}, {2, "namespaces", F::Strings}, {3, "topologyKey", F::Text},
    {4, "namespaceSelector", F::Message, selector}, {5, "matchLabelKeys", F::Strings}, {6, "mismatchLabelKeys", F::Strings}, {}
};
constexpr Field pod_preference[] = {{1, "weight", F::Int}, {2, "podAffinityTerm", F::Message, pod_term}, {}};
constexpr Field pod_affinity[] = {
    {1, required, F::Repeated, pod_term}, {2, preferred, F::Repeated, pod_preference}, {}
};
constexpr Field affinity[] = {
    {1, "nodeAffinity", F::Message, node_affinity}, {2, "podAffinity", F::Message, pod_affinity},
    {3, "podAntiAffinity", F::Message, pod_affinity}, {}
};

constexpr Field local_ref[] = {{1, "name", F::Text}, {}};
constexpr Field env_source[] = {{1, "", F::Inline, local_ref}, {2, "optional", F::Bool}, {}};
constexpr Field env_from[] = {
    {1, "prefix", F::Text}, {2, "configMapRef", F::Message, env_source}, {3, "secretRef", F::Message, env_source}, {}
};
constexpr Field key_ref[] = {{1, "", F::Inline, local_ref}, {2, "key", F::Text}, {3, "optional", F::Bool}, {}};
constexpr Field field_ref[] = {{1, "apiVersion", F::Text}, {2, "fieldPath", F::Text}, {}};
constexpr Field value_source[] = {
    {1, "fieldRef", F::Message, field_ref}, {3, "configMapKeyRef", F::Message, key_ref},
    {4, "secretKeyRef", F::Message, key_ref}, {}
};
constexpr Field env[] = {{1, "name", F::Text}, {2, "value", F::Text}, {3, "valueFrom", F::Message, value_source}, {}};
constexpr Field capabilities[] = {{1, "add", F::Strings}, {2, "drop", F::Strings}, {}};
constexpr Field security_context[] = {{1, "capabilities", F::Message, capabilities}, {}};
constexpr Field resources[] = {{1, "limits", F::Quantities}, {2, "requests", F::Quantities}, {}};
constexpr Field waiting[] = {{1, "reason", F::Text}, {2, "message", F::Text}, {}};
constexpr Field running[] = {{1, "startedAt", F::Time}, {}};
constexpr Field terminated[] = {
    {1, "exitCode", F::Int}, {2, "signal", F::Nonzero}, {3, "reason", F::Text}, {4, "message", F::Text},
    {5, "startedAt", F::Time}, {6, "finishedAt", F::Time}, {7, "containerID", F::Text}, {}
};
constexpr Field container_state[] = {
    {1, "waiting", F::Message, waiting}, {2, "running", F::Message, running}, {3, "terminated", F::Message, terminated}, {}
};
constexpr Field container_status[] = {
    {1, "name", F::Text}, {2, "state", F::Message, container_state}, {3, "lastState", F::Message, container_state},
    {4, "ready", F::Bool}, {5, "restartCount", F::Int}, {6, "image", F::Text}, {7, "imageID", F::Text},
    {8, "containerID", F::Text}, {9, "started", F::Bool}, {10, "allocatedResources", F::Quantities},
    {11, "resources", F::Message, resources}, {}
};
constexpr Field pod_condition[] = {
    {1, "type", F::Text}, {2, "status", F::Text}, {3, "lastProbeTime", F::Time}, {4, "lastTransitionTime", F::Time},
    {5, "reason", F::Text}, {6, "message", F::Text}, {7, "observedGeneration", F::Nonzero}, {}
};
constexpr Field ip[] = {{1, "ip", F::Text}, {}};
constexpr Field pod_status[] = {
    {1, "phase", F::Text}, {2, "conditions", F::Repeated, pod_condition}, {3, "message", F::Text}, {4, "reason", F::Text},
    {5, "hostIP", F::Text}, {6, "podIP", F::Text}, {7, "startTime", F::Time},
    {8, "containerStatuses", F::Repeated, container_status}, {9, "qosClass", F::Text},
    {10, "initContainerStatuses", F::Repeated, container_status}, {11, "nominatedNodeName", F::Text},
    {12, "podIPs", F::Repeated, ip}, {13, "ephemeralContainerStatuses", F::Repeated, container_status},
    {14, "resize", F::Text}, {16, "hostIPs", F::Repeated, ip}, {17, "observedGeneration", F::Nonzero},
    {19, "allocatedResources", F::Quantities}, {20, "resources", F::Message, resources}, {}
};
constexpr Field port[] = {
    {1, "name", F::Text}, {2, "hostPort", F::Nonzero}, {3, "containerPort", F::Int},
    {4, "protocol", F::Text}, {5, "hostIP", F::Text}, {}
};
// Retain unsupported handler types so admission can reject them instead
// of silently dropping the user's checks.
constexpr Field presence_only[] = {{}};
constexpr Field http_get[] = {
    {1, "path", F::Text}, {2, "port", F::IntOrString}, {3, "host", F::Text}, {4, "scheme", F::Text},
    {5, "httpHeaders", F::Repeated, presence_only}, {6, "protocol", F::Text}, {}
};
constexpr Field probe_handler[] = {
    {1, "exec", F::Message, presence_only}, {2, "httpGet", F::Message, http_get},
    {3, "tcpSocket", F::Message, presence_only}, {4, "grpc", F::Message, presence_only}, {}
};
constexpr Field probe[] = {
    {1, "", F::Inline, probe_handler}, {2, "initialDelaySeconds", F::Nonzero}, {3, "timeoutSeconds", F::Nonzero},
    {4, "periodSeconds", F::Nonzero}, {5, "successThreshold", F::Nonzero}, {6, "failureThreshold", F::Nonzero},
    {7, "terminationGracePeriodSeconds", F::Int}, {}
};
constexpr Field claim_source[] = {{1, "claimName", F::Text}, {2, "readOnly", F::TrueOnly}, {}};
constexpr Field volume_source[] = {{10, "persistentVolumeClaim", F::Message, claim_source}, {}};
constexpr Field volume[] = {{1, "name", F::Text}, {2, "", F::Inline, volume_source}, {}};
constexpr Field mount[] = {
    {1, "name", F::Text}, {2, "readOnly", F::TrueOnly}, {3, "mountPath", F::Text}, {4, "subPath", F::Text},
    {5, "mountPropagation", F::Text}, {6, "subPathExpr", F::Text}, {7, "recursiveReadOnly", F::Text},
    {8, "bindMountOptions", F::Strings}, {}
};
constexpr Field claim_spec[] = {
    {1, "accessModes", F::Strings}, {2, "resources", F::Message, resources}, {3, "volumeName", F::Text},
    {4, "selector", F::Message, selector}, {5, "storageClassName", F::OptionalText}, {6, "volumeMode", F::OptionalText},
    {7, "dataSource", F::Message, presence_only}, {8, "dataSourceRef", F::Message, presence_only},
    {9, "volumeAttributesClassName", F::OptionalText}, {}
};
constexpr Field container[] = {
    {1, "name", F::Text}, {2, "image", F::Text}, {3, "command", F::Strings}, {4, "args", F::Strings},
    {6, "ports", F::Repeated, port}, {7, "env", F::Repeated, env}, {8, "resources", F::Message, resources},
    {9, "volumeMounts", F::Repeated, mount},
    {10, "livenessProbe", F::Message, probe}, {11, "readinessProbe", F::Message, probe},
    {14, "imagePullPolicy", F::Text}, {15, "securityContext", F::Message, security_context},
    {19, "envFrom", F::Repeated, env_from}, {22, "startupProbe", F::Message, probe}, {}
};
constexpr Field pod_spec[] = {
    {1, "volumes", F::Repeated, volume},
    {2, "containers", F::Repeated, container}, {3, "restartPolicy", F::Text},
    {4, "terminationGracePeriodSeconds", F::Int}, {5, "activeDeadlineSeconds", F::Int},
    {7, "nodeSelector", F::Labels}, {8, "serviceAccountName", F::Text}, {10, "nodeName", F::Text},
    {16, "hostname", F::Text}, {17, "subdomain", F::Text},
    {18, "affinity", F::Message, affinity}, {19, "schedulerName", F::Text}, {22, "tolerations", F::Repeated, toleration},
    {30, "enableServiceLinks", F::Bool}, {32, "overhead", F::Quantities}, {33, "topologySpreadConstraints", F::Repeated, spread}, {}
};
constexpr Field pod_template[] = {{1, "metadata", F::Message, metadata}, {2, "spec", F::Message, pod_spec}, {}};
constexpr Field rolling_update[] = {{1, "maxUnavailable", F::IntOrString}, {2, "maxSurge", F::IntOrString}, {}};
constexpr Field strategy[] = {{1, "type", F::Text}, {2, "rollingUpdate", F::Message, rolling_update}, {}};
constexpr Field deployment_spec[] = {
    {1, "replicas", F::Int}, {2, "selector", F::Message, selector}, {3, "template", F::Message, pod_template},
    {4, "strategy", F::Message, strategy}, {5, "minReadySeconds", F::Nonzero}, {6, "revisionHistoryLimit", F::Int},
    {7, "paused", F::TrueOnly}, {9, "progressDeadlineSeconds", F::Int}, {}
};
constexpr Field replica_set_spec[] = {
    {1, "replicas", F::Int}, {2, "selector", F::Message, selector}, {3, "template", F::Message, pod_template},
    {4, "minReadySeconds", F::Nonzero}, {}
};
constexpr Field daemonset_spec[] = {
    {1, "selector", F::Message, selector}, {2, "template", F::Message, pod_template},
    {3, "updateStrategy", F::Message, strategy}, {4, "minReadySeconds", F::Nonzero}, {6, "revisionHistoryLimit", F::Int}, {}
};
constexpr Field claim_template[] = {{1, "metadata", F::Message, metadata}, {2, "spec", F::Message, claim_spec}, {}};
constexpr Field stateful_update[] = {{1, "partition", F::Int}, {2, "maxUnavailable", F::IntOrString}, {}};
constexpr Field stateful_strategy[] = {{1, "type", F::Text}, {2, "rollingUpdate", F::Message, stateful_update}, {}};
constexpr Field claim_retention[] = {{1, "whenDeleted", F::Text}, {2, "whenScaled", F::Text}, {}};
constexpr Field ordinals[] = {{1, "start", F::Int}, {}};
constexpr Field statefulset_spec[] = {
    {1, "replicas", F::Int}, {2, "selector", F::Message, selector}, {3, "template", F::Message, pod_template},
    {4, "volumeClaimTemplates", F::Repeated, claim_template}, {5, "serviceName", F::Text}, {6, "podManagementPolicy", F::Text},
    {7, "updateStrategy", F::Message, stateful_strategy}, {8, "revisionHistoryLimit", F::Int}, {9, "minReadySeconds", F::Nonzero},
    {10, "persistentVolumeClaimRetentionPolicy", F::Message, claim_retention}, {11, "ordinals", F::Message, ordinals}, {}
};
constexpr Field scale_spec[] = {{1, "replicas", F::Int}, {}};
constexpr Field hpa_ref[] = {{1, "kind", F::Text}, {2, "name", F::Text}, {3, "apiVersion", F::Text}, {}};
constexpr Field hpa_target[] = {
    {1, "type", F::Text}, {2, "value", F::Quantity}, {3, "averageValue", F::Quantity},
    {4, "averageUtilization", F::Int}, {}
};
constexpr Field hpa_resource[] = {{1, "name", F::Text}, {2, "target", F::Message, hpa_target}, {}};
constexpr Field hpa_metric[] = {
    {1, "type", F::Text}, {2, "object", F::Message, presence_only}, {3, "pods", F::Message, presence_only},
    {4, "resource", F::Message, hpa_resource}, {5, "external", F::Message, presence_only},
    {7, "containerResource", F::Message, presence_only}, {}
};
constexpr Field hpa_policy[] = {{1, "type", F::Text}, {2, "value", F::Int}, {3, "periodSeconds", F::Int}, {}};
constexpr Field hpa_rules[] = {
    {1, "selectPolicy", F::Text}, {2, "policies", F::Repeated, hpa_policy},
    {3, "stabilizationWindowSeconds", F::Int}, {4, "tolerance", F::Quantity}, {}
};
constexpr Field hpa_behavior[] = {{1, "scaleUp", F::Message, hpa_rules}, {2, "scaleDown", F::Message, hpa_rules}, {}};
constexpr Field hpa_spec[] = {
    {1, "scaleTargetRef", F::Message, hpa_ref}, {2, "minReplicas", F::Int}, {3, "maxReplicas", F::Int},
    {4, "metrics", F::Repeated, hpa_metric}, {5, "behavior", F::Message, hpa_behavior}, {}
};
// Preserve the presence of policies the controller cannot honor. Job
// admission rejects them just as it does on the JSON path.
constexpr Field job_spec[] = {
    {1, "parallelism", F::Int}, {2, "completions", F::Int}, {3, "activeDeadlineSeconds", F::Int},
    {4, "selector", F::Message, selector}, {5, "manualSelector", F::Bool}, {6, "template", F::Message, pod_template},
    {7, "backoffLimit", F::Int}, {8, "ttlSecondsAfterFinished", F::Int}, {9, "completionMode", F::Text},
    {10, "suspend", F::Bool}, {11, "podFailurePolicy", F::Message, presence_only},
    {12, "backoffLimitPerIndex", F::Int}, {13, "maxFailedIndexes", F::Int}, {14, "podReplacementPolicy", F::Text},
    {15, "managedBy", F::Text}, {16, "successPolicy", F::Message, presence_only}, {17, "scheduling", F::Message, presence_only}, {}
};
constexpr Field job_template[] = {{1, "metadata", F::Message, metadata}, {2, "spec", F::Message, job_spec}, {}};
constexpr Field cronjob_spec[] = {
    {1, "schedule", F::Text}, {2, "startingDeadlineSeconds", F::Int}, {3, "concurrencyPolicy", F::Text},
    {4, "suspend", F::Bool}, {5, "jobTemplate", F::Message, job_template},
    {6, "successfulJobsHistoryLimit", F::Int}, {7, "failedJobsHistoryLimit", F::Int}, {8, "timeZone", F::OptionalText}, {}
};
constexpr Field budget_spec[] = {
    {1, "minAvailable", F::IntOrString}, {2, "selector", F::Message, selector},
    {3, "maxUnavailable", F::IntOrString}, {4, "unhealthyPodEvictionPolicy", F::Text}, {}
};
constexpr Field service_port[] = {
    {1, "name", F::Text}, {2, "protocol", F::Text}, {3, "port", F::Int},
    {4, "targetPort", F::IntOrString}, {5, "nodePort", F::Nonzero}, {}
};
constexpr Field service_spec[] = {
    {1, "ports", F::Repeated, service_port}, {2, "selector", F::Labels}, {3, "clusterIP", F::Text},
    {4, "type", F::Text}, {7, "sessionAffinity", F::Text}, {10, "externalName", F::Text}, {}
};
constexpr Field quota_spec[] = {
    {1, "hard", F::Quantities}, {2, "scopes", F::Strings}, {3, "scopeSelector", F::Message, presence_only}, {}
};
constexpr Field limit_item[] = {
    {1, "type", F::Text}, {2, "max", F::Quantities}, {3, "min", F::Quantities},
    {4, "default", F::Quantities}, {5, "defaultRequest", F::Quantities}, {6, "maxLimitRequestRatio", F::Quantities}, {}
};
constexpr Field limit_range_spec[] = {{1, "limits", F::Repeated, limit_item}, {}};
constexpr Field namespace_spec[] = {{1, "finalizers", F::Strings}, {}};

// ServiceAccount and namespaced RBAC resources have top-level fields
// outside spec. Preserve empty apiGroups entries for the core API.
constexpr Field service_account[] = {
    {1, "metadata", F::Message, metadata}, {2, "secrets", F::Repeated, presence_only},
    {3, "imagePullSecrets", F::Repeated, presence_only}, {4, "automountServiceAccountToken", F::Bool}, {}
};
constexpr Field policy_rule[] = {
    {1, "verbs", F::Strings}, {2, "apiGroups", F::Strings}, {3, "resources", F::Strings},
    {4, "resourceNames", F::Strings}, {5, "nonResourceURLs", F::Strings}, {}
};
constexpr Field role[] = {{1, "metadata", F::Message, metadata}, {2, "rules", F::Repeated, policy_rule}, {}};
constexpr Field subject[] = {
    {1, "kind", F::Text}, {2, "apiGroup", F::Text}, {3, "name", F::Text}, {4, "namespace", F::Text}, {}
};
constexpr Field role_ref[] = {{1, "apiGroup", F::Text}, {2, "kind", F::Text}, {3, "name", F::Text}, {}};
constexpr Field role_binding[] = {
    {1, "metadata", F::Message, metadata}, {2, "subjects", F::Repeated, subject}, {3, "roleRef", F::Message, role_ref}, {}
};
constexpr Field bound_object[] = {
    {1, "kind", F::Text}, {2, "apiVersion", F::Text}, {3, "name", F::Text}, {4, "uid", F::Text}, {}
};
constexpr Field token_request[] = {
    {1, "audiences", F::Strings}, {3, "boundObjectRef", F::Message, bound_object}, {4, "expirationSeconds", F::Int},
    {5, "attestations", F::Repeated, presence_only}, {}
};
constexpr Field resource_attrs[] = {
    {1, "namespace", F::Text}, {2, "verb", F::Text}, {3, "group", F::Text}, {4, "version", F::Text},
    {5, "resource", F::Text}, {6, "subresource", F::Text}, {7, "name", F::Text}, {}
};
constexpr Field nonresource_attrs[] = {{1, "path", F::Text}, {2, "verb", F::Text}, {}};
constexpr Field access_review[] = {
    {1, "resourceAttributes", F::Message, resource_attrs}, {2, "nonResourceAttributes", F::Message, nonresource_attrs}, {}
};
constexpr Field rules_review[] = {{1, "namespace", F::Text}, {}};

const Field* spec_fields(std::string_view version, std::string_view kind) {
    if (version == "authentication.k8s.io/v1" && kind == "TokenRequest") return token_request;
    if (version == "authentication.k8s.io/v1" && kind == "SelfSubjectReview") return presence_only;
    if (version == "authorization.k8s.io/v1" && kind == "SelfSubjectAccessReview") return access_review;
    if (version == "authorization.k8s.io/v1" && kind == "SelfSubjectRulesReview") return rules_review;
    if (version == "v1" && kind == "PersistentVolumeClaim") return claim_spec;
    if (version == "v1" && kind == "Pod") return pod_spec;
    if (version == "apps/v1" && kind == "Deployment") return deployment_spec;
    if (version == "apps/v1" && kind == "ReplicaSet") return replica_set_spec;
    if (version == "apps/v1" && kind == "DaemonSet") return daemonset_spec;
    if (version == "apps/v1" && kind == "StatefulSet") return statefulset_spec;
    if (version == "autoscaling/v1" && kind == "Scale") return scale_spec;
    if (version == "autoscaling/v2" && kind == "HorizontalPodAutoscaler") return hpa_spec;
    if (version == "batch/v1" && kind == "Job") return job_spec;
    if (version == "batch/v1" && kind == "CronJob") return cronjob_spec;
    if (version == "v1" && kind == "Service") return service_spec;
    if (version == "v1" && kind == "ResourceQuota") return quota_spec;
    if (version == "v1" && kind == "LimitRange") return limit_range_spec;
    if (version == "v1" && kind == "Namespace") return namespace_spec;
    if (version == "policy/v1" && kind == "PodDisruptionBudget") return budget_spec;
    return nullptr;
}

// Go encodes some scalar defaults even when not set. Keep pointer values
// (notably a zero grace period), repeated empty strings and empty selectors.
bool decode(const Field* fields, std::string_view in, models::JsonValue& out) {
    if (!out.is_object()) out = jobject();
    Reader r = reader(in);
    uint32_t n;
    std::string_view s;
    uint64_t v;
    while (r.more() && r.field(n, s, v)) {
        const Field* f = fields;
        while (f->number && f->number != n) ++f;
        if (!f->number) continue;
        const bool scalar = f->kind == F::Int || f->kind == F::Nonzero || f->kind == F::Bool || f->kind == F::TrueOnly;
        if (r.wire != (scalar ? 0 : 2)) return false;
        const char* key = f->name;
        switch (f->kind) {
            case F::Int: case F::Nonzero:
                if (as_int(v) < -9007199254740991LL || as_int(v) > 9007199254740991LL) return false;
                if (v || f->kind == F::Int) out.set(key, jnumber(as_int(v)));
                break;
            case F::Bool: case F::TrueOnly:
                if (v || f->kind == F::Bool) out.set(key, jbool(v != 0));
                break;
            case F::Text: case F::OptionalText:
                if (!s.empty() || f->kind == F::OptionalText) out.set(key, jstr(s));
                break;
            case F::Time: {
                // metav1.Time sends an empty message for the zero value,
                // and uses whole UTC seconds on both its wire formats.
                if (s.empty()) break;
                auto time = reader(s);
                std::string_view unused;
                uint32_t field;
                uint64_t seconds = 0, value;
                while (time.more() && time.field(field, unused, value)) {
                    if ((field == 1 || field == 2) && time.wire != 0) return false;
                    if (field == 1) seconds = value;
                    if (field == 2 && value >= 1000000000) return false;
                }
                if (!time.ok || seconds > 253402300799ULL) return false;
                out.set(key, jstr(models::format_rfc3339(seconds * 1000)));
                break;
            }
            case F::Strings:
                append_string(s, key, out);
                break;
            case F::Quantity:
                if (!quantity_value(s, out, key)) return false;
                break;
            case F::Labels: case F::Quantities: {
                if (!out.get(key)) out.set(key, jobject());
                auto& map = *out.get_mut(key);
                if (f->kind == F::Labels ? !map_entry(s, map, false) : !quantity_entry(s, map)) return false;
                break;
            }
            case F::Inline:
                if (!decode(f->fields, s, out)) return false;
                break;
            case F::Message: {
                // Protobuf merges repeated occurrences of a message. In
                // particular a second affinity cannot erase the first one.
                if (!out.get(key)) out.set(key, jobject());
                if (!decode(f->fields, s, *out.get_mut(key))) return false;
                break;
            }
            case F::Repeated: {
                if (!out.get(key)) out.set(key, jarray());
                auto& item = out.get_mut(key)->mutable_items().emplace_back();
                if (!decode(f->fields, s, item)) return false;
                break;
            }
            case F::IntOrString: {
                models::JsonValue value;
                if (!int_or_string(s, value)) return false;
                out.set(key, std::move(value));
                break;
            }
        }
    }
    return r.ok;
}

} // namespace

bool protobuf_body_to_json(std::string_view body, std::string& out_json, std::string& out_error, std::string* out_kind) {
    static const char kMagic[4] = {'k', '8', 's', '\0'};
    if (body.size() < 4 || body.compare(0, 4, std::string_view(kMagic, 4)) != 0) {
        out_error = "not a Kubernetes protobuf message";
        return false;
    }
    Reader env = reader(body.substr(4));
    std::string_view s, type_meta, raw;
    uint32_t n;
    uint64_t v;
    while (env.more() && env.field(n, s, v)) {
        if ((n == 1 || n == 2) && env.wire != 2) { env.ok = false; break; }
        if ((n == 1 && type_meta.data()) || (n == 2 && raw.data())) { env.ok = false; break; }
        if (n == 1) type_meta = s;
        else if (n == 2) raw = s;
    }
    std::string api_version, kind;
    Reader tm = reader(type_meta);
    while (tm.more() && tm.field(n, s, v)) {
        if ((n == 1 || n == 2) && tm.wire != 2) { tm.ok = false; break; }
        if (n == 1) api_version.assign(s.data(), s.size());
        else if (n == 2) kind.assign(s.data(), s.size());
    }
    if (!env.ok || !tm.ok || !raw.data() || kind.empty() || api_version.empty()) {
        out_error = "malformed protobuf envelope";
        return false;
    }
    if (out_kind) *out_kind = kind;
    const Field* root = nullptr;
    if (api_version == "v1" && kind == "ServiceAccount") root = service_account;
    if (api_version == "rbac.authorization.k8s.io/v1" && kind == "Role") root = role;
    if (api_version == "rbac.authorization.k8s.io/v1" && kind == "RoleBinding") root = role_binding;
    if (root) {
        models::JsonValue doc;
        if (!decode(root, raw, doc)) {
            out_error = "malformed protobuf " + kind;
            return false;
        }
        doc.set("apiVersion", jstr(api_version));
        doc.set("kind", jstr(kind));
        out_json = doc.to_string();
        return true;
    }
    // client-go serializes metav1.DeleteOptions with the target API group
    // (apps/v1, batch/v1, ...). Its wire fields are shared across groups.
    if (kind == "DeleteOptions" && advertised_api_version(api_version)) {
        models::JsonValue opts;
        if (!delete_options(raw, opts)) {
            out_error = "malformed protobuf DeleteOptions";
            return false;
        }
        opts.set("apiVersion", jstr(api_version));
        opts.set("kind", jstr(kind));
        out_json = opts.to_string();
        return true;
    }
    const bool core = api_version == "v1" && (kind == "ConfigMap" || kind == "Secret");
    const Field* fields = spec_fields(api_version, kind);
    const bool eviction = api_version == "policy/v1" && kind == "Eviction";
    if (!core && !fields && !eviction) {
        out_error = api_version + " " + kind + " in protobuf is not supported, send application/json";
        return false;
    }

    models::JsonValue obj = jobject();
    obj.set("apiVersion", jstr(api_version));
    obj.set("kind", jstr(kind));
    models::JsonValue data, binary, string_data, spec;
    Reader r = reader(raw);
    const bool secret = (kind == "Secret");
    while (r.more() && r.field(n, s, v)) {
        if (n == 1) {
            models::JsonValue meta;
            if (r.wire != 2 || obj.get("metadata") || !decode(metadata, s, meta)) { r.ok = false; break; }
            obj.set("metadata", std::move(meta));
            continue;
        }
        if (eviction) {
            if (n == 2) {
                models::JsonValue opts;
                if (r.wire != 2 || obj.get("deleteOptions") || !delete_options(s, opts)) { r.ok = false; break; }
                obj.set("deleteOptions", std::move(opts));
            }
            continue;
        }
        if (fields) {   // metadata = 1, spec = 2
            if (n == 2 && (r.wire != 2 || !decode(fields, s, spec))) r.ok = false;
            if (n == 3 && kind == "Pod") {
                if (!obj.get("status")) obj.set("status", jobject());
                if (r.wire != 2 || !decode(pod_status, s, *obj.get_mut("status"))) r.ok = false;
            }
            continue;
        }
        // ConfigMap: data = 2, binaryData = 3, immutable = 4
        // Secret:    data = 2 (bytes), type = 3, stringData = 4, immutable = 5
        const uint32_t immutable = secret ? 5 : 4;
        if (n >= 2 && n <= immutable && r.wire != (n == immutable ? 0 : 2)) { r.ok = false; break; }
        if (n == 2) { if (!map_entry(s, data, secret)) r.ok = false; }
        else if (n == 3 && !secret) { if (!map_entry(s, binary, true)) r.ok = false; }
        else if (n == 3 && secret) { if (!s.empty()) obj.set("type", jstr(s)); }
        else if (n == 4 && secret) { if (!map_entry(s, string_data, false)) r.ok = false; }
        else if (n == immutable) obj.set("immutable", jbool(v != 0));
    }
    if (!r.ok) {
        out_error = "malformed protobuf " + kind;
        return false;
    }
    if (data.is_object()) obj.set("data", std::move(data));
    if (binary.is_object()) obj.set("binaryData", std::move(binary));
    if (string_data.is_object()) obj.set("stringData", std::move(string_data));
    if (spec.is_object()) obj.set("spec", std::move(spec));
    out_json = obj.to_string();
    return true;
}

} // namespace kube32::api
