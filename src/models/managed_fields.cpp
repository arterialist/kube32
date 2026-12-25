#include "models/managed_fields.hpp"

#include <algorithm>

namespace kube32::models {

bool valid_field_manager(std::string_view name) {
    if (name.empty() || name.size() > 128) return false;
    // The query string is percent-decoded, outside the JSON decoder.
    // Reject control characters and malformed UTF-8 before persisting it.
    for (size_t i = 0; i < name.size();) {
        const unsigned char c = name[i++];
        if (c < 0x20 || c == 0x7f) return false;
        if (c < 0x80) continue;
        if (c < 0xc2 || c > 0xf4) return false;
        const size_t n = c < 0xe0 ? 1 : c < 0xf0 ? 2 : 3;
        if (i + n > name.size()) return false;
        const unsigned char second = name[i];
        if ((c == 0xc2 && second < 0xa0) || (c == 0xe0 && second < 0xa0) ||
            (c == 0xed && second >= 0xa0) || (c == 0xf0 && second < 0x90) ||
            (c == 0xf4 && second >= 0x90)) return false;
        for (size_t j = 0; j < n; ++j) {
            if ((static_cast<unsigned char>(name[i++]) & 0xc0) != 0x80) return false;
        }
    }
    return true;
}

namespace {

// FieldsV1 is both the wire representation and the index. There is no
// second copy of the last applied object (which could include Secret data).
// Bound the paths a single write can build, and the metadata kept on flash.
constexpr size_t kMaxDepth = 18;
constexpr size_t kMaxFields = 256;
constexpr size_t kMaxManagers = 12;
constexpr size_t kMaxBytes = 8192;

const JsonValue* records(const JsonValue& obj) {
    const auto* meta = obj.get("metadata");
    return meta ? meta->get("managedFields") : nullptr;
}

bool server_field(bool metadata, std::string_view name) {
    if (!metadata) return name == "kind" || name == "apiVersion" || name == "status";
    return name == "name" || name == "namespace" || name == "uid" || name == "generation" ||
           name == "creationTimestamp" || name == "deletionTimestamp" || name == "deletionGracePeriodSeconds" ||
           name == "resourceVersion" || name == "managedFields" || name == "selfLink";
}

// A keyed member has one path component, even when its identity is
// composite. Use a canonical JSON key so names containing punctuation and
// slashes never collide. Ports default to TCP for the purpose of matching.
struct ListKey {
    const char* key{nullptr};
    const char* second{nullptr};
    bool set{false};

    ListKey(std::string_view field, const JsonValue& list) {
        set = field == "finalizers";
        key = list_merge_key(field, list);
        if (field == "ports") second = "protocol";
        if (field == "topologySpreadConstraints") second = "whenUnsatisfiable";
    }

    bool granular() const { return key || set; }

    std::string token(const JsonValue& item) const {
        if (set) return item.is_string() ? "v:" + item.to_string() : "";
        const auto* value = key ? item.get(key) : nullptr;
        if (!value || !(value->is_string() || value->is_number())) return {};
        std::string out;
        out.reserve(64);
        out += "k:{\"";
        out += key;
        out += "\":";
        out += value->to_string();
        if (second) {
            const auto* b = item.get(second);
            if (b && !b->is_string()) return {};
            if (!b && std::string_view(second) != "protocol") return {};
            out += ",\"";
            out += second;
            out += "\":";
            out += b ? b->to_string() : "\"TCP\"";
        }
        out += '}';
        return out;
    }

    static size_t find_token(const std::vector<std::string>& tokens, std::string_view id) {
        for (size_t i = 0; i < tokens.size(); ++i) {
            if (tokens[i] == id) return i;
        }
        return tokens.size();
    }

    size_t find(const JsonValue& list, const std::string& id) const {
        size_t n = 0;
        for (const auto& item : list.items()) {
            if (token(item) == id) break;
            ++n;
        }
        return n;
    }
};

class Fields {
public:
    Fields(JsonValue& draft, std::string_view manager, bool apply, bool force, std::string& error)
        : draft_(draft), manager_(manager), apply_(apply), force_(force), error_(error) {}

    // The current record stays in place so reapplying a configuration does
    // not reorder managedFields or bump its timestamp.
    int start(const JsonValue& before) {
        auto* meta = draft_.get_mut("metadata");
        if (!meta || !meta->is_object()) return fail(422, "metadata must be an object");
        if (!valid_field_manager(manager_)) return fail(400, "fieldManager must contain 1 to 128 printable bytes");
        if (const auto* prior = records(before); prior && prior->is_array()) {
            if (&before == &draft_) entries_ = std::move(*meta->get_mut("managedFields"));
            else entries_ = *prior;
        }
        index_ = entries_.items().size();
        for (size_t i = 0; i < entries_.items().size(); ++i) {
            auto& entry = entries_.mutable_items()[i];
            if (entry.get_string("manager") != manager_ || entry.get_string("operation") != operation()) continue;
            if (auto* old = entry.get_mut("fieldsV1"); old && old->is_object()) {
                index_ = i;
                if (!apply_) mine_ = std::move(*old);
                break;
            }
        }
        return 0;
    }

    int merge(const JsonValue& before, const JsonValue& requested) {
        if (int code = object(&before, requested, apply_ ? &draft_ : nullptr)) return code;
        if (apply_ && index_ < entries_.items().size()) {
            const auto* old = entries_.items()[index_].get("fieldsV1");
            if (int code = prune(draft_, *old, &mine_, {})) return code;
        }
        return finish();
    }

    int replicas() {
        path_ = {"f:spec", "f:replicas"};
        if (int code = claim(true, true)) return code;
        return finish();
    }

    std::string conflict_field() const { return path_name(); }

private:
    JsonValue& draft_;
    std::string_view manager_;
    bool apply_;
    bool force_;
    std::string& error_;
    JsonValue entries_{JsonType::Array};
    JsonValue mine_{JsonType::Object};
    size_t index_{0};
    size_t added_{0};
    size_t bytes_{0};
    bool changed_{false};
    std::vector<std::string> path_;

    const char* operation() const { return apply_ ? "Apply" : "Update"; }
    int fail(int code, std::string why) {
        error_ = std::move(why);
        return code;
    }
    int too_large() { return fail(413, "managedFields exceeds the board's field ownership limits"); }

    std::string path_name() const {
        std::string out;
        for (const auto& key : path_) {
            if (key.rfind("f:", 0) == 0) out += "." + key.substr(2);
            else if (key != ".") out += "[" + key.substr(2) + "]";
        }
        return out;
    }

    JsonValue* lookup(JsonValue& tree) const {
        JsonValue* node = &tree;
        for (const auto& key : path_) {
            node = node->get_mut(key);
            if (!node) break;
        }
        return node;
    }

    bool shared() {
        for (size_t i = 0; i < entries_.items().size(); ++i) {
            if (i == index_) continue;
            auto* tree = entries_.mutable_items()[i].get_mut("fieldsV1");
            if (tree && lookup(*tree)) return true;
        }
        return false;
    }

    // Only remove empty ancestors after their last claimed descendant is
    // gone. An empty object means ownership of a leaf in FieldsV1.
    void drop(JsonValue& tree, size_t pos = 0) {
        const auto& key = path_[pos];
        auto* child = tree.get_mut(key);
        if (!child) return;
        if (pos + 1 < path_.size()) drop(*child, pos + 1);
        if (pos + 1 == path_.size() || child->members().empty()) tree.remove(key);
    }

    int claim(bool changed, bool keep) {
        if (changed) {
            changed_ = true;
            for (size_t i = 0; i < entries_.items().size(); ++i) {
                if (i == index_) continue;
                auto& entry = entries_.mutable_items()[i];
                auto* tree = entry.get_mut("fieldsV1");
                if (!tree || !lookup(*tree)) continue;
                if (!force_) return fail(409, "Apply failed with 1 conflict: conflict with \"" +
                                              entry.get_string("manager") + "\": " + path_name());
                drop(*tree);
            }
        }
        if (!keep) {
            if (!apply_) drop(mine_);
            return 0;
        }
        if (!apply_ && !changed) return 0;
        auto* node = &mine_;
        for (const auto& key : path_) {
            if (!node->is_object()) node->reset(JsonType::Object);
            JsonValue* child = node->get_mut(key);
            if (!child) {
                bytes_ += key.size();
                if (++added_ > kMaxFields || bytes_ > kMaxBytes) return too_large();
                node->mutable_members().emplace_back(key, JsonValue(JsonType::Object));
                child = &node->mutable_members().back().second;
            }
            node = child;
        }
        return 0;
    }

    // Only Apply writes through 'out'. For an ordinary update admission
    // has already built the proposed object. Walk it without copying it.
    int object(const JsonValue* before, const JsonValue& next, JsonValue* out) {
        if (path_.size() >= kMaxDepth) return too_large();
        const bool root = path_.empty();
        const bool metadata = path_.size() == 1 && path_.front() == "f:metadata";
        for (const auto& kv : next.members()) {
            const auto& key = kv.first;
            const auto& value = kv.second;
            if ((root || metadata) && server_field(metadata, key)) continue;
            if (key.size() > kMaxBytes) return too_large();
            path_.push_back("f:" + key);
            const auto* old = before ? before->get(key) : nullptr;
            if (value.is_null()) {
                if (int code = claim(old != nullptr, false)) return code;
                if (out && old) out->remove(key);
            } else if (value.is_object() || (value.is_array() && ListKey(key, value).granular())) {
                if (old && old->type() != value.type()) {
                    if (int code = claim(true, false)) return code;
                    old = nullptr;
                }
                if (out && !old) out->set(key, JsonValue(value.type()));
                auto* dst = out ? out->get_mut(key) : nullptr;
                int code = value.is_object() ? object(old, value, dst) : list(old, value, dst, key);
                if (code) return code;
            } else {
                bool changed = !old || !json_equal(*old, value);
                if (int code = claim(changed, true)) return code;
                if (changed && out) out->set(key, value);
            }
            path_.pop_back();
        }
        if (!apply_ && before) {
            // Deleting a member by PUT or patch also relinquishes it.
            for (const auto& kv : before->members()) {
                if ((root || metadata) && server_field(metadata, kv.first)) continue;
                if (next.get(kv.first)) continue;
                path_.push_back("f:" + kv.first);
                if (int code = claim(true, false)) return code;
                path_.pop_back();
            }
        }
        return 0;
    }

    int list(const JsonValue* before, const JsonValue& next, JsonValue* out, std::string_view field) {
        if (path_.size() >= kMaxDepth || next.items().size() > kMaxFields) return too_large();
        const ListKey key(field, next);
        std::vector<std::string> before_tokens;
        if (before) {
            before_tokens.reserve(before->items().size());
            for (const auto& item : before->items()) before_tokens.push_back(key.token(item));
        }
        std::vector<std::string> next_tokens;
        next_tokens.reserve(next.items().size());
        for (size_t i = 0; i < next.items().size(); ++i) {
            const auto& item = next.items()[i];
            auto token = key.token(item);
            if (token.empty()) return fail(422, "Missing or invalid list key at " + path_name());
            if (ListKey::find_token(next_tokens, token) < next_tokens.size()) {
                return fail(422, "Duplicate list key at " + path_name());
            }
            const auto pos = before ? ListKey::find_token(before_tokens, token) : 0;
            const bool found = before && pos < before_tokens.size();
            next_tokens.push_back(token);
            path_.push_back(std::move(token));
            if (key.set) {
                if (int code = claim(!found, true)) return code;
                if (out && !found) out->mutable_items().push_back(item);
            } else {
                // The dot represents the item's membership. Its other
                // fields can belong to different managers.
                path_.emplace_back(".");
                if (int code = claim(!found, true)) return code;
                path_.pop_back();
                JsonValue* dst = nullptr;
                if (out) {
                    if (found) dst = &out->mutable_items()[pos];
                    else dst = &out->mutable_items().emplace_back(JsonType::Object);
                }
                if (int code = object(found ? &before->items()[pos] : nullptr, item, dst)) return code;
            }
            path_.pop_back();
        }
        if (!apply_ && before) {
            for (size_t i = 0; i < before_tokens.size(); ++i) {
                if (ListKey::find_token(next_tokens, before_tokens[i]) < next_tokens.size()) continue;
                path_.push_back(std::move(before_tokens[i]));
                if (int code = claim(true, false)) return code;
                path_.pop_back();
            }
        }
        return 0;
    }

    // An omitted field is deleted only on release by its last owner.
    // Walk the previous intent, never the whole live object: server defaults
    // and fields that predated Apply are outside the manager's field set.
    int prune(JsonValue& live, const JsonValue& previous, const JsonValue* now, std::string_view field,
              const ListKey* identity = nullptr) {
        if (path_.size() >= kMaxDepth) return too_large();
        const ListKey key(field, live);
        std::vector<std::string> live_tokens;
        const bool cache_live_tokens = live.is_array() && previous.members().size() > 1;
        if (cache_live_tokens) {
            live_tokens.reserve(live.items().size());
            for (const auto& item : live.items()) live_tokens.push_back(key.token(item));
        }
        for (const auto& kv : previous.members()) {
            const auto& id = kv.first;
            if (id == ".") continue;
            const bool member = id.rfind("f:", 0) == 0;
            if (id.size() < 2 || (!member && !live.is_array())) continue;
            std::string_view name(id.data() + 2, id.size() - 2);
            // A later Update may own only a member's value. The original
            // applier cannot remove its key while another owner needs it.
            if (identity && member && ((identity->key && name == identity->key) ||
                                       (identity->second && name == identity->second))) continue;
            const auto* keep = now ? now->get(id) : nullptr;
            if (keep && (keep->members().empty() || kv.second.members().empty())) continue;
            size_t pos = member ? 0 : (cache_live_tokens ? ListKey::find_token(live_tokens, id) : key.find(live, id));
            JsonValue* child = member ? live.get_mut(name) :
                (pos < live.items().size() ? &live.mutable_items()[pos] : nullptr);
            if (!child) continue;
            path_.push_back(id);
            const bool release = !keep && !shared();
            bool remove = release && (!member || kv.second.members().empty());
            if (!remove && !kv.second.members().empty()) {
                if (int code = prune(*child, kv.second, keep, name, member ? nullptr : &key)) return code;
                if (release && !(path_.size() == 1 && name == "metadata") &&
                    ((child->is_array() && child->items().empty()) ||
                     (child->is_object() && child->members().empty()))) remove = true;
            }
            path_.pop_back();
            if (remove) {
                if (member) {
                    live.remove(name);
                } else {
                    live.mutable_items().erase(live.mutable_items().begin() + static_cast<std::ptrdiff_t>(pos));
                    if (cache_live_tokens) live_tokens.erase(live_tokens.begin() + static_cast<std::ptrdiff_t>(pos));
                }
            }
        }
        return 0;
    }

    int finish() {
        auto& items = entries_.mutable_items();
        if (index_ == items.size() && !mine_.members().empty()) {
            auto& entry = items.emplace_back(JsonType::Object);
            entry.set("manager", jstr(manager_));
            entry.set("operation", jstr(operation()));
            entry.set("apiVersion", jstr(draft_.get_string("apiVersion")));
            entry.set("fieldsType", jstr("FieldsV1"));
        }
        if (index_ < items.size()) {
            auto& entry = items[index_];
            const auto* prior = entry.get("fieldsV1");
            if (!apply_ || !prior || !json_equal(*prior, mine_)) {
                entry.set("fieldsV1", std::move(mine_));
                if (apply_) changed_ = true;
            }
            if (changed_) {
                if (auto now = now_rfc3339(); !now.empty()) entry.set("time", jstr(now));
            }
        }
        items.erase(std::remove_if(items.begin(), items.end(), [](const JsonValue& entry) {
            const auto* fields = entry.get("fieldsV1");
            return !fields || fields->members().empty();
        }), items.end());
        if (items.size() > kMaxManagers || compact_json_size(entries_) > kMaxBytes) return too_large();
        auto* meta = draft_.get_mut("metadata");
        if (items.empty()) meta->remove("managedFields");
        else meta->set("managedFields", std::move(entries_));
        return 0;
    }
};

} // namespace

int apply_fields(JsonValue& draft, const JsonValue& intent, const ApplyOptions& options,
                 std::string& error, std::string& conflict_field) {
    Fields fields(draft, options.manager, true, options.force, error);
    if (int code = fields.start(draft)) return code;
    const int code = fields.merge(draft, intent);
    if (code == 409) conflict_field = fields.conflict_field();
    return code;
}

int update_fields(const JsonValue& before, JsonValue& draft, std::string_view manager, std::string& error) {
    if (!records(before)) {
        if (auto* meta = draft.get_mut("metadata")) meta->remove("managedFields");
        return 0;
    }
    Fields fields(draft, manager, false, true, error);
    if (int code = fields.start(before)) return code;
    return fields.merge(before, draft);
}

int update_replica_owner(JsonValue& draft, std::string_view manager, std::string& error) {
    if (!records(draft)) return 0;
    Fields fields(draft, manager, false, true, error);
    if (int code = fields.start(draft)) return code;
    return fields.replicas();
}

} // namespace kube32::models
