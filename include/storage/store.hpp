#pragma once

#include <string>
#include <vector>
#include <functional>
#include <cstdint>
#include <memory>
#include <utility>

#include "mem/function_ref.hpp"
#include "storage/persist_policy.hpp"
#include "storage/stored_value.hpp"

namespace kube32::storage {

enum class StatusCode {
    Ok = 0,
    NotFound = 1,
    AlreadyExists = 2,
    InvalidArgument = 3,
    StorageFull = 4,
    VersionConflict = 5,
    InternalError = 6,
    OutOfMemory = 7,    // the write did not happen for lack of memory; it may succeed later
    Forbidden = 8
};

struct Status {
    StatusCode code;
    std::string message;

    bool ok() const { return code == StatusCode::Ok; }

    static Status Ok() { return {StatusCode::Ok, ""}; }
    static Status NotFound(std::string msg = "Key not found") { 
        return {StatusCode::NotFound, std::move(msg)}; 
    }
    static Status AlreadyExists(std::string msg = "Key already exists") { 
        return {StatusCode::AlreadyExists, std::move(msg)}; 
    }
    static Status InvalidArgument(std::string msg) { 
        return {StatusCode::InvalidArgument, std::move(msg)}; 
    }
    static Status StorageFull(std::string msg = "Storage full or out of space") { 
        return {StatusCode::StorageFull, std::move(msg)}; 
    }
    static Status VersionConflict(std::string msg = "ResourceVersion conflict") { 
        return {StatusCode::VersionConflict, std::move(msg)}; 
    }
    static Status InternalError(std::string msg) { 
        return {StatusCode::InternalError, std::move(msg)}; 
    }
    static Status OutOfMemory(std::string msg = "out of memory") {
        return {StatusCode::OutOfMemory, std::move(msg)};
    }
    static Status Forbidden(std::string msg) { return {StatusCode::Forbidden, std::move(msg)}; }
};

enum class WatchEventType {
    Added = 0,
    Modified = 1,
    Deleted = 2
};

struct WatchEvent {
    WatchEvent(WatchEventType kind, const std::string& path, StoredValue object, uint64_t version, StoredValue prior = {})
        : type(kind), key(path), resource_version(version), value(std::move(object)), displaced(std::move(prior)) {}

    WatchEventType type;
    std::string key;
    uint64_t resource_version;
    // The event pins only these two immutable payloads. A deletion
    // carries the removed object in value. References retain the
    // string interface used by synchronous watch callbacks.
    const StoredValue value, displaced;
    const std::string& json{value_text(value)};
    const std::string& previous{value_text(displaced)};
};

using WatchCallback = std::function<void(const WatchEvent& event)>;
using RevisionEvent = std::shared_ptr<const WatchEvent>;
using RevisionCallback = std::function<void(const RevisionEvent& event)>;

class FlashRegion;

struct StoreOptions {
    std::string base_path{"/spiffs"};
    bool enable_flash_persistence{true};
    size_t max_value_size_bytes{64 * 1024}; // 64KB max per JSON manifest
    // Raw flash for the log-structured journal (storage/flash_log.hpp). When
    // set, it replaces the file-per-key journal under base_path: changes are
    // written by flush() and commit(), coalesced per key, and Leases, Events
    // and Node heartbeats are kept off flash (storage/persist_policy.hpp).
    FlashRegion* flash_region{nullptr};
    uint32_t flush_delay_ms{1000};            // longest a change to a durable key waits for flush()
    uint32_t deferred_flush_delay_ms{600000}; // the same for Node status heartbeats
    // Runs the journal writes of flush() and commit(). On the ESP32 the node
    // sets hal::node_storage_call, which moves them onto a stack in internal
    // RAM; unset, they run on the calling thread.
    std::function<void(const std::function<void()>&)> io_call{};
    // Optional quorum backend. Invoked under the same lock as the CAS check.
    uint64_t initial_revision{0};
    using RestoreEntry = std::function<void(const std::string&, const std::string&, uint64_t)>;
    std::function<void(const RestoreEntry&)> restore{};
    std::function<bool(uint64_t, const std::string&, const std::string*)> replicate{};
};

// Readiness is cheap to sample even while the journal is syncing. A store
// used without a flash log is healthy in its configured mode.
enum class JournalState : uint8_t { Disabled, Ready, Unrecovered, WriteFailed };

struct PersistenceStats {
    bool flash_log{false};
    size_t region_bytes{0};
    size_t capacity_bytes{0};     // live bytes the journal accepts
    size_t live_bytes{0};
    size_t live_keys{0};
    size_t used_sectors{0};
    size_t sector_count{0};
    size_t pending_keys{0};       // changed in RAM, not yet on flash
    uint64_t records_written{0};
    uint64_t bytes_written{0};
    uint64_t records_moved{0};
    uint64_t sectors_erased{0};
    uint64_t unchanged_skipped{0};  // flushes of a value identical to the one on flash
    uint64_t write_errors{0};
    uint64_t records_through_ram{0};  // moved through RAM: the free sectors could not take them
    // Journal appends refused, by cause
    uint64_t refused_full{0};
    uint64_t refused_no_space{0};
    uint64_t refused_io{0};
    uint64_t refused_out_of_memory{0};
    const char* last_error{"none"};   // cause of the last refused append
};

// One stored object as Store::visit() hands it over: its key and value, both
// valid only during the call. Returning false ends the visit.
using Visitor = mem::FunctionRef<bool(const std::string& key, const std::string& json)>;
using SnapshotVisitor = mem::FunctionRef<bool(const std::string& key, const StoredValue& value)>;
using VersionedVisitor = mem::FunctionRef<bool(const std::string& key, const std::string& json, uint64_t version)>;

class Store {
public:
    virtual ~Store() = default;

    // Installed during bootstrap. Run under the write lock after version
    // checks, before any journal or in-memory change. An admission check
    // may read this store, including a prefix, but must never write.
    using WriteCheck = Status (*)(Store&, const std::string& key, const std::string& json, bool exists);
    virtual void set_write_check(WriteCheck check) = 0;

    // Base contract (matches PROJECT.md Section 4.1)
    virtual Status get(const std::string& key, std::string& out_json) = 0;
    virtual Status put(const std::string& key, const std::string& json, bool overwrite) = 0;
    // Transfer immutable module bytes without a second piece-sized
    // allocation. A refused create leaves the bytes available for retry.
    Status create_blob(const std::string& key, const StoredValue& bytes) {
        if (!bytes || persist_class(key) != PersistClass::FlashOnly)
            return Status::InvalidArgument("Expected an immutable blob and a /blobs/ key");
        return create_blob_value(key, bytes);
    }
    // A nonzero revision guards a controller delete against a concurrent
    // change, including a replacement that reused the same name.
    virtual Status remove(const std::string& key, uint64_t expected_version = 0) = 0;
    virtual Status list(const std::string& prefix, std::vector<std::string>& out_jsons) = 0;
    virtual Status persist() = 0; // Atomic LittleFS commit
    virtual Status recover() = 0; // Restore on boot

    // Extended operational methods for Kubernetes controllers
    virtual Status get_extended(const std::string& key, std::string& out_json, uint64_t* out_version) = 0;
    virtual Status put_extended(const std::string& key, const std::string& json, 
                                bool overwrite, bool persist_to_flash, 
                                uint64_t expected_version = 0, 
                                uint64_t* out_version = nullptr) = 0;
    virtual Status list_extended(const std::string& prefix, 
                                 std::vector<std::string>& out_jsons, 
                                 std::vector<std::string>* out_keys) = 0;
    // Calls `fn` with every key under `prefix` and its value, in key order,
    // without copying either. `fn` runs under the store's lock: it must not
    // write to the store, and it copies only what it keeps. A value that
    // only the flash journal holds arrives empty, as list() returns it.
    virtual Status visit(const std::string& prefix, Visitor fn) {
        std::vector<std::string> jsons, keys;
        Status s = list_extended(prefix, jsons, &keys);
        for (size_t i = 0; s.ok() && i < jsons.size(); ++i) {
            if (!fn(keys[i], jsons[i])) break;
        }
        return s;
    }
    // Same lifetime as visit(). Backends without an indexed revision
    // supply zero so callers can fall back to metadata.resourceVersion.
    virtual Status visit_versioned(const std::string& prefix, VersionedVisitor fn) {
        return visit(prefix, [&](const std::string& key, const std::string& json) { return fn(key, json, 0); });
    }
    // Read a collection and its resourceVersion under the same lock,
    // including an empty collection. Set version before invoking fn.
    // A reader may retain a copy of the handle after the visit, even if
    // a concurrent write then changes or removes the object.
    virtual Status visit_snapshot(const std::string& prefix, SnapshotVisitor fn, uint64_t& version) = 0;
    // For ordered API event queues. Runs under the tree lock in revision
    // order. Only enqueue a reference here. No I/O, exceptions or calls
    // into the store. The returned version is the subscription boundary.
    virtual uint32_t observe_revisions(const std::string& prefix, RevisionCallback cb, uint64_t& version) = 0;
    // Notifications run on the writer after it releases the tree lock.
    // Multiple writers may call the same subscription concurrently.
    virtual uint32_t watch(const std::string& prefix, WatchCallback cb) = 0;
    // Cancel pending notifications. Outside a callback this also waits
    // for running calls to finish, so the subscriber can release its state.
    // Inside a callback cancellation never waits for another callback.
    virtual void unwatch(uint32_t watch_id) = 0;
    virtual uint64_t current_version() const = 0;

    // Writes the changes that are due (all of them with `all`) to the flash
    // journal. A no-op for the file journal and RAM-only stores.
    virtual Status flush(bool all = false) { (void)all; return Status::Ok(); }
    // Returns once every change made before the call is durable in the flash
    // journal, except derived status (Node, ResourceQuota, ReplicaSet, HPA)
    // and RAM-only keys.
    // Callers that overlap share one journal write and one sync. Not OK when
    // a change could not be written; it stays pending and is retried.
    virtual Status commit() { return Status::Ok(); }
    virtual JournalState journal_state() const { return JournalState::Disabled; }
    // False when the store has no flash journal.
    virtual bool persistence_stats(PersistenceStats& out) const { (void)out; return false; }

protected:
    virtual Status create_blob_value(const std::string& key, const StoredValue& bytes) {
        return put_extended(key, *bytes, false, true);
    }
};

// Factory to create standard store instance
std::unique_ptr<Store> create_radix_store(StoreOptions options = {});

// Returns `json` with metadata.resourceVersion set to `version` (inserted when
// absent). Exposed for tests; the radix store applies it on every put.
std::string inject_resource_version(const std::string& json, uint64_t version);

} // namespace kube32::storage
