#pragma once

#include "api/chunked_stream_writer.hpp"
#include "models/kube_models.hpp"
#include "storage/stored_value.hpp"

#include <string>
#include <string_view>
#include <vector>
#include <cstdint>

namespace kube32::api {

// Borrow either generated rows (e.g. Endpoints) or an immutable store
// snapshot for the duration of a single serialization.
class JsonRows {
public:
    JsonRows(const std::vector<std::string>& rows) : strings_(rows.data()), count_(rows.size()) {}
    JsonRows(const std::vector<storage::StoredValue>& rows) : values_(rows.data()), count_(rows.size()) {}
    JsonRows(const std::string& row) : strings_(&row), count_(1) {}

    size_t size() const { return count_; }
    const std::string& operator[](size_t i) const {
        return strings_ ? strings_[i] : storage::value_text(values_[i]);
    }

private:
    const std::string* strings_{nullptr};
    const storage::StoredValue* values_{nullptr};
    size_t count_;
};

enum class ResourceKind {
    Node,
    Pod,
    Deployment
};

// Captured with the collection. A continuing page keeps its first revision.
struct ListMetadata {
    uint64_t version;
    std::string continue_token;
    uint64_t remaining{0};

    ListMetadata(uint64_t rv = 0) : version(rv) {}
};

class TableSerializer {
public:
    // Direct from C++ Model Objects
    static bool serialize_nodes_table(ChunkedStreamWriter& writer,
                                      const std::vector<models::KubeNode>& nodes,
                                      const ListMetadata& resource_version = 0);

    static bool serialize_pods_table(ChunkedStreamWriter& writer,
                                     const std::vector<models::KubePod>& pods,
                                     const ListMetadata& resource_version = 0);

    static bool serialize_deployments_table(ChunkedStreamWriter& writer,
                                            const std::vector<models::KubeDeployment>& deployments,
                                            const ListMetadata& resource_version = 0);

    // Direct from stored JSON manifests
    static bool serialize_nodes_table_from_json(ChunkedStreamWriter& writer,
                                                JsonRows node_jsons,
                                                const ListMetadata& resource_version = 0);

    static bool serialize_pods_table_from_json(ChunkedStreamWriter& writer,
                                               JsonRows pod_jsons,
                                               const ListMetadata& resource_version = 0);

    static bool serialize_deployments_table_from_json(ChunkedStreamWriter& writer,
                                                      JsonRows deployment_jsons,
                                                      const ListMetadata& resource_version = 0);

    // Fine-Grained Row-by-Row Streaming API
    static bool write_table_header(ChunkedStreamWriter& writer, ResourceKind kind, const ListMetadata& resource_version = 0);
    static bool write_node_row(ChunkedStreamWriter& writer, const models::KubeNode& node, bool is_first = false);
    static bool write_pod_row(ChunkedStreamWriter& writer, const models::KubePod& pod, bool is_first = false);
    static bool write_deployment_row(ChunkedStreamWriter& writer, const models::KubeDeployment& deployment, bool is_first = false);
    static bool write_table_footer(ChunkedStreamWriter& writer);

    // JSON lists without a Table projection.
    static bool serialize_list(ChunkedStreamWriter& writer, std::string_view list_kind, std::string_view api_version,
                               JsonRows jsons, const ListMetadata& meta);
    static bool serialize_nodes_list_from_json(ChunkedStreamWriter& writer,
                                               const std::vector<std::string>& node_jsons,
                                               const ListMetadata& resource_version = 0);

    static bool serialize_pods_list_from_json(ChunkedStreamWriter& writer,
                                              const std::vector<std::string>& pod_jsons,
                                              const ListMetadata& resource_version = 0);

    static bool serialize_deployments_list_from_json(ChunkedStreamWriter& writer,
                                                     const std::vector<std::string>& deployment_jsons,
                                                     const ListMetadata& resource_version = 0);

    // In-memory string formatting helpers (for synchronous responses)
    static std::string build_nodes_table_json(const std::vector<std::string>& node_jsons, const ListMetadata& resource_version = 0);
    static std::string build_pods_table_json(const std::vector<std::string>& pod_jsons, const ListMetadata& resource_version = 0);
    static std::string build_deployments_table_json(const std::vector<std::string>& deployment_jsons, const ListMetadata& resource_version = 0);

    static std::string build_nodes_list_json(const std::vector<std::string>& node_jsons, const ListMetadata& resource_version = 0);
    static std::string build_pods_list_json(const std::vector<std::string>& pod_jsons, const ListMetadata& resource_version = 0);
    static std::string build_deployments_list_json(const std::vector<std::string>& deployment_jsons, const ListMetadata& resource_version = 0);

    // Server-side Tables for the remaining kinds kubectl prints.
    // Columns follow kubectl's own printers; every cell is read from the
    // stored object.
    static bool has_generic_table(std::string_view kind);
    static bool serialize_generic_table(ChunkedStreamWriter& writer, std::string_view kind,
                                        JsonRows jsons, const ListMetadata& resource_version);
    static std::string build_generic_table_json(std::string_view kind, const std::vector<std::string>& jsons, const ListMetadata& resource_version);

    // Formatting Helpers
    static void format_age(uint64_t duration_sec, char* out_buf, size_t out_buf_len);
    static std::string format_age(uint64_t duration_sec);
};

} // namespace kube32::api
