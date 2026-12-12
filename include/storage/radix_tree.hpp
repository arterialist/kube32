#pragma once

#include <string>
#include <vector>
#include <memory>
#include <functional>
#include <cstdint>

#include "mem/function_ref.hpp"
#include "storage/stored_value.hpp"

namespace kube32::storage {

struct RadixNode {
    std::string prefix;
    StoredValue value;
    uint64_t resource_version{0};
    bool is_leaf{false};
    bool is_ephemeral{false};
    bool on_flash{false};   // the value was released: only the flash journal holds it
    std::vector<std::unique_ptr<RadixNode>> children;

    explicit RadixNode(std::string p = "") : prefix(std::move(p)) {}
};

class RadixTree {
public:
    RadixTree();
    ~RadixTree() = default;

    // Disallow copy, allow move
    RadixTree(const RadixTree&) = delete;
    RadixTree& operator=(const RadixTree&) = delete;
    RadixTree(RadixTree&&) noexcept = default;
    RadixTree& operator=(RadixTree&&) noexcept = default;

    // A put or remove that runs out of memory throws std::bad_alloc and
    // leaves the tree as it was.
    bool put(const std::string& key, std::string value, uint64_t version,
             bool ephemeral, bool overwrite, bool* out_is_new = nullptr);
    bool put_shared(const std::string& key, StoredValue value, uint64_t version,
                    bool ephemeral, bool overwrite, bool* out_is_new = nullptr);
    bool get(const std::string& key, std::string& out_value, 
             uint64_t* out_version = nullptr, bool* out_is_ephemeral = nullptr, bool* out_on_flash = nullptr) const;
    // The stored value itself, valid until the tree next changes; nullptr
    // when the key is absent
    const std::string* value_of(const std::string& key, uint64_t* out_version = nullptr,
                                bool* out_is_ephemeral = nullptr, bool* out_on_flash = nullptr) const;
    // What get() would report, without copying the value
    bool stat(const std::string& key, size_t* out_value_bytes, uint64_t* out_version = nullptr,
              bool* out_is_ephemeral = nullptr, bool* out_on_flash = nullptr, StoredValue* retained = nullptr) const;
    // Frees the value of `key` if it is still at `version` and marks it
    // on_flash. False when the key moved on or is gone.
    bool release_value(const std::string& key, uint64_t version);
    bool remove(const std::string& key, std::string* out_deleted_value = nullptr, 
                uint64_t* out_deleted_version = nullptr);
    void list(const std::string& prefix, std::vector<std::string>& out_values, 
              std::vector<std::string>* out_keys = nullptr) const;
    // Calls `fn` with each key under `prefix` and its value in key order, as
    // list() returns them, without copying values; false from `fn` stops.
    // False when it was stopped.
    bool visit(const std::string& prefix,
               mem::FunctionRef<bool(const std::string& key, const std::string& value)> fn) const;
    bool visit_versioned(const std::string& prefix,
                         mem::FunctionRef<bool(const std::string&, const std::string&, uint64_t)> fn) const;
    bool visit_shared(const std::string& prefix,
                      mem::FunctionRef<bool(const std::string&, const StoredValue&, uint64_t)> fn) const;
    void iterate_all(const std::function<void(const std::string& key, 
                                              const std::string& value, 
                                              uint64_t ver, bool ephemeral)>& fn) const;
    void clear();
    size_t count_nodes() const;
    size_t count_leaves() const;

private:
    std::unique_ptr<RadixNode> root_;

    static size_t common_prefix_len(const std::string& a, const std::string& b);
    bool insert_recursive(RadixNode* current, const std::string& key, 
                          StoredValue& value, uint64_t version,
                          bool ephemeral, bool overwrite, bool* out_is_new);
    const RadixNode* find_node(const RadixNode* current, const std::string& key) const;
    void collect_all(const RadixNode* node, const std::string& current_path, 
                     std::vector<std::string>& out_values, 
                     std::vector<std::string>* out_keys) const;
    void list_prefix(const RadixNode* current, const std::string& remaining_prefix, 
                     const std::string& current_path, std::vector<std::string>& out_values, 
                     std::vector<std::string>* out_keys) const;
    bool visit_all(const RadixNode* node, std::string& path,
                   mem::FunctionRef<bool(const std::string&, const StoredValue&, uint64_t)> fn) const;
    void iterate_recursive(const RadixNode* current, const std::string& current_path,
                           const std::function<void(const std::string&, const std::string&, 
                                                    uint64_t, bool)>& fn) const;
    bool remove_recursive(RadixNode* current, const std::string& key, 
                          std::string* out_val, uint64_t* out_ver);
    static void merge_node_with_child(RadixNode* node, size_t child_idx);
    static void maybe_merge_with_single_child(RadixNode* node);
    size_t count_nodes_recursive(const RadixNode* node) const;
    size_t count_leaves_recursive(const RadixNode* node) const;
};

} // namespace kube32::storage
