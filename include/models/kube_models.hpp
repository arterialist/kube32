#pragma once

#include <string>
#include <vector>
#include <variant>
#include <map>
#include <memory>
#include <cstdint>
#include <string_view>
#include <initializer_list>

namespace kube32::models {

// =============================================================================
// Lightweight RFC 8259 JSON DOM
// =============================================================================

enum class JsonType {
    Null,
    Boolean,
    Number,
    String,
    Array,
    Object
};

struct JsonValue {
    using Array = std::vector<JsonValue>;
    using Object = std::vector<std::pair<std::string, JsonValue>>;

    JsonValue();
    explicit JsonValue(JsonType type);
    JsonValue(const JsonValue&);
    JsonValue(JsonValue&&) noexcept;
    JsonValue& operator=(const JsonValue&);
    JsonValue& operator=(JsonValue&&) noexcept;
    ~JsonValue();

    JsonType type() const noexcept {
        return value_.valueless_by_exception() ? JsonType::Null : static_cast<JsonType>(value_.index());
    }
    bool is_null() const { return type() == JsonType::Null; }
    bool is_bool() const { return type() == JsonType::Boolean; }
    bool is_number() const { return type() == JsonType::Number; }
    bool is_string() const { return type() == JsonType::String; }
    bool is_array() const { return type() == JsonType::Array; }
    bool is_object() const { return type() == JsonType::Object; }

    // Reads of a different JSON kind yield empty values. Only mutate a
    // container after creating it or checking the kind of an input field.
    bool boolean() const;
    double number() const;
    const std::string& string() const &;
    const std::string& string() const && = delete;
    const Array& items() const &;
    const Array& items() const && = delete;
    const Object& members() const &;
    const Object& members() const && = delete;
    void reset(JsonType type);
    void set_number(double value);
    void set_bool(bool value);
    std::string& mutable_string();
    Array& mutable_items();
    Object& mutable_members();

    const JsonValue* get(std::string_view key) const;
    JsonValue* get_mut(std::string_view key);
    // Arguments are borrowed only for the duration of a call. The DOM
    // owns every key and value, and get_string returns an owning copy.
    void set(std::string_view key, JsonValue val);
    bool remove(std::string_view key);
    std::string get_string(std::string_view key, std::string_view def = {}) const;
    int64_t get_int(std::string_view key, int64_t def = 0) const;
    bool get_bool(std::string_view key, bool def = false) const;

    std::string to_string(bool pretty = false, int indent_level = 0) const;

private:
    // The alternatives follow JsonType in wire model order. A number, for
    // instance, does not reserve space for an array and an object as well.
    std::variant<std::monostate, bool, double, std::string, Array, Object> value_;
};

JsonValue jstr(std::string_view text);
JsonValue jnum(double value);
JsonValue jbool(bool value);

// JSON Parser & Serializer Functions
bool parse_json(std::string_view input, JsonValue& out_value, std::string& out_error);
// Size on the wire without constructing a second copy of the document.
size_t compact_json_size(const JsonValue& value);
// Structural FNV-1a hash of a JSON value without serializing it to a string.
uint64_t hash_json(uint64_t seed, const JsonValue& value);
// Object field order is insignificant. Array element order is significant.
bool json_equal(const JsonValue& a, const JsonValue& b);
// JSON merge patch (RFC 7386): objects merge, null removes a member, any
// other value (lists included) replaces.
void merge_json(JsonValue& target, const JsonValue& patch);
// Strategic merge patch, as kubectl apply and kubectl patch send it: lists
// of the core types merge by their key (containers and env by name, ports
// by containerPort or port, ...), and the $patch, $setElementOrder,
// $deleteFromPrimitiveList and $retainKeys directives apply.
void strategic_merge_json(JsonValue& target, const JsonValue& patch);
const char* list_merge_key(std::string_view field, const JsonValue& list);
// JSON Patch (RFC 6902, application/json-patch+json): add, remove, replace,
// move, copy and test over JSON Pointer paths (RFC 6901). `patch` is the
// array of operations. Returns 0 on success. Otherwise the HTTP status to
// answer with and a message in `error`: 400 when the patch is not an array,
// 413 past 10000 operations, 422 when an operation fails, a `test`
// included. The patch applies whole or not at all: after a failure `target`
// is as it was.
int apply_json_patch(JsonValue& target, const JsonValue& patch, std::string& error);
bool is_json_patch(std::string_view content_type);
// The patch semantics a request's Content-Type selects. Returns 0, or what
// apply_json_patch returns for a JSON patch (with the message in `error`
// when given).
int apply_patch(JsonValue& target, const JsonValue& patch, std::string_view content_type, std::string* error = nullptr);
// Node condition times as Kubernetes defines them, whoever writes the
// conditions (the kubelet, the node lifecycle controller, kubectl): a
// condition's lastTransitionTime changes only when its status does, and its
// lastHeartbeatTime is the time of the last write that carried it. `node`
// is the result of a write, `stored` the conditions the Node had before it
// (null for a create) and `sent` the conditions the write carried (null
// when it carried none). For each sent condition: a status that did not
// change keeps the stored lastTransitionTime; a changed status keeps the
// writer's time when it is newer than the stored one, else gets `now_ms`;
// a missing lastHeartbeatTime gets `now_ms`. With `now_ms` 0 (no wall
// clock) a time that cannot be known is left out rather than kept from an
// earlier status.
void settle_node_condition_times(JsonValue& node, const JsonValue* stored, const JsonValue* sent, uint64_t now_ms);
// status.conditions of an object, null when it has none
const JsonValue* node_conditions(const JsonValue& node);

// =============================================================================
// Strongly-Typed Model Structs for Table Serialization and Scheduler
// =============================================================================

struct KubeNode {
    std::string name;
    bool is_ready{true};
    std::string roles{"worker"};
    uint64_t age_seconds{~0ULL}; // AGE_UNKNOWN until creationTimestamp is known
    // status.nodeInfo and addresses as the kubelet reported them; empty when
    // absent (the node table then shows <none> or <unknown>, like kubectl).
    std::string version;
    std::string internal_ip;
    std::string external_ip;
    std::string os_image;
    std::string kernel_version;
    std::string container_runtime;
    std::map<std::string, std::string> labels;
};

struct ProbePlan;

struct KubePod {
    std::string name;
    std::string namespace_name{"default"};
    std::string uid;                       // metadata.uid as assigned by the API server
    std::string deletion_timestamp;        // absent while the board has no wall clock
    uint32_t ready_containers{1};
    uint32_t total_containers{1};
    std::string status{"Pending"}; // Running, Pending, CrashLoopBackOff
    std::string phase{"Pending"};  // status.phase as stored
    uint32_t restart_count{0};
    uint64_t age_seconds{~0ULL};
    std::string ip{"<none>"};
    std::string node_name{"<none>"};
    std::string restart_policy{"Always"};   // spec.restartPolicy: Always (the default), OnFailure or Never

    // Resource requests
    uint64_t memory_request_bytes{16 * 1024};
    bool memory_request_set{false};          // requests.memory was given (memory_request_bytes is not the default)
    bool deletion_requested{false};
    bool deleting() const { return deletion_requested || !deletion_timestamp.empty(); }
    uint64_t psram_request_bytes{0};
    uint32_t cpu_request_milli{0};
    uint32_t gpio_request{0};
    uint32_t i2c_request{0};
    uint32_t adc_request{0};
    std::map<std::string, std::string> node_selector;

    // Workload image and runtime configuration (first container)
    std::string container_name;              // first container's name (events, metrics)
    std::shared_ptr<const ProbePlan> probes; // allocated only for a probed Pod
    bool invalid_probes{false};              // an older API stored an unsupported check
    std::string image;                       // e.g. "wasm://embedded/my-app:v1"
    uint64_t memory_limit_bytes{0};          // resources.limits.memory, 0 when absent
    uint32_t cpu_limit_milli{0};             // resources.limits.cpu of the running container
    std::vector<std::pair<std::string, std::string>> env; // container env name/value pairs
    std::map<std::string, std::string> labels;
    std::map<std::string, std::string> annotations;

    // The first container's history as the pod's status records it, for a
    // kubelet that starts a pod it has no record of (its node restarted)
    std::string start_time;                  // status.startTime
    uint32_t first_restart_count{0};         // containerStatuses[0].restartCount
    bool container_ran{false};               // it started before: running, exited, crash looping or restarted
    bool container_running{false};           // state.running: the node stopped it
    std::string container_started_at;        // state.running.startedAt
    bool has_last_state{false};              // lastState.terminated (or state.terminated)
    int32_t last_exit_code{0};
    std::string last_reason;
    std::string last_message;
    std::string last_started_at;
    std::string last_finished_at;
};

// Parses a Kubernetes resource quantity ("1536Ki", "2Mi", "64k", "1e3", "4096")
// into base units, rounded up as Quantity.Value() does ("500m" is 1). Input
// that is not a quantity ("64K", "240ki") yields 0.
uint64_t parse_quantity(const std::string& value);

struct KubeDeployment {
    std::string name;
    std::string namespace_name{"default"};
    uint32_t ready_replicas{0};
    uint32_t replicas{1};
    uint32_t updated_replicas{0};
    uint32_t available_replicas{0};
    uint64_t age_seconds{~0ULL};
    std::string containers;
    std::string images;
    std::string selector;
    std::map<std::string, std::string> labels;
};

// =============================================================================
// Time and identity helpers shared by the API server, controllers and kubelet
// =============================================================================

// RFC 3339 UTC timestamp ("2026-10-28T09:12:33Z") from Unix milliseconds.
void civil_from_days(int64_t days_since_epoch, int& year, unsigned& month, unsigned& day);
std::string format_rfc3339(uint64_t unix_ms);
// The same into `out` (21 bytes with the terminator); returns the length.
size_t format_rfc3339(uint64_t unix_ms, char* out, size_t cap);
// Current wall-clock time as RFC 3339, or "" while the platform clock is unset.
std::string now_rfc3339();

// The control plane may boot without UTC. Keep a durable termination
// marker even then. Only the server can set these metadata fields.
bool deleting(const JsonValue* metadata);
uint32_t pod_grace_period(const JsonValue* spec);
void mark_deleting(JsonValue& metadata, uint64_t grace, const std::string& now = now_rfc3339());
// Parses "YYYY-MM-DDTHH:MM:SS[.fff]Z" (and +00:00). Returns false on malformed input.
bool parse_rfc3339(std::string_view text, uint64_t& out_unix_ms);
// Seconds between a creationTimestamp and now. Returns UINT64_MAX when either
// side is unknown (no wall clock, missing or malformed timestamp).
uint64_t age_seconds_since(std::string_view rfc3339_timestamp);
constexpr uint64_t AGE_UNKNOWN = ~0ULL;
// RFC 4122 v4 layout from platform entropy; identifiers for metadata.uid.
std::string generate_uid();
// The parts joined in one allocation: one call where operator+ chains
// expand at every site
std::string str_cat(std::initializer_list<std::string_view> parts);

// True when metadata.ownerReferences names an owner of `kind` (and, when
// `uid` is given, that owner).
bool has_owner(const JsonValue& obj, const std::string& kind, const std::string& uid = "");

// Every pod is reached through its node's pod HTTP server: the port a Node
// reports in status.daemonEndpoints.kubeletEndpoint.Port, 0 when it reports
// none. An endpoint of a pod on such a node has that port, whatever the
// Service's targetPort resolves to.
uint16_t node_pod_port(const JsonValue& node);
// Node name -> pod port, for the nodes of `node_jsons` that report one
std::map<std::string, uint16_t> node_pod_ports(const std::vector<std::string>& node_jsons);

// Converters from JSON AST to typed structs
KubeNode parse_node_manifest(const std::string& json_str);
KubePod parse_pod_manifest(const std::string& json_str);
KubeDeployment parse_deployment_manifest(const std::string& json_str);
std::string format_label_selector(const JsonValue* selector);

} // namespace kube32::models
