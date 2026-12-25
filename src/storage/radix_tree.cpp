#include "storage/radix_tree.hpp"
#include "osal/thread.hpp"
#include <algorithm>
#include <new>
#include <utility>

namespace kube32::storage {

RadixTree::RadixTree() : root_(std::make_unique<RadixNode>()) {}

size_t RadixTree::common_prefix_len(std::string_view a, std::string_view b) {
    const size_t limit = std::min(a.size(), b.size());
    size_t len = 0;
    while (len < limit && a[len] == b[len]) {
        ++len;
    }
    return len;
}

size_t RadixTree::find_child_index(const std::vector<std::unique_ptr<RadixNode>>& children, char ch,
                                   size_t* out_insert_pos) {
    const unsigned char target = static_cast<unsigned char>(ch);
    const size_t n = children.size();
    if (n <= 8) {
        size_t i = 0;
        for (; i < n; ++i) {
            const unsigned char c0 = static_cast<unsigned char>(children[i]->prefix[0]);
            if (c0 == target) return i;
            if (c0 > target) break;
        }
        if (out_insert_pos) *out_insert_pos = i;
        return n;
    }
    size_t lo = 0;
    size_t hi = n;
    while (lo < hi) {
        const size_t mid = lo + (hi - lo) / 2;
        const unsigned char c0 = static_cast<unsigned char>(children[mid]->prefix[0]);
        if (c0 < target) lo = mid + 1;
        else hi = mid;
    }
    if (lo < n && static_cast<unsigned char>(children[lo]->prefix[0]) == target) return lo;
    if (out_insert_pos) *out_insert_pos = lo;
    return n;
}

bool RadixTree::put(const std::string& key, std::string value, uint64_t version, 
                    bool ephemeral, bool overwrite, bool* out_is_new) {
    return put_shared(key, std::make_shared<const std::string>(std::move(value)), version, ephemeral, overwrite, out_is_new);
}

bool RadixTree::put_shared(const std::string& key, StoredValue value, uint64_t version,
                           bool ephemeral, bool overwrite, bool* out_is_new) {
    if (key.empty()) return false;
    return insert_key(root_.get(), key, value, version, ephemeral, overwrite, out_is_new);
}

// Every allocation of an insert happens before the tree changes, so a
// bad_alloc leaves it whole. The value is moved in, not copied.
bool RadixTree::insert_key(RadixNode* current, std::string_view key,
                           StoredValue& value, uint64_t version,
                           bool ephemeral, bool overwrite, bool* out_is_new) {
    auto set_leaf = [&](RadixNode& node) noexcept {
        node.is_leaf = true;
        node.value = std::move(value);
        node.resource_version = version;
        node.is_ephemeral = ephemeral;
        node.on_flash = false;
    };
    for (;;) {
        size_t insert_pos = 0;
        const size_t idx = find_child_index(current->children, key[0], &insert_pos);
        if (idx < current->children.size()) {
            auto& child = current->children[idx];
            const size_t cpl = common_prefix_len(child->prefix, key);
            if (cpl == child->prefix.size()) {
                if (cpl == key.size()) {
                    if (child->is_leaf) {
                        if (!overwrite) return false;
                        if (out_is_new) *out_is_new = false;
                    } else {
                        if (out_is_new) *out_is_new = true;
                    }
                    set_leaf(*child);
                    return true;
                }
                current = child.get();
                key.remove_prefix(cpl);
                continue;
            }
            // Split edge
            auto split_node = std::make_unique<RadixNode>(child->prefix.substr(cpl));
            std::string head = child->prefix.substr(0, cpl);
            std::unique_ptr<RadixNode> new_child;
            if (cpl != key.size()) new_child = std::make_unique<RadixNode>(std::string(key.substr(cpl)));
            std::vector<std::unique_ptr<RadixNode>> kids;
            kids.reserve(2);

            split_node->value = std::move(child->value);
            split_node->resource_version = child->resource_version;
            split_node->is_leaf = child->is_leaf;
            split_node->is_ephemeral = child->is_ephemeral;
            split_node->on_flash = child->on_flash;
            split_node->children = std::move(child->children);

            child->prefix = std::move(head);
            child->is_leaf = false;
            child->on_flash = false;
            if (out_is_new) *out_is_new = true;
            if (new_child) {
                set_leaf(*new_child);
                if (static_cast<unsigned char>(split_node->prefix[0]) <
                    static_cast<unsigned char>(new_child->prefix[0])) {
                    kids.push_back(std::move(split_node));
                    kids.push_back(std::move(new_child));
                } else {
                    kids.push_back(std::move(new_child));
                    kids.push_back(std::move(split_node));
                }
            } else {
                set_leaf(*child);
                kids.push_back(std::move(split_node));
            }
            child->children = std::move(kids);
            return true;
        }

        // vector::insert of a nothrow-movable unique_ptr leaves children as
        // they were when reallocation throws bad_alloc; value is moved only
        // after insert succeeds.
        auto new_node = std::make_unique<RadixNode>(std::string(key));
        RadixNode* raw = new_node.get();
        current->children.insert(current->children.begin() + static_cast<std::ptrdiff_t>(insert_pos),
                                 std::move(new_node));
        set_leaf(*raw);
        if (out_is_new) *out_is_new = true;
        return true;
    }
}

const RadixNode* RadixTree::find_node(const RadixNode* current, std::string_view key) const {
    if (key.empty()) return nullptr;
    for (;;) {
        const size_t idx = find_child_index(current->children, key[0]);
        if (idx == current->children.size()) return nullptr;
        const RadixNode* child = current->children[idx].get();
        const size_t cpl = common_prefix_len(child->prefix, key);
        if (cpl != child->prefix.size()) return nullptr;
        if (cpl == key.size()) return child;
        current = child;
        key.remove_prefix(cpl);
    }
}

bool RadixTree::get(const std::string& key, std::string& out_value, 
                    uint64_t* out_version, bool* out_is_ephemeral, bool* out_on_flash) const {
    const RadixNode* node = find_node(root_.get(), key);
    if (node && node->is_leaf) {
        out_value = value_text(node->value);
        if (out_version) *out_version = node->resource_version;
        if (out_is_ephemeral) *out_is_ephemeral = node->is_ephemeral;
        if (out_on_flash) *out_on_flash = node->on_flash;
        return true;
    }
    return false;
}

const std::string* RadixTree::value_of(const std::string& key, uint64_t* out_version, bool* out_is_ephemeral,
                                      bool* out_on_flash) const {
    const RadixNode* node = find_node(root_.get(), key);
    if (!node || !node->is_leaf) return nullptr;
    if (out_version) *out_version = node->resource_version;
    if (out_is_ephemeral) *out_is_ephemeral = node->is_ephemeral;
    if (out_on_flash) *out_on_flash = node->on_flash;
    return &value_text(node->value);
}

bool RadixTree::stat(const std::string& key, size_t* out_value_bytes, uint64_t* out_version,
                     bool* out_is_ephemeral, bool* out_on_flash, StoredValue* retained) const {
    const RadixNode* node = find_node(root_.get(), key);
    if (!node || !node->is_leaf) return false;
    if (out_value_bytes) *out_value_bytes = value_text(node->value).size();
    if (retained) *retained = node->value;
    if (out_version) *out_version = node->resource_version;
    if (out_is_ephemeral) *out_is_ephemeral = node->is_ephemeral;
    if (out_on_flash) *out_on_flash = node->on_flash;
    return true;
}

bool RadixTree::release_value(const std::string& key, uint64_t version) {
    RadixNode* node = const_cast<RadixNode*>(find_node(root_.get(), key));
    if (!node || !node->is_leaf || node->resource_version != version) return false;
    node->value.reset();
    node->on_flash = true;
    return true;
}

void RadixTree::collect_all(const RadixNode* node, std::string& path,
                            std::vector<std::string>& out_values,
                            std::vector<std::string>* out_keys, size_t& leaves) const {
    const size_t len = path.size();
    path += node->prefix;
    if (node->is_leaf) {
        out_values.push_back(value_text(node->value));
        if (out_keys) out_keys->push_back(path);
        if ((++leaves & 31u) == 0) osal::Thread::yield();
    }
    for (const auto& child : node->children) {
        collect_all(child.get(), path, out_values, out_keys, leaves);
    }
    path.resize(len);
}

void RadixTree::list(const std::string& prefix, std::vector<std::string>& out_values,
                     std::vector<std::string>* out_keys) const {
    std::string path;
    size_t leaves = 0;
    const RadixNode* current = root_.get();
    std::string_view rem = prefix;
    while (!rem.empty()) {
        const size_t idx = find_child_index(current->children, rem[0]);
        if (idx == current->children.size()) return;
        const RadixNode* child = current->children[idx].get();
        const size_t cpl = common_prefix_len(child->prefix, rem);
        if (cpl == rem.size()) {
            collect_all(child, path, out_values, out_keys, leaves);
            return;
        }
        if (cpl < child->prefix.size()) return;
        path += child->prefix;
        rem.remove_prefix(cpl);
        current = child;
    }
    for (const auto& child : current->children) {
        collect_all(child.get(), path, out_values, out_keys, leaves);
    }
}

bool RadixTree::visit(const std::string& prefix,
                      mem::FunctionRef<bool(const std::string&, const std::string&)> fn) const {
    return visit_versioned(prefix, [&](const std::string& key, const std::string& value, uint64_t) { return fn(key, value); });
}

bool RadixTree::visit_versioned(const std::string& prefix,
                                mem::FunctionRef<bool(const std::string&, const std::string&, uint64_t)> fn) const {
    return visit_shared(prefix, [&](const std::string& key, const StoredValue& value, uint64_t version) {
        return fn(key, value_text(value), version);
    });
}

bool RadixTree::visit_shared(const std::string& prefix,
                             mem::FunctionRef<bool(const std::string&, const StoredValue&, uint64_t)> fn) const {
    // One key buffer for the whole walk: no allocation per object
    std::string path;
    size_t leaves = 0;
    const RadixNode* current = root_.get();
    std::string_view rem = prefix;
    while (!rem.empty()) {
        const size_t idx = find_child_index(current->children, rem[0]);
        if (idx == current->children.size()) return true;
        const RadixNode* child = current->children[idx].get();
        const size_t cpl = common_prefix_len(child->prefix, rem);
        if (cpl == rem.size()) return visit_all(child, path, fn, leaves);   // the prefix ends in this child
        if (cpl < child->prefix.size()) return true;                         // diverged: nothing under it
        path += child->prefix;
        rem.remove_prefix(cpl);
        current = child;
    }
    for (const auto& child : current->children) {
        if (!visit_all(child.get(), path, fn, leaves)) return false;
    }
    return true;
}

bool RadixTree::visit_all(const RadixNode* node, std::string& path,
                          mem::FunctionRef<bool(const std::string&, const StoredValue&, uint64_t)> fn,
                          size_t& leaves) const {
    const size_t len = path.size();
    path += node->prefix;
    bool more = true;
    if (node->is_leaf) {
        more = fn(path, node->value, node->resource_version);
        if (more && (++leaves & 31u) == 0) osal::Thread::yield();
    }
    for (size_t i = 0; more && i < node->children.size(); ++i) more = visit_all(node->children[i].get(), path, fn, leaves);
    path.resize(len);
    return more;
}

void RadixTree::iterate_recursive(const RadixNode* current, std::string& path,
                                  const std::function<void(const std::string&, const std::string&,
                                                           uint64_t, bool)>& fn,
                                  size_t& leaves) const {
    const size_t len = path.size();
    path += current->prefix;
    if (current->is_leaf) {
        fn(path, value_text(current->value), current->resource_version, current->is_ephemeral);
        if ((++leaves & 31u) == 0) osal::Thread::yield();
    }
    for (const auto& child : current->children) {
        iterate_recursive(child.get(), path, fn, leaves);
    }
    path.resize(len);
}

void RadixTree::iterate_all(const std::function<void(const std::string& key,
                                                     const std::string& value,
                                                     uint64_t ver, bool ephemeral)>& fn) const {
    std::string path;
    size_t leaves = 0;
    iterate_recursive(root_.get(), path, fn, leaves);
}

bool RadixTree::remove(const std::string& key, std::string* out_deleted_value,
                       uint64_t* out_deleted_version) {
    if (key.empty()) return false;
    return remove_recursive(root_.get(), key, out_deleted_value, out_deleted_version);
}

bool RadixTree::remove_recursive(RadixNode* current, std::string_view key,
                                 std::string* out_val, uint64_t* out_ver) {
    const size_t i = find_child_index(current->children, key[0]);
    if (i == current->children.size()) return false;
    auto& child = current->children[i];
    const size_t cpl = common_prefix_len(child->prefix, key);
    if (cpl != child->prefix.size()) return false;
    if (cpl == key.size()) {
        if (!child->is_leaf) return false;
        if (out_val) *out_val = value_text(child->value);
        if (out_ver) *out_ver = child->resource_version;
        child->is_leaf = false;
        child->on_flash = false;
        child->value.reset();

        if (child->children.empty()) {
            current->children.erase(current->children.begin() + static_cast<std::ptrdiff_t>(i));
            maybe_merge_with_single_child(current);
        } else if (child->children.size() == 1) {
            merge_node_with_child(child.get(), 0);
        }
        return true;
    }
    bool res = remove_recursive(child.get(), key.substr(cpl), out_val, out_ver);
    if (res) {
        if (child->children.empty() && !child->is_leaf) {
            current->children.erase(current->children.begin() + static_cast<std::ptrdiff_t>(i));
            maybe_merge_with_single_child(current);
        } else if (child->children.size() == 1 && !child->is_leaf) {
            merge_node_with_child(child.get(), 0);
        }
    }
    return res;
}

// Compaction after a remove. Out of memory it is skipped: a node with a
// single child is still a valid tree.
void RadixTree::merge_node_with_child(RadixNode* node, size_t child_idx) {
    std::string merged;
    try {
        merged = node->prefix + node->children[child_idx]->prefix;
    } catch (const std::bad_alloc&) {
        return;
    }
    auto child = std::move(node->children[child_idx]);
    node->prefix = std::move(merged);
    node->value = std::move(child->value);
    node->resource_version = child->resource_version;
    node->is_leaf = child->is_leaf;
    node->is_ephemeral = child->is_ephemeral;
    node->on_flash = child->on_flash;
    node->children = std::move(child->children);
}

void RadixTree::maybe_merge_with_single_child(RadixNode* node) {
    if (!node->is_leaf && node->children.size() == 1) {
        if (!node->prefix.empty()) { // Do not merge into virtual empty root
            merge_node_with_child(node, 0);
        }
    }
}

void RadixTree::clear() {
    root_ = std::make_unique<RadixNode>();
}

size_t RadixTree::count_nodes() const {
    return count_nodes_recursive(root_.get());
}

size_t RadixTree::count_nodes_recursive(const RadixNode* node) const {
    size_t count = 1;
    for (const auto& child : node->children) {
        count += count_nodes_recursive(child.get());
    }
    return count;
}

size_t RadixTree::count_leaves() const {
    return count_leaves_recursive(root_.get());
}

size_t RadixTree::count_leaves_recursive(const RadixNode* node) const {
    size_t count = node->is_leaf ? 1 : 0;
    for (const auto& child : node->children) {
        count += count_leaves_recursive(child.get());
    }
    return count;
}

} // namespace kube32::storage
