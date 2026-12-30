#include "storage/store.hpp"
#include "models/json_view.hpp"
#include "storage/radix_tree.hpp"
#include "storage/littlefs_journal.hpp"
#include "storage/flash_log.hpp"
#include "storage/persist_policy.hpp"

#include <mutex>
#include <algorithm>
#include <atomic>
#include <cctype>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <map>
#include <string_view>

namespace kube32::storage {

std::string inject_resource_version(const std::string& json, uint64_t version) {
    if (json.find("\"metadata\"") == std::string::npos) return json;
    const size_t open = models::member_offset(json, 0, "metadata");
    if (open == std::string::npos || json[open] != '{') return json;
    const std::string ver = "\"" + std::to_string(version) + "\"";
    const size_t start = models::member_offset(json, open, "resourceVersion");
    if (start != std::string::npos) {
        size_t end = start;
        if (json[start] == '"') {
            while (++end < json.size() && json[end] != '"') {
                if (json[end] == '\\') ++end;
            }
            if (end >= json.size()) return json;
            ++end;
        } else {
            if (json[start] == '{' || json[start] == '[') return json;
            end = json.find_first_of(",}", start);
            if (end == std::string::npos) return json;
        }
        std::string out;
        out.reserve(json.size() + ver.size());
        out.append(json, 0, start);
        out += ver;
        out.append(json, end, std::string::npos);
        return out;
    }
    // No resourceVersion in metadata: insert right after the opening brace
    size_t after = open + 1;
    while (after < json.size() && (json[after] == ' ' || json[after] == '\n' || json[after] == '\r' || json[after] == '\t')) ++after;
    bool empty_obj = (after < json.size() && json[after] == '}');
    std::string out;
    out.reserve(json.size() + 32);
    out.append(json, 0, open + 1);
    out += "\"resourceVersion\":" + ver;
    if (!empty_obj) out += ",";
    out.append(json, open + 1, std::string::npos);
    return out;
}

// Revisions are reserved on flash in blocks so the counter never goes back
// after a restart, even though Leases and Events (which also take revisions)
// are not persisted.
static constexpr uint64_t kRevisionBlock = 10000;

static uint64_t steady_ms() {
    return static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now().time_since_epoch()).count());
}

// A callback can remove itself, a later callback in the same notification,
// or a callback running in a different writer. Never wait in such a cycle.
static thread_local bool in_callback = false;

class RadixStore : public Store {
    WriteCheck check_write_{nullptr};
    struct Watcher {
        Watcher(uint32_t i, const std::string& p, WatchCallback cb)
            : id(i), prefix(p), callback(std::move(cb)) {}
        uint32_t id;
        std::string prefix;
        WatchCallback callback;
        std::atomic<bool> cancelled{false};
        std::atomic<uint32_t> active{0};
    };
    using Watchers = std::vector<std::shared_ptr<Watcher>>;
    struct RevisionObserver {
        uint32_t id;
        std::string prefix;
        RevisionCallback callback;
    };

public:
    explicit RadixStore(StoreOptions options = {})
        : options_(std::move(options)),
          journal_(options_.base_path) {
        if (options_.restore) {
            current_version_ = options_.initial_revision;
            options_.restore([this](const auto& k, const auto& v, uint64_t rev) {
                if (!tree_.put(k, v, rev, is_key_ephemeral(k), false)) std::abort();
            });
        }
        if (options_.enable_flash_persistence && options_.flash_region) {
            state_ = JournalState::Unrecovered;
            log_ = std::make_unique<FlashLog>(*options_.flash_region, options_.max_value_size_bytes + 1024);
        }
    }

    Status get(const std::string& key, std::string& out_json) override {
        return get_extended(key, out_json, nullptr);
    }

    Status put(const std::string& key, const std::string& json, bool overwrite) override {
        bool is_ephemeral = is_key_ephemeral(key);
        return put_extended(key, json, overwrite, !is_ephemeral, 0, nullptr);
    }

    Status remove(const std::string& key, uint64_t expected_version = 0) override {
        if (key.empty()) {
            return Status::InvalidArgument("Storage key cannot be empty");
        }

        Watchers pending_callbacks;
        std::shared_ptr<WatchEvent> event;

        {
            std::unique_lock<std::mutex> rep_lock(
                replicate_mutex_, std::defer_lock);
            if (options_.replicate) rep_lock.lock();

            uint64_t next_ver = 0;
            {
                std::lock_guard<std::recursive_mutex> lock(rw_mutex_);
                if (state_ == JournalState::Unrecovered) return Status::InternalError("the journal has not been recovered");
                size_t bytes = 0;
                uint64_t version = 0;
                if (!tree_.stat(key, &bytes, &version, nullptr, nullptr, nullptr)) {
                    return Status::NotFound();
                }
                if (expected_version && version != expected_version) return Status::VersionConflict();
                next_ver = current_version_ + 1;
            }

            // Replicate outside rw_mutex_ so GET/LIST/WATCH readers never stall
            // on network round-trips; replicate_mutex_ serializes all writers.
            if (options_.replicate && !options_.replicate(next_ver, key, nullptr)) {
                return Status::InternalError("quorum delete failed");
            }

            std::lock_guard<std::recursive_mutex> lock(rw_mutex_);
            if (state_ == JournalState::Unrecovered) return Status::InternalError("the journal has not been recovered");
            size_t bytes = 0;
            bool on_flash = false;
            uint64_t version = 0;
            StoredValue removed;
            if (!tree_.stat(key, &bytes, &version, nullptr, &on_flash, &removed)) {
                return Status::NotFound();
            }
            if (expected_version && version != expected_version) return Status::VersionConflict();
            const bool persisted = options_.enable_flash_persistence && !is_key_ephemeral(key);

            // What can run out of memory comes before the tree changes: the
            // delete happens with its flush and its watch event, or not at all
            pending_callbacks = collect_matching_watchers(key);
            if (!pending_callbacks.empty() || observed(key)) {
                event = std::make_shared<WatchEvent>(WatchEventType::Deleted, key, std::move(removed), current_version_ + 1);
            }
            auto slot = pending_.end();
            size_t rec = 0;
            if (persisted && log_) {
                slot = reserve_flush_locked(key);
                rec = record_bytes_locked(key, bytes, on_flash);
            }

            if (!tree_.remove(key)) {
                return Status::NotFound();
            }

            if (persisted) {
                if (log_) {
                    deferred_fp_.erase(key);
                    durable_bytes_ = durable_bytes_ > rec ? durable_bytes_ - rec : 0;
                    set_flush_locked(slot, options_.flush_delay_ms, false);
                } else {
                    journal_.remove_file(key);
                }
            }

            ++current_version_;
            if (event) publish_revision(event);
        }

        if (event) notify_watchers(pending_callbacks, *event);
        return Status::Ok();
    }

    Status list(const std::string& prefix, std::vector<std::string>& out_jsons) override {
        std::lock_guard<std::recursive_mutex> lock(rw_mutex_);
        tree_.list(prefix, out_jsons, nullptr);
        return Status::Ok();
    }

    Status persist() override {
        if (!options_.enable_flash_persistence) return Status::Ok();
        if (log_) {
            {
                std::lock_guard<std::recursive_mutex> lock(rw_mutex_);
                tree_.iterate_all([this](const std::string& key, const std::string&, uint64_t, bool ephemeral) {
                    if (!ephemeral) schedule_flush_locked(key, 0);
                });
            }
            return flush(true);
        }
        std::lock_guard<std::recursive_mutex> lock(rw_mutex_);
        Status result = Status::Ok();
        tree_.iterate_all([this, &result](const std::string& key, const std::string& value, 
                                          uint64_t /*ver*/, bool ephemeral) {
            if (!ephemeral) {
                if (!journal_.atomic_write(key, value)) {
                    result = Status::InternalError("Failed writing key during persist: " + key);
                }
            }
        });
        return result;
    }

    Status recover() override {
        std::lock_guard<std::mutex> serial(flush_mutex_);
        std::lock_guard<std::recursive_mutex> lock(rw_mutex_);
        tree_.clear();

        if (!options_.enable_flash_persistence) return Status::Ok();

        if (log_) {
            state_ = JournalState::Unrecovered;
            pending_.clear();
            deferred_fp_.clear();
            uint64_t max_rev = 0;
            bool ok = log_->recover([this](FlashLog::RecordType type, const std::string& key, std::string& value, uint64_t rev) {
                if (type == FlashLog::RecordType::Put) {
                    // FlashOnly values stay in the journal
                    const bool flash_only = persist_class(key) == PersistClass::FlashOnly;
                    tree_.put(key, flash_only ? std::string() : std::move(value), rev, false, true);
                    if (flash_only) tree_.release_value(key, rev);
                } else {
                    tree_.remove(key);
                }
            }, max_rev);
            if (!ok) {
                tree_.clear();
                return Status::InternalError("flash journal could not be read");
            }
            durable_bytes_ = 0;
            tree_.iterate_all([this](const std::string& key, const std::string& value, uint64_t, bool) {
                const PersistClass pc = persist_class(key);
                if (pc == PersistClass::Deferred) deferred_fp_[key] = durable_fingerprint(key, value);
                durable_bytes_ += pc == PersistClass::FlashOnly ? log_->record_bytes(key) : journal_record_bytes(key, value.size());
            });
            current_version_ = max_rev + 1;
            revision_reserved_ = max_rev;
            std::lock_guard<std::mutex> commit_lock(commit_mutex_);
            committed_version_ = current_version_;
            sync_pending_ = false;
            state_ = JournalState::Ready;
            return Status::Ok();
        }

        std::vector<std::pair<std::string, std::string>> recovered;
        journal_.scan_and_recover(recovered);

        uint64_t max_rev = 0;
        for (const auto& item : recovered) {
            uint64_t rev = extract_resource_version(item.second);
            if (rev > max_rev) max_rev = rev;
            tree_.put(item.first, item.second, rev, false, true);
        }

        current_version_ = max_rev + 1;
        return Status::Ok();
    }

    Status get_extended(const std::string& key, std::string& out_json, uint64_t* out_version) override {
        if (key.empty()) {
            return Status::InvalidArgument("Storage key cannot be empty");
        }
        {
            std::lock_guard<std::recursive_mutex> lock(rw_mutex_);
            bool on_flash = false;
            if (!tree_.get(key, out_json, out_version, nullptr, &on_flash)) return Status::NotFound();
            if (!on_flash) return Status::Ok();
        }
        // A FlashOnly value is read back from the journal, outside the lock
        // (the read may run on the storage task, which takes the lock too)
        bool ok = false;
        auto run = [&]() { ok = log_->read_value(key, out_json); };
        if (options_.io_call) options_.io_call(run);
        else run();
        if (!ok) return Status::InternalError("flash journal could not read " + key + " back");
        return Status::Ok();
    }

    void set_write_check(WriteCheck check) override {
        std::lock_guard<std::recursive_mutex> lock(rw_mutex_);
        check_write_ = check;
    }

    Status put_extended(const std::string& key, const std::string& json,
                        bool overwrite, bool persist_to_flash,
                        uint64_t expected_version, uint64_t* out_version) override {
        return write_value(key, json, overwrite, persist_to_flash, expected_version, out_version, {});
    }

private:
    Status create_blob_value(const std::string& key, const StoredValue& bytes) override {
        return write_value(key, *bytes, false, true, 0, nullptr, bytes);
    }

    Status write_value(const std::string& key, const std::string& json, bool overwrite, bool persist_to_flash,
                       uint64_t expected_version, uint64_t* out_version, StoredValue value) {
        if (key.empty()) {
            return Status::InvalidArgument("Storage key cannot be empty");
        }

        Watchers pending_callbacks;
        std::shared_ptr<WatchEvent> event;

        {
            std::unique_lock<std::mutex> rep_lock(
                replicate_mutex_, std::defer_lock);
            if (options_.replicate) rep_lock.lock();

            uint64_t new_ver = 0;
            if (options_.replicate) {
                {
                    std::lock_guard<std::recursive_mutex> lock(rw_mutex_);
                    if (state_ == JournalState::Unrecovered) return Status::InternalError("the journal has not been recovered");
                    uint64_t existing_ver = 0;
                    const bool exists = tree_.stat(key, nullptr, &existing_ver, nullptr, nullptr, nullptr);
                    if (expected_version > 0) {
                        if (!exists) {
                            return Status::VersionConflict("ResourceVersion mismatch: key does not exist for expected version " +
                                                           std::to_string(expected_version));
                        }
                        if (existing_ver != expected_version) {
                            return Status::VersionConflict("ResourceVersion mismatch: expected " +
                                                           std::to_string(expected_version) + " but found " +
                                                           std::to_string(existing_ver));
                        }
                    }
                    if (exists && !overwrite) return Status::AlreadyExists();
                    if (check_write_) {
                        auto admission = check_write_(*this, key, json, exists);
                        if (!admission.ok()) return admission;
                    }
                    const PersistClass pclass = persist_class(key);
                    new_ver = current_version_ + 1;
                    if (!value) {
                        value = pclass == PersistClass::FlashOnly
                            ? std::make_shared<const std::string>(json)
                            : std::make_shared<const std::string>(inject_resource_version(json, new_ver));
                    }
                }
                // Replicate outside rw_mutex_ so concurrent readers never block
                // on network or flash quorum round-trips.
                if (!options_.replicate(new_ver, key, &(*value))) {
                    return Status::InternalError("quorum write failed or image full");
                }
            }

            std::lock_guard<std::recursive_mutex> lock(rw_mutex_);

            if (state_ == JournalState::Unrecovered) return Status::InternalError("the journal has not been recovered");
            // OCC CAS check
            size_t existing_bytes = 0;
            uint64_t existing_ver = 0;
            bool existing_ephemeral = false;
            bool existing_on_flash = false;
            StoredValue previous;
            bool exists = tree_.stat(key, &existing_bytes, &existing_ver, &existing_ephemeral, &existing_on_flash, &previous);

            if (!options_.replicate) {
                if (expected_version > 0) {
                    if (!exists) {
                        return Status::VersionConflict("ResourceVersion mismatch: key does not exist for expected version " +
                                                      std::to_string(expected_version));
                    }
                    if (existing_ver != expected_version) {
                        return Status::VersionConflict("ResourceVersion mismatch: expected " +
                                                      std::to_string(expected_version) + " but found " +
                                                      std::to_string(existing_ver));
                    }
                }

                if (exists && !overwrite) {
                    return Status::AlreadyExists();
                }
                if (check_write_) {
                    auto admission = check_write_(*this, key, json, exists);
                    if (!admission.ok()) return admission;
                }
            }

            const PersistClass pclass = persist_class(key);
            new_ver = current_version_ + 1;
            // An inline upload already supplied the exact immutable bytes.
            // JSON resources always take the revision-stamping path.
            if (!value) {
                value = pclass == PersistClass::FlashOnly
                    ? std::make_shared<const std::string>(json)
                    : std::make_shared<const std::string>(inject_resource_version(json, new_ver));
            }
            const auto& stored = *value;

            // A key in the journal stays there: a write that skips persistence
            // would leave the key RAM-only, and the next flush would write it
            // to the journal as deleted
            const bool persist = persist_to_flash || (log_ && exists && !existing_ephemeral);

            size_t old_record = 0, new_record = 0;
            if (options_.enable_flash_persistence && persist) {
                if (log_) {
                    // A write that would grow the persisted state past the
                    // journal's capacity is refused here, before anything
                    // changes; writes that keep or shrink it always pass.
                    // (Reclamation inside the journal frees space taken by
                    // old versions, not by live objects, so it cannot help.)
                    old_record = (exists && !existing_ephemeral) ? record_bytes_locked(key, existing_bytes, existing_on_flash) : 0;
                    new_record = journal_record_bytes(key, stored.size());
                    if (new_record > old_record && durable_bytes_ - old_record + new_record > log_->capacity_bytes()) {
                        return Status::StorageFull("object store is full: " + std::to_string(durable_bytes_) + " of " +
                                                   std::to_string(log_->capacity_bytes()) + " bytes in use, " +
                                                   std::to_string(new_record - old_record) + " more needed");
                    }
                } else if (!journal_.atomic_write(key, stored)) {
                    // Two-phase atomic write to the file journal
                    return Status::StorageFull("Failed writing to persistent flash journal");
                }
            }

            // What can run out of memory comes before the tree changes: the
            // write happens with its flush and its watch event, or not at all
            pending_callbacks = collect_matching_watchers(key);
            if (!pending_callbacks.empty() || observed(key)) {
                event = std::make_shared<WatchEvent>(exists ? WatchEventType::Modified : WatchEventType::Added,
                                                     key, value, new_ver, std::move(previous));
            }
            const bool scheduled = log_ && options_.enable_flash_persistence && persist;
            auto slot = pending_.end();
            auto fp_slot = deferred_fp_.end();
            uint64_t fp = 0;
            bool deferred = false;
            if (scheduled) {
                if (pclass == PersistClass::Deferred) {
                    // Heartbeat and quota usage churn can wait across commits.
                    fp = durable_fingerprint(key, stored);
                    auto ins = deferred_fp_.try_emplace(key, ~fp);
                    fp_slot = ins.first;
                    deferred = !ins.second && fp_slot->second == fp;
                }
                slot = reserve_flush_locked(key);
            }

            if (!tree_.put_shared(key, std::move(value), new_ver, !persist, overwrite)) {
                if (options_.replicate) std::abort(); // restart from the committed image
                return Status::InternalError("Failed inserting key into state store index");
            }
            current_version_ = new_ver;

            if (scheduled) {
                durable_bytes_ = durable_bytes_ - old_record + new_record;
                if (fp_slot != deferred_fp_.end() && !deferred) fp_slot->second = fp;
                set_flush_locked(slot, deferred ? options_.deferred_flush_delay_ms : options_.flush_delay_ms, deferred);
            }

            if (out_version) *out_version = new_ver;
            if (event) publish_revision(event);
        }

        if (event) notify_watchers(pending_callbacks, *event);
        return Status::Ok();
    }

public:
    Status list_extended(const std::string& prefix, std::vector<std::string>& out_jsons,
                         std::vector<std::string>* out_keys) override {
        std::lock_guard<std::recursive_mutex> lock(rw_mutex_);
        tree_.list(prefix, out_jsons, out_keys);
        return Status::Ok();
    }

    Status visit(const std::string& prefix, Visitor fn) override {
        std::lock_guard<std::recursive_mutex> lock(rw_mutex_);
        tree_.visit(prefix, fn);
        return Status::Ok();
    }

    Status visit_versioned(const std::string& prefix, VersionedVisitor fn) override {
        std::lock_guard<std::recursive_mutex> lock(rw_mutex_);
        tree_.visit_versioned(prefix, fn);
        return Status::Ok();
    }

    Status visit_snapshot(const std::string& prefix, SnapshotVisitor fn, uint64_t& version) override {
        std::lock_guard<std::recursive_mutex> lock(rw_mutex_);
        version = current_version_;
        tree_.visit_shared(prefix, [&](const std::string& key, const StoredValue& value, uint64_t) {
            return fn(key, value);
        });
        return Status::Ok();
    }

    uint32_t observe_revisions(const std::string& prefix, RevisionCallback cb, uint64_t& version) override {
        std::lock_guard<std::recursive_mutex> lock(rw_mutex_);
        version = current_version_;
        const auto id = ++next_watch_id_;
        observers_.push_back({id, prefix, std::move(cb)});
        return id;
    }

    uint32_t watch(const std::string& prefix, WatchCallback cb) override {
        std::lock_guard<std::recursive_mutex> lock(rw_mutex_);
        uint32_t id = ++next_watch_id_;
        watchers_.push_back(std::make_shared<Watcher>(id, prefix, std::move(cb)));
        return id;
    }

    void unwatch(uint32_t watch_id) override {
        std::shared_ptr<Watcher> subscription;
        {
            std::lock_guard<std::recursive_mutex> lock(rw_mutex_);
            auto it = std::find_if(watchers_.begin(), watchers_.end(), [watch_id](const auto& w) { return w->id == watch_id; });
            if (it == watchers_.end()) {
                observers_.erase(std::remove_if(observers_.begin(), observers_.end(),
                    [watch_id](const auto& o) { return o.id == watch_id; }), observers_.end());
                return;
            }
            subscription = std::move(*it);
            subscription->cancelled.store(true);
            watchers_.erase(it);
        }
        // A callback may need to read the tree before it can return.
        if (in_callback || !subscription->active.load()) return;
        std::unique_lock<std::mutex> lock(watch_mutex_);
        watch_cv_.wait(lock, [&] { return !subscription->active.load(); });
    }

    uint64_t current_version() const override {
        std::lock_guard<std::recursive_mutex> lock(rw_mutex_);
        return current_version_;
    }

    Status flush(bool all) override {
        return write_pending(all ? Batch::All : Batch::Due);
    }

    Status commit() override {
        if (!log_) return Status::Ok();
        if (state_ == JournalState::Unrecovered) return Status::InternalError("the journal has not been recovered");
        uint64_t target = 0;
        {
            std::lock_guard<std::recursive_mutex> lock(rw_mutex_);
            target = current_version_;
        }
        std::unique_lock<std::mutex> lock(commit_mutex_);
        while (committed_version_ < target) {
            // One caller writes; the others wait for it, and its batch, or
            // the next one, carries their changes too (group commit)
            if (committing_) {
                commit_cv_.wait(lock);
                continue;
            }
            Status s = Status::OutOfMemory();
            committing_ = true;
            lock.unlock();
            // Whatever happens to the batch, the next caller may write: a
            // writer that gave up would leave every later commit waiting
            try {
                s = write_pending(Batch::Urgent);
            } catch (const std::bad_alloc&) {
            }
            lock.lock();
            committing_ = false;
            commit_cv_.notify_all();
            if (!s.ok()) return s;
        }
        return Status::Ok();
    }

    JournalState journal_state() const override { return state_.load(); }

    bool persistence_stats(PersistenceStats& out) const override {
        if (!log_) return false;
        std::lock_guard<std::mutex> serial(flush_mutex_);
        FlashLogStats ls = log_->stats();
        out.flash_log = true;
        out.region_bytes = ls.region_bytes;
        out.capacity_bytes = log_->capacity_bytes();
        out.live_bytes = ls.live_bytes;
        out.live_keys = ls.live_keys;
        out.used_sectors = ls.used_sectors;
        out.sector_count = ls.sector_count;
        out.records_written = ls.records_written;
        out.bytes_written = ls.bytes_written;
        out.records_moved = ls.records_moved;
        out.sectors_erased = ls.sectors_erased;
        out.unchanged_skipped = unchanged_skipped_;
        out.write_errors = write_errors_;
        out.records_through_ram = ls.records_through_ram;
        out.refused_full = ls.refused_full;
        out.refused_no_space = ls.refused_no_space;
        out.refused_io = ls.refused_io;
        out.refused_out_of_memory = ls.refused_out_of_memory;
        out.last_error = FlashLog::error_name(last_refusal_);
        std::lock_guard<std::recursive_mutex> lock(rw_mutex_);
        out.pending_keys = pending_.size();
        return true;
    }

private:
    struct Pending {
        uint64_t due;     // steady_ms() by which the change is written
        bool deferred;    // Derived status only. commit() leaves it pending.
        bool reserved;    // made for a write that has not happened yet
        bool in_batch{false};  // a later mutation clears this before the batch finishes
    };
    // The pending changes a journal write takes: the due ones (the periodic
    // flush), every one but deferred status (commit), or all
    enum class Batch { Due, Urgent, All };
    // One change a batch writes. The value stays in the tree: it is written
    // from there, so a write needs no second block of the value's size
    // Map iterators remain valid across inserts. Only the serialized
    // writer erases them. Keep each entry until its sync succeeds so
    // even recovery from an allocation failure needs no new map nodes.
    using PendingMap = std::map<std::string, Pending>;
    struct Item { PendingMap::iterator slot; bool present; uint64_t rev; bool flash_only; };

    StoreOptions options_;
    mutable std::mutex replicate_mutex_;
    mutable std::recursive_mutex rw_mutex_;
    RadixTree tree_;
    LittleFSJournal journal_;
    std::unique_ptr<FlashLog> log_;
    PendingMap pending_;        // key -> its change not yet on flash
    std::map<std::string, uint64_t> deferred_fp_;   // Deferred keys: durable fingerprint last scheduled
    mutable std::mutex flush_mutex_;                        // one batch reaches the journal at a time, in order
    std::mutex commit_mutex_;
    std::condition_variable commit_cv_;
    bool committing_{false};                        // a commit() caller is writing a batch
    std::atomic<JournalState> state_{JournalState::Disabled};
    bool sync_pending_{false};    // survives a failed sync, including a batch with just a revision mark
    uint64_t committed_version_{0};                 // every change up to this revision is durable
    uint64_t revision_reserved_{0};
    size_t durable_bytes_{0};   // journal bytes the durable keys take once flushed
    uint64_t unchanged_skipped_{0};
    uint64_t write_errors_{0};
    FlashLog::Error last_refusal_{FlashLog::Error::None};
    uint64_t current_version_{0};
    uint32_t next_watch_id_{0};
    Watchers watchers_;
    std::vector<RevisionObserver> observers_;
    std::mutex watch_mutex_;
    std::condition_variable watch_cv_;

    // Bytes a put record of this key and a value of `value_bytes` takes in the journal
    static size_t journal_record_bytes(const std::string& key, size_t value_bytes) {
        return (24 + key.size() + value_bytes + 3) & ~static_cast<size_t>(3);
    }

    // The same for a key in the tree, whose value may be on flash only
    size_t record_bytes_locked(const std::string& key, size_t value_bytes, bool on_flash) const {
        return on_flash ? log_->record_bytes(key) : journal_record_bytes(key, value_bytes);
    }

    static bool is_key_ephemeral(const std::string& key) {
        return persist_class(key) == PersistClass::Ephemeral;
    }

    void schedule_flush_locked(const std::string& key, uint32_t delay_ms, bool deferred = false) {
        set_flush_locked(reserve_flush_locked(key), delay_ms, deferred);
    }

    // The pending entry of `key`, made (not due yet) when there is none: the
    // half of schedule_flush_locked that allocates
    PendingMap::iterator reserve_flush_locked(const std::string& key) {
        return pending_.try_emplace(key, Pending{~static_cast<uint64_t>(0), true, true}).first;
    }

    // The half that cannot fail
    void set_flush_locked(PendingMap::iterator it, uint32_t delay_ms, bool deferred) {
        const uint64_t due = steady_ms() + delay_ms;
        if (it->second.in_batch) {
            deferred = deferred && it->second.deferred;
            it->second = Pending{due, deferred, false};
            return;
        }
        if (it->second.reserved) {
            it->second = Pending{due, deferred, false};
            return;
        }
        if (due < it->second.due) it->second.due = due;
        if (!deferred) it->second.deferred = false;
    }

    Status write_pending(Batch batch) {
        if (!log_) return Status::Ok();
        Status result = Status::InternalError("flash journal write did not run");
        bool ran = false;
        auto run = [&]() { ran = true; result = write_batch(batch); };
        if (options_.io_call) options_.io_call(run);
        else run();
        if (!ran && state_ != JournalState::Unrecovered) state_ = JournalState::WriteFailed;
        return result;
    }

    Status write_batch(Batch batch) {
        std::lock_guard<std::mutex> serial(flush_mutex_);
        // The changes stay pending: a log started now would go over what
        // the journal holds
        if (state_ == JournalState::Unrecovered) return Status::InternalError("the flash journal could not be read at boot; nothing is written to it");
        std::vector<Item> items;
        try {
            Status result = write_items(batch, items);
            if (!result.ok()) state_ = JournalState::WriteFailed;
            return result;
        } catch (const std::bad_alloc&) {
            state_ = JournalState::WriteFailed;
            write_errors_++;
            return Status::OutOfMemory("out of memory while writing to the flash journal");
        }
    }

    // The status of an append the journal refused, by its cause
    Status refusal(const std::string& what) {
        const FlashLog::Error e = log_->last_error();
        last_refusal_ = e;
        switch (e) {
            case FlashLog::Error::Full:
                return Status::StorageFull("flash journal is full: " + std::to_string(log_->live_bytes()) + " of " +
                                           std::to_string(log_->capacity_bytes()) + " bytes live, " + what + " does not fit");
            case FlashLog::Error::TooLarge:
                return Status::StorageFull(what + " is larger than a flash journal record");
            case FlashLog::Error::OutOfMemory:
                return Status::OutOfMemory("out of memory while writing " + what + " to the flash journal");
            case FlashLog::Error::NoSpace: {
                const FlashLogStats ls = log_->stats();
                return Status::InternalError("flash journal could not free a sector for " + what + " (" +
                                             std::to_string(ls.used_sectors) + " of " + std::to_string(ls.sector_count) +
                                             " sectors in use)");
            }
            case FlashLog::Error::Unreadable:
                return Status::InternalError("the flash journal could not be read at boot; nothing is written to it");
            default:
                return Status::InternalError("flash I/O error while writing " + what + " to the journal");
        }
    }

    Status write_items(Batch batch, std::vector<Item>& items) {
        uint64_t mark = 0;
        uint64_t covered = 0;   // when the batch takes every urgent change: the revision they reach
        {
            std::lock_guard<std::recursive_mutex> lock(rw_mutex_);
            const uint64_t now = steady_ms();
            bool urgent_left = false;
            for (auto it = pending_.begin(); it != pending_.end();) {
                const bool take = batch == Batch::All || it->second.due <= now || (batch == Batch::Urgent && !it->second.deferred);
                if (!take) {
                    if (!it->second.deferred) urgent_left = true;
                    ++it;
                    continue;
                }
                Item item;
                item.slot = it;
                bool ephemeral = false;
                bool on_flash = false;
                item.present = tree_.stat(item.slot->first, nullptr, &item.rev, &ephemeral, &on_flash) && !ephemeral;
                // A released value is in the journal already
                if (item.present && on_flash) { it = pending_.erase(it); continue; }
                if (!item.present) item.rev = current_version_;
                item.flash_only = persist_class(item.slot->first) == PersistClass::FlashOnly;
                items.push_back(item);
                it->second.in_batch = true;
                ++it;
            }
            // Deletes first: the space they free is counted already when a
            // put in the same batch is checked against the journal's capacity
            std::stable_partition(items.begin(), items.end(), [](const Item& i) { return !i.present; });
            if (!urgent_left) covered = current_version_;
            if (current_version_ + kRevisionBlock / 2 > revision_reserved_) mark = current_version_ + kRevisionBlock;
        }
        Status result = Status::Ok();
        if (mark) {
            sync_pending_ = true;
            if (log_->append_revision_mark(mark)) {
                std::lock_guard<std::recursive_mutex> lock(rw_mutex_);
                revision_reserved_ = mark;
            } else {
                write_errors_++;
                result = refusal("the revision mark");
            }
        }
        for (size_t i = 0; i < items.size(); ++i) {
            Item& item = items[i];
            bool ok = true;
            if (item.present) {
                // Pin the immutable value via refcount under rw_mutex_, then
                // fingerprint and write to the flash journal outside the lock.
                StoredValue retained;
                {
                    std::lock_guard<std::recursive_mutex> lock(rw_mutex_);
                    bool ephemeral = false;
                    bool released = false;
                    if (!tree_.stat(item.slot->first, nullptr, &item.rev, &ephemeral, &released, &retained) ||
                        ephemeral || released) {
                        continue;
                    }
                }
                const std::string& value = value_text(retained);
                const uint64_t fp = value_fingerprint(value);
                if (log_->has_value(item.slot->first, fp)) {
                    unchanged_skipped_++;
                    continue;
                }
                sync_pending_ = true;
                ok = log_->append_put(item.slot->first, value, item.rev, fp);
            } else {
                sync_pending_ = true;
                ok = log_->append_delete(item.slot->first, item.rev);
            }
            if (!ok) {
                write_errors_++;
                result = refusal(item.slot->first);
                // Out of memory may pass soon; the other causes do not
                const uint32_t retry_ms = result.code == StatusCode::OutOfMemory ? 1000 : 5000;
                std::lock_guard<std::recursive_mutex> lock(rw_mutex_);
                set_flush_locked(item.slot, retry_ms, false);
            }
        }
        // An earlier append can already match the index even if the
        // device refused its sync. Retry that barrier before acknowledging
        // the revision or releasing a FlashOnly value from RAM.
        if (sync_pending_) {
            if (!log_->sync()) {
                ++write_errors_;
                return Status::InternalError("flash journal sync failed");
            }
            sync_pending_ = false;
        }
        if (!items.empty()) {
            std::lock_guard<std::recursive_mutex> lock(rw_mutex_);
            for (const auto& item : items) {
                if (!item.slot->second.in_batch) continue;
                if (item.present && item.flash_only) tree_.release_value(item.slot->first, item.rev);
                pending_.erase(item.slot);
            }
        }
        if (result.ok() && covered) {
            state_ = JournalState::Ready;
            {
                std::lock_guard<std::mutex> lock(commit_mutex_);
                if (covered > committed_version_) committed_version_ = covered;
            }
            commit_cv_.notify_all();
        }
        return result;
    }

    static uint64_t extract_resource_version(const std::string& json) {
        const size_t meta = models::member_offset(json, 0, "metadata");
        const size_t start = meta == std::string::npos ? 0 : meta;
        size_t pos = models::member_offset(json, start, "resourceVersion");
        if (pos == std::string::npos) return 1;
        if (json[pos] == '"') ++pos;
        uint64_t val = 0;
        while (pos < json.size() && std::isdigit(static_cast<unsigned char>(json[pos]))) {
            val = val * 10 + (json[pos] - '0');
            ++pos;
        }
        return val == 0 ? 1 : val;
    }

    bool observed(const std::string& key) const {
        return std::any_of(observers_.begin(), observers_.end(), [&](const auto& o) { return key.rfind(o.prefix, 0) == 0; });
    }

    void publish_revision(const RevisionEvent& event) const {
        for (const auto& observer : observers_)
            if (event->key.rfind(observer.prefix, 0) == 0) observer.callback(event);
    }

    Watchers collect_matching_watchers(const std::string& key) const {
        Watchers callbacks;
        for (const auto& w : watchers_) {
            if (key.rfind(w->prefix, 0) == 0) callbacks.push_back(w);
        }
        return callbacks;
    }

    struct Delivery {
        RadixStore& store;
        Watcher& watcher;
        bool nested{in_callback};
        ~Delivery() {
            in_callback = nested;
            if (watcher.active.fetch_sub(1) == 1 && watcher.cancelled.load()) {
                std::lock_guard<std::mutex> lock(store.watch_mutex_);
                store.watch_cv_.notify_all();
            }
        }
    };

    void notify_watchers(const Watchers& callbacks, const WatchEvent& event) {
        for (const auto& w : callbacks) {
            // Acquire before checking cancellation so unwatch either sees
            // this call in flight or prevents it from entering user code.
            w->active.fetch_add(1);
            Delivery delivery{*this, *w};
            if (w->cancelled.load() || !w->callback) continue;
            in_callback = true;
            w->callback(event);
        }
    }
};

std::unique_ptr<Store> create_radix_store(StoreOptions options) {
    return std::make_unique<RadixStore>(std::move(options));
}

} // namespace kube32::storage
