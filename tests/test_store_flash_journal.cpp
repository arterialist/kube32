// Object store persistence on raw flash: the log-structured journal
// (storage/flash_log.hpp), its recovery after power cuts, reclamation, the
// store's write coalescing and key classes (storage/persist_policy.hpp), and
// commit(): API writes are in the journal before the API answers. Journal
// writes on a fragmented heap and a journal with no free sector run with the
// allocator below.

#include "storage/store.hpp"
#include "storage/flash_log.hpp"
#include "storage/persist_policy.hpp"
#include "api/route_handler.hpp"
#include "mem/monotonic_arena.hpp"

#include <algorithm>
#include <atomic>
#include <cassert>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <functional>
#include <unistd.h>
#include <iostream>
#include <map>
#include <random>
#include <string>
#include <thread>
#include <vector>

using namespace kube32::storage;
namespace api = kube32::api;

// Allocations larger than this fail, as on a fragmented heap whose largest
// free block has this size
static std::atomic<size_t> g_largest_block{~static_cast<size_t>(0)};

void* operator new(size_t n) {
    if (n > g_largest_block.load(std::memory_order_relaxed)) throw std::bad_alloc();
    if (void* p = std::malloc(n ? n : 1)) return p;
    throw std::bad_alloc();
}
void* operator new[](size_t n) { return operator new(n); }
void operator delete(void* p) noexcept { std::free(p); }
void operator delete[](void* p) noexcept { std::free(p); }
void operator delete(void* p, size_t) noexcept { std::free(p); }
void operator delete[](void* p, size_t) noexcept { std::free(p); }

struct LargestBlock {
    explicit LargestBlock(size_t n) { g_largest_block = n; }
    ~LargestBlock() { g_largest_block = ~static_cast<size_t>(0); }
};

static std::string pod_json(const std::string& name, const std::string& payload) {
    return "{\"kind\":\"Pod\",\"metadata\":{\"name\":\"" + name + "\",\"namespace\":\"default\"},\"spec\":{\"x\":\"" + payload + "\"}}";
}

static std::string node_json(const std::string& name, const std::string& ready, int free_ki, const std::string& label = "a") {
    return "{\"kind\":\"Node\",\"metadata\":{\"name\":\"" + name + "\",\"labels\":{\"tier\":\"" + label + "\"}},"
           "\"spec\":{},\"status\":{\"conditions\":[{\"type\":\"Ready\",\"status\":\"" + ready + "\"}],"
           "\"allocatable\":{\"memory\":\"" + std::to_string(free_ki) + "Ki\"}}}";
}

// The payload pod_json() put in spec.x
static std::string spec_x(const std::string& json) {
    size_t at = json.find("\"x\":\"");
    if (at == std::string::npos) return std::string();
    at += 5;
    return json.substr(at, json.find('"', at) - at);
}

static api::HttpResponse call(api::RouteHandler& h, api::HttpMethod method, const std::string& uri, const std::string& body = "") {
    api::HttpRequest req;
    req.method = method;
    req.raw_uri = uri;
    api::normalize_uri(uri, req.path, req.query_string);
    req.body = body;
    req.content_type = "application/json";
    kube32::mem::MonotonicArena arena;
    return h.handle_request(req, arena);
}

static std::string config_map(const std::string& name, const std::string& value) {
    return "{\"apiVersion\":\"v1\",\"kind\":\"ConfigMap\",\"metadata\":{\"name\":\"" + name + "\"},\"data\":{\"v\":\"" + value + "\"}}";
}

static StoreOptions log_options(FlashRegion& region) {
    StoreOptions o;
    o.enable_flash_persistence = true;
    o.flash_region = &region;
    o.flush_delay_ms = 0;
    o.deferred_flush_delay_ms = 3600 * 1000;
    return o;
}

static void test_store_survives_restart() {
    std::cout << "[RUN] test_store_survives_restart" << std::endl;
    RamFlashRegion flash(64 * 4096);
    uint64_t version_before = 0;
    {
        auto store = create_radix_store(log_options(flash));
        assert(store->recover().ok());
        assert(store->put("/registry/pods/default/web", pod_json("web", "v1"), false).ok());
        assert(store->put("/registry/deployments/default/api", "{\"kind\":\"Deployment\",\"metadata\":{\"name\":\"api\"}}", false).ok());
        assert(store->put("/registry/pods/default/gone", pod_json("gone", "x"), false).ok());
        assert(store->put("/registry/pods/default/heartbeat", pod_json("heartbeat", "v1"), false).ok());
        assert(store->put("/registry/configmaps/telemetry/site", config_map("site", "station-a"), false).ok());
        assert(store->put("/registry/jobs/default/telemetry-upload", R"({"metadata":{"name":"telemetry-upload"}})", false).ok());
        // Leases and Events never reach flash, but they take revisions
        for (int i = 0; i < 50; ++i) {
            assert(store->put("/registry/leases/kube-node-lease/n1", "{\"metadata\":{\"name\":\"n1\"},\"spec\":{\"i\":" + std::to_string(i) + "}}", true).ok());
        }
        assert(store->put_extended("/registry/events/default/e1", "{\"metadata\":{\"name\":\"e1\"}}", true, false).ok());
        assert(store->flush(false).ok());
        assert(store->remove("/registry/pods/default/gone").ok());
        assert(store->put("/registry/pods/default/web", pod_json("web", "v2"), true).ok());
        assert(store->flush(false).ok());
        version_before = store->current_version();
        PersistenceStats ps;
        assert(store->persistence_stats(ps));
        assert(ps.live_keys == 5);
        assert(ps.pending_keys == 0);
    }
    auto store = create_radix_store(log_options(flash));
    assert(store->recover().ok());
    std::string json;
    assert(store->get("/registry/pods/default/web", json).ok());
    assert(json.find("\"v2\"") != std::string::npos);
    assert(store->get("/registry/deployments/default/api", json).ok());
    assert(store->get("/registry/pods/default/heartbeat", json).ok() && spec_x(json) == "v1");
    assert(store->get("/registry/configmaps/telemetry/site", json).ok() && json.find("station-a") != std::string::npos);
    assert(store->get("/registry/jobs/default/telemetry-upload", json).ok());
    assert(store->get("/registry/pods/default/gone", json).code == StatusCode::NotFound);
    assert(store->get("/registry/leases/kube-node-lease/n1", json).code == StatusCode::NotFound);
    assert(store->get("/registry/events/default/e1", json).code == StatusCode::NotFound);
    // Revisions handed out before the restart (the lease's included) are never reused
    assert(store->current_version() > version_before);
    std::cout << "[PASS] test_store_survives_restart" << std::endl;
}

static void test_writes_coalesce_and_unchanged_values_skip() {
    std::cout << "[RUN] test_writes_coalesce_and_unchanged_values_skip" << std::endl;
    RamFlashRegion flash(64 * 4096);
    StoreOptions o = log_options(flash);
    o.flush_delay_ms = 60000;   // nothing is due before an explicit full flush
    auto store = create_radix_store(o);
    assert(store->recover().ok());
    for (int i = 0; i < 100; ++i) {
        assert(store->put("/registry/pods/default/busy", pod_json("busy", std::to_string(i)), true).ok());
    }
    assert(store->flush(false).ok());
    PersistenceStats ps;
    store->persistence_stats(ps);
    assert(ps.pending_keys == 1);
    assert(ps.live_keys == 0);
    assert(store->flush(true).ok());
    store->persistence_stats(ps);
    const uint64_t after_first = ps.records_written;
    assert(ps.live_keys == 1);
    // Rewriting the same content (only resourceVersion differs) costs nothing
    assert(store->put("/registry/pods/default/busy", pod_json("busy", "99"), true).ok());
    assert(store->flush(true).ok());
    store->persistence_stats(ps);
    assert(ps.records_written == after_first);
    assert(ps.unchanged_skipped == 1);
    std::cout << "[PASS] test_writes_coalesce_and_unchanged_values_skip" << std::endl;
}

static void test_node_heartbeats_are_deferred() {
    std::cout << "[RUN] test_node_heartbeats_are_deferred" << std::endl;
    assert(persist_class("/registry/nodes/a") == PersistClass::Deferred);
    assert(persist_class("/registry/leases/kube-node-lease/a") == PersistClass::Ephemeral);
    assert(persist_class("/registry/events/default/x") == PersistClass::Ephemeral);
    assert(persist_class("/registry/pods/default/x") == PersistClass::Immediate);

    RamFlashRegion flash(64 * 4096);
    auto store = create_radix_store(log_options(flash));
    assert(store->recover().ok());
    const std::string key = "/registry/nodes/board-1";
    assert(store->put(key, node_json("board-1", "True", 100), false).ok());
    assert(store->flush(false).ok());
    PersistenceStats ps;
    store->persistence_stats(ps);
    uint64_t written = ps.records_written;
    assert(written >= 1);
    // Heartbeats: free memory moves, nothing durable changes
    for (int i = 0; i < 20; ++i) {
        auto node = node_json("board-1", "True", 100 + i);
        auto n = std::to_string(i);
        node.insert(node.find("\"labels\""), R"("annotations":{"kube32.io/memory-free":")" + n +
            R"(Ki","kube32.io/heap-free":")" + n + R"(Ki","kube32.io/psram-free":")" + n +
            R"(Ki","kube32.io/sd-free":")" + n + R"(Mi","kube32.io/storage-free":")" + n +
            R"(Mi","kube32.io/free-peripherals":")" + n + R"("},)");
        assert(store->put(key, node, true).ok());
        assert(store->flush(false).ok());
    }
    store->persistence_stats(ps);
    assert(ps.records_written == written);
    assert(ps.pending_keys == 1);
    // Storage identity and user annotations still commit immediately.
    for (const char* annotation : {"kube32.io/storage-medium", "kube32.io/storage-capacity", "example.com/free"}) {
        auto node = node_json("board-1", "True", 119);
        node.insert(node.find("\"labels\""), std::string(R"("annotations":{")") + annotation + R"(":"changed"},)");
        assert(store->put(key, node, true).ok());
        assert(store->commit().ok());
        store->persistence_stats(ps);
        assert(ps.records_written > written);
        written = ps.records_written;
    }
    // NotReady is written right away, and so is a label change
    assert(store->put(key, node_json("board-1", "Unknown", 120), true).ok());
    assert(store->flush(false).ok());
    store->persistence_stats(ps);
    assert(ps.records_written > written);
    written = ps.records_written;
    assert(store->put(key, node_json("board-1", "Unknown", 121, "b"), true).ok());
    assert(store->flush(false).ok());
    store->persistence_stats(ps);
    assert(ps.records_written > written);
    std::cout << "[PASS] test_node_heartbeats_are_deferred" << std::endl;
}

static void test_reclamation_rotates_sectors(bool nor) {
    std::cout << "[RUN] test_reclamation_rotates_sectors (" << (nor ? "NOR flash" : "file image") << ")" << std::endl;
    const size_t sectors = 48;
    RamFlashRegion flash(sectors * 4096, 4096, nor);
    std::map<std::string, std::string> expect;
    {
        StoreOptions o = log_options(flash);
        o.max_value_size_bytes = 8 * 1024;
        auto store = create_radix_store(o);
        assert(store->recover().ok());
        std::mt19937 rng(7);
        for (int round = 0; round < 3000; ++round) {
            std::string key = "/registry/configmaps/default/cm-" + std::to_string(rng() % 12);
            std::string payload(200 + rng() % 900, static_cast<char>('a' + round % 26));
            std::string json = pod_json(key.substr(key.rfind('/') + 1), payload + std::to_string(round));
            assert(store->put(key, json, true).ok());
            if (rng() % 9 == 0) { store->remove(key); expect.erase(key); }
            else expect[key] = payload + std::to_string(round);
            assert(store->flush(false).ok());
        }
        PersistenceStats ps;
        store->persistence_stats(ps);
        // The log went around the region many times: every sector was reused
        assert(!nor || ps.sectors_erased > sectors * 10);
        assert(ps.bytes_written > sectors * 4096 * 10);
        assert(ps.records_moved > 0);
        assert(ps.write_errors == 0);
        std::cout << "  " << ps.records_written << " records, " << ps.sectors_erased << " erases over " << sectors
                  << " sectors, " << ps.records_moved << " moved, live " << ps.live_bytes << " B" << std::endl;
    }
    auto store = create_radix_store(log_options(flash));
    assert(store->recover().ok());
    std::vector<std::string> all;
    store->list("/registry/configmaps/", all);
    assert(all.size() == expect.size());
    for (const auto& kv : expect) {
        std::string json;
        assert(store->get(kv.first, json).ok());
        assert(json.find(kv.second) != std::string::npos);
    }
    std::cout << "[PASS] test_reclamation_rotates_sectors" << std::endl;
}

static void test_large_values_span_sectors() {
    std::cout << "[RUN] test_large_values_span_sectors" << std::endl;
    RamFlashRegion flash(80 * 4096);
    std::string big(30000, 'z');
    {
        auto store = create_radix_store(log_options(flash));
        assert(store->recover().ok());
        for (int i = 0; i < 6; ++i) {
            assert(store->put("/registry/configmaps/default/big", pod_json("big", big + std::to_string(i)), true).ok());
            assert(store->put("/registry/configmaps/default/small", pod_json("small", std::to_string(i)), true).ok());
            assert(store->flush(false).ok());
        }
    }
    auto store = create_radix_store(log_options(flash));
    assert(store->recover().ok());
    std::string json;
    assert(store->get("/registry/configmaps/default/big", json).ok());
    assert(json.find(big + "5") != std::string::npos);
    assert(store->get("/registry/configmaps/default/small", json).ok());
    std::cout << "[PASS] test_large_values_span_sectors" << std::endl;
}

// A power cut at any byte of a write leaves every key at a value it had: the
// last one that was completely written, or the one being written.
static void test_power_cut_at_every_point(bool nor) {
    std::cout << "[RUN] test_power_cut_at_every_point (" << (nor ? "NOR flash" : "file image") << ")" << std::endl;
    std::mt19937 rng(11);
    int cuts = 0;
    for (long long budget = 0; budget < 90000; budget += 37 + rng() % 400) {
        RamFlashRegion flash(24 * 4096, 4096, nor);
        std::map<std::string, std::string> committed;
        std::map<std::string, std::string> attempted;
        {
            StoreOptions o = log_options(flash);
            o.max_value_size_bytes = 6 * 1024;
            auto store = create_radix_store(o);
            assert(store->recover().ok());
            for (int i = 0; i < 40; ++i) {
                std::string key = "/registry/services/default/s" + std::to_string(i % 5);
                std::string value = "v" + std::to_string(i) + std::string(150 + (i * 97) % 700, 'q');
                store->put(key, pod_json("s", value), true);
                committed[key] = value;
            }
            assert(store->flush(true).ok());
            flash.set_write_budget(budget);
            for (int i = 40; i < 140; ++i) {
                std::string key = "/registry/services/default/s" + std::to_string(i % 5);
                std::string value = "v" + std::to_string(i) + std::string(150 + (i * 97) % 700, 'q');
                store->put(key, pod_json("s", value), true);
                attempted[key] = value;
                store->flush(true);
            }
        }
        flash.set_write_budget(-1);
        StoreOptions o = log_options(flash);
        o.max_value_size_bytes = 6 * 1024;
        auto store = create_radix_store(o);
        assert(store->recover().ok());
        for (int k = 0; k < 5; ++k) {
            std::string key = "/registry/services/default/s" + std::to_string(k);
            std::string json;
            assert(store->get(key, json).ok());
            // The recovered value is one this key had at some point at or after the full flush
            size_t at = json.find("\"x\":\"v");
            assert(at != std::string::npos);
            int idx = std::atoi(json.c_str() + at + 6);
            assert(idx >= 35 && idx % 5 == k);
            std::string expect = "v" + std::to_string(idx) + std::string(150 + (idx * 97) % 700, 'q');
            assert(json.find(expect + "\"") != std::string::npos);
        }
        // The recovered log keeps working
        assert(store->put("/registry/services/default/after", pod_json("after", "ok"), false).ok());
        assert(store->flush(true).ok());
        auto again = create_radix_store(o);
        assert(again->recover().ok());
        std::string json;
        assert(again->get("/registry/services/default/after", json).ok());
        ++cuts;
    }
    std::cout << "  " << cuts << " power cuts recovered" << std::endl;
    std::cout << "[PASS] test_power_cut_at_every_point" << std::endl;
}

static void test_full_journal_refuses_creates() {
    std::cout << "[RUN] test_full_journal_refuses_creates" << std::endl;
    RamFlashRegion flash(40 * 4096);
    StoreOptions o = log_options(flash);
    o.max_value_size_bytes = 4096;
    auto store = create_radix_store(o);
    assert(store->recover().ok());
    std::string payload(3000, 'f');
    int created = 0;
    Status last = Status::Ok();
    for (int i = 0; i < 200; ++i) {
        last = store->put("/registry/configmaps/default/c" + std::to_string(i), pod_json("c", payload), false);
        if (!last.ok()) break;
        ++created;
        assert(store->flush(false).ok());
    }
    assert(last.code == StatusCode::StorageFull);
    assert(created > 5);
    // Updates and deletes still work when full
    assert(store->put("/registry/configmaps/default/c0", pod_json("c", "small"), true).ok());
    assert(store->remove("/registry/configmaps/default/c1").ok());
    assert(store->flush(false).ok());
    std::cout << "[PASS] test_full_journal_refuses_creates (" << created << " objects)" << std::endl;
}

static void test_file_region_survives_reopen() {
    std::cout << "[RUN] test_file_region_survives_reopen" << std::endl;
    char path[] = "/tmp/kube32_flash_image_XXXXXX";
    int fd = mkstemp(path);
    assert(fd >= 0);
    close(fd);
    std::remove(path);
    {
        auto region = create_file_flash_region(path, 32 * 4096);
        assert(region);
        auto store = create_radix_store(log_options(*region));
        assert(store->recover().ok());
        assert(store->put("/registry/namespaces/team", "{\"kind\":\"Namespace\",\"metadata\":{\"name\":\"team\"}}", false).ok());
        assert(store->flush(true).ok());
    }
    auto region = create_file_flash_region(path, 32 * 4096);
    auto store = create_radix_store(log_options(*region));
    assert(store->recover().ok());
    std::string json;
    assert(store->get("/registry/namespaces/team", json).ok());
    std::remove(path);
    std::cout << "[PASS] test_file_region_survives_reopen" << std::endl;
}

// The control plane crashes several times in a row, each time at any byte of
// a journal write, and recovers in between. Every change whose commit()
// returned before the cut comes back (or a later change to the same key), on
// NOR flash and on a file image alike, and revisions never go back.
static void test_repeated_crashes_keep_committed_writes(bool nor) {
    std::cout << "[RUN] test_repeated_crashes_keep_committed_writes (" << (nor ? "NOR flash" : "file image") << ")" << std::endl;
    struct Known {
        bool present{false};
        std::string value;
        std::vector<std::string> later;   // written after it, not committed
        bool later_delete{false};
    };
    int cuts = 0;
    for (int trial = 0; trial < 60; ++trial) {
        std::mt19937 rng(100 + trial);
        const size_t sectors = 12 + rng() % 12;
        RamFlashRegion flash(sectors * 4096, 4096, nor);
        std::map<std::string, Known> known;
        uint64_t committed_version = 0;
        const int boots = 6;
        for (int boot = 0; boot < boots; ++boot) {
            flash.set_write_budget(-1);
            StoreOptions o = log_options(flash);
            o.flush_delay_ms = 60000;   // only commit() writes
            o.max_value_size_bytes = 3000;
            auto store = create_radix_store(o);
            assert(store->recover().ok());
            assert(store->current_version() > committed_version);
            for (auto& kv : known) {
                std::string json;
                Known& k = kv.second;
                if (store->get(kv.first, json).ok()) {
                    const std::string v = spec_x(json);
                    assert((k.present && v == k.value) || std::find(k.later.begin(), k.later.end(), v) != k.later.end());
                    k.present = true;
                    k.value = v;
                } else {
                    assert(!k.present || k.later_delete);
                    k.present = false;
                }
                k.later.clear();
                k.later_delete = false;
            }
            if (boot + 1 < boots) flash.set_write_budget(static_cast<long long>(rng() % (sectors * 4096)));
            for (int i = 0; i < 60; ++i) {
                const std::string key = "/registry/configmaps/default/c" + std::to_string(rng() % 8);
                const bool del = rng() % 6 == 0;
                const std::string value = "b" + std::to_string(boot) + "-" + std::to_string(i) + std::string(rng() % 1800, 'k');
                Status s = del ? store->remove(key) : store->put_extended(key, pod_json("c", value), true, true);
                if (!s.ok()) continue;
                Known& k = known[key];
                if (del) k.later_delete = true;
                else k.later.push_back(value);
                // Committed when every byte of it reached flash before the cut
                if (store->commit().ok() && flash.write_budget() != 0) {
                    k.present = !del;
                    k.value = del ? std::string() : value;
                    k.later.clear();
                    k.later_delete = false;
                    committed_version = store->current_version();
                }
            }
            if (flash.write_budget() == 0) ++cuts;
        }
    }
    assert(cuts > 150);
    std::cout << "  " << cuts << " crashes recovered" << std::endl;
    std::cout << "[PASS] test_repeated_crashes_keep_committed_writes" << std::endl;
}

// A journal file left on the FAT volume moves onto the raw partition: the copy
// recovers to the same objects and revision, a copy cut short is made again,
// and a newer log on the partition is never replaced.
static void test_journal_moves_to_partition() {
    std::cout << "[RUN] test_journal_moves_to_partition" << std::endl;
    const size_t sectors = 40;
    RamFlashRegion file(sectors * 4096, 4096, false);
    RamFlashRegion partition(sectors * 4096);
    std::map<std::string, std::string> expect;
    uint64_t version = 0;
    {
        // A log that went around the file several times: reclaimed sectors
        // and stale ones from earlier passes are still in it
        auto store = create_radix_store(log_options(file));
        assert(store->recover().ok());
        std::mt19937 rng(5);
        for (int round = 0; round < 1500; ++round) {
            const std::string key = "/registry/configmaps/default/m" + std::to_string(rng() % 10);
            const std::string value = std::to_string(round) + std::string(100 + rng() % 600, 'm');
            assert(store->put(key, pod_json("m", value), true).ok());
            expect[key] = value;
            assert(store->flush(false).ok());
        }
        version = store->current_version();
    }
    auto check = [&](FlashRegion& region) {
        auto store = create_radix_store(log_options(region));
        assert(store->recover().ok());
        std::vector<std::string> all;
        store->list("/registry/configmaps/", all);
        assert(all.size() == expect.size());
        for (const auto& kv : expect) {
            std::string json;
            assert(store->get(kv.first, json).ok());
            assert(spec_x(json) == kv.second);
        }
        assert(store->current_version() >= version);
    };
    // A crash cuts the first copy short; the next boot copies again
    bool copied = false;
    partition.set_write_budget(30000);
    FlashLog::copy_log(file, partition, copied);
    partition.set_write_budget(-1);
    assert(FlashLog::copy_log(file, partition, copied) && copied);
    check(partition);
    // Copying again changes nothing
    const std::vector<uint8_t> image = partition.bytes();
    assert(FlashLog::copy_log(file, partition, copied) && copied);
    assert(partition.bytes() == image);
    // Once the partition has moved on, the file is older and stays out
    {
        auto store = create_radix_store(log_options(partition));
        assert(store->recover().ok());
        assert(store->put("/registry/configmaps/default/after", pod_json("after", "moved"), false).ok());
        assert(store->commit().ok());
        expect["/registry/configmaps/default/after"] = "moved";
    }
    assert(FlashLog::copy_log(file, partition, copied) && !copied);
    check(partition);
    // Nothing to move from an empty file; regions of another size are refused
    RamFlashRegion empty(sectors * 4096, 4096, false);
    assert(FlashLog::copy_log(empty, partition, copied) && !copied);
    RamFlashRegion smaller((sectors - 8) * 4096);
    assert(!FlashLog::copy_log(file, smaller, copied));
    check(partition);
    std::cout << "[PASS] test_journal_moves_to_partition" << std::endl;
}

// A journal that cannot be read at boot is not taken for an empty one: the
// store reports it, writes nothing over it and the API refuses changes it
// cannot persist; once the flash reads again every object is back.
static void test_unreadable_journal_is_left_alone() {
    std::cout << "[RUN] test_unreadable_journal_is_left_alone" << std::endl;
    RamFlashRegion flash(32 * 4096);
    {
        auto store = create_radix_store(log_options(flash));
        assert(store->recover().ok());
        for (int i = 0; i < 3; ++i) {
            assert(store->put("/registry/configmaps/default/k" + std::to_string(i), pod_json("k", std::to_string(i)), false).ok());
        }
        assert(store->flush(true).ok());
    }
    const std::vector<uint8_t> image = flash.bytes();
    flash.set_read_error(true);
    {
        StoreOptions o = log_options(flash);
        o.flush_delay_ms = 60000;
        auto store = create_radix_store(o);
        assert(!store->recover().ok());
        assert(store->journal_state() == JournalState::Unrecovered);
        assert(!store->put("/registry/configmaps/default/new", pod_json("new", "x"), false).ok());
        assert(!store->commit().ok());
        assert(!store->flush(true).ok());
        api::RouteHandler h(*store);
        assert(call(h, api::HttpMethod::Get, "/livez").status_code == 200);
        assert(call(h, api::HttpMethod::Get, "/readyz/storage").status_code == 503);
        assert(call(h, api::HttpMethod::Get, "/api/v1/pods").status_code == 503);
        assert(call(h, api::HttpMethod::Post, "/api/v1/namespaces/default/configmaps", config_map("refused", "1")).status_code == 503);
        std::string missing;
        assert(!store->get("/registry/configmaps/default/refused", missing).ok());
    }
    assert(flash.bytes() == image);
    flash.set_read_error(false);
    auto store = create_radix_store(log_options(flash));
    assert(store->recover().ok());
    std::vector<std::string> all;
    store->list("/registry/configmaps/", all);
    assert(all.size() == 3);
    std::cout << "[PASS] test_unreadable_journal_is_left_alone" << std::endl;
}

// The API server answers a create, an update or a delete only once it is in
// the journal: a crash right after the answer (no flush ever ran) keeps it.
static void test_api_writes_are_durable_before_the_answer() {
    std::cout << "[RUN] test_api_writes_are_durable_before_the_answer" << std::endl;
    RamFlashRegion flash(64 * 4096);
    StoreOptions o = log_options(flash);
    o.flush_delay_ms = 60000;   // the periodic flush never comes
    const std::string cms = "/api/v1/namespaces/default/configmaps";
    {
        auto store = create_radix_store(o);
        assert(store->recover().ok());
        api::RouteHandler h(*store);
        assert(call(h, api::HttpMethod::Post, cms, config_map("settings", "one")).status_code == 201);
        assert(call(h, api::HttpMethod::Post, cms, config_map("gone", "x")).status_code == 201);
        assert(call(h, api::HttpMethod::Put, cms + "/settings", config_map("settings", "two")).status_code == 200);
        assert(call(h, api::HttpMethod::Delete, cms + "/gone").status_code == 200);
        assert(call(h, api::HttpMethod::Post, cms + "?dryRun=All", config_map("dry", "x")).status_code == 201);
        PersistenceStats ps;
        store->persistence_stats(ps);
        assert(ps.pending_keys == 0);
        // The process dies here
    }
    auto store = create_radix_store(o);
    assert(store->recover().ok());
    std::string json;
    assert(store->get("/registry/configmaps/default/settings", json).ok());
    assert(json.find("\"two\"") != std::string::npos);
    assert(store->get("/registry/configmaps/default/gone", json).code == StatusCode::NotFound);
    assert(store->get("/registry/configmaps/default/dry", json).code == StatusCode::NotFound);
    assert(store->get("/registry/namespaces/default", json).ok());
    std::cout << "[PASS] test_api_writes_are_durable_before_the_answer" << std::endl;
}

// Writers that commit at the same time share a journal write: the batch that
// runs while they arrive takes all their changes with one sync.
static void test_commit_groups_concurrent_writers() {
    std::cout << "[RUN] test_commit_groups_concurrent_writers" << std::endl;
    RamFlashRegion flash(64 * 4096);
    StoreOptions o = log_options(flash);
    o.flush_delay_ms = 60000;
    const int writers = 8;
    std::atomic<int> changed{0};
    std::atomic<int> batches{0};
    o.io_call = [&](const std::function<void()>& fn) {
        // Slow flash: the batch starts once every writer has made its change
        ++batches;
        for (int i = 0; i < 5000 && changed.load() < writers; ++i) std::this_thread::sleep_for(std::chrono::milliseconds(1));
        fn();
    };
    auto store = create_radix_store(o);
    assert(store->recover().ok());
    const uint64_t syncs = flash.sync_count();
    std::atomic<int> committed{0};
    std::vector<std::thread> threads;
    for (int i = 0; i < writers; ++i) {
        threads.emplace_back([&, i]() {
            const std::string key = "/registry/configmaps/default/w" + std::to_string(i);
            const bool put = store->put(key, pod_json("w", std::to_string(i)), false).ok();
            ++changed;
            if (put && store->commit().ok()) ++committed;
        });
    }
    for (auto& t : threads) t.join();
    assert(committed == writers);
    assert(batches == 1);
    assert(flash.sync_count() - syncs == 1);
    auto again = create_radix_store(log_options(flash));
    assert(again->recover().ok());
    std::vector<std::string> all;
    again->list("/registry/configmaps/default/", all);
    assert(all.size() == static_cast<size_t>(writers));
    std::cout << "[PASS] test_commit_groups_concurrent_writers" << std::endl;
}

// Updating derived quota usage costs no additional immediate flash writes.
static void test_commit_defers_only_quota_usage() {
    RamFlashRegion flash(64 * 4096);
    StoreOptions options = log_options(flash);
    options.deferred_flush_delay_ms = 60000;
    auto store = create_radix_store(options);
    assert(store->recover().ok());
    const std::string key = "/registry/resourcequotas/lab/capacity";
    auto update = [&](int hard, int used, const std::string& extra = "") {
        const std::string quota = R"({"metadata":{"name":"capacity","namespace":"lab","uid":"q")" + extra +
            R"(},"spec":{"hard":{"pods":")" + std::to_string(hard) + R"("}},"status":{"used":{"pods":")" +
            std::to_string(used) + R"("}}})";
        assert(store->put(key, quota, true).ok());
        assert(store->commit().ok());
    };
    update(10, 0);
    PersistenceStats initial, after;
    assert(store->persistence_stats(initial));
    for (int i = 1; i <= 10; ++i) update(10, i);
    assert(store->persistence_stats(after));
    assert(after.records_written == initial.records_written && after.pending_keys == 1);
    update(15, 10);
    assert(store->persistence_stats(after));
    assert(after.records_written == initial.records_written + 1 && after.pending_keys == 0);
    update(15, 11);
    update(15, 11, R"(,"finalizers":["lab.example.com/save"])");
    assert(store->persistence_stats(after));
    assert(after.records_written == initial.records_written + 2 && after.pending_keys == 0);
    store = create_radix_store(options);
    assert(store->recover().ok());
    std::string recovered;
    assert(store->get(key, recovered).ok() && recovered.find(R"("pods":"15")") != std::string::npos);
    assert(recovered.find("lab.example.com/save") != std::string::npos);
}

// Readiness can flap frequently during network loss. A revision change,
// even one that reuses an existing template, must still survive a reboot.
static void test_commit_defers_only_replica_counts() {
    // Top-level status can precede metadata. Similar names, escaped
    // quotes, braces and status fields inside the template are durable.
    const std::string key = "/registry/replicasets/lab/reader-abc";
    auto fingerprint = [&](const char* version, int ready, const char* nested) {
        auto rs = R"({"status":{"readyReplicas":)" + std::to_string(ready) +
            R"(,"message":"} \"metadata\" ]"},"spec":{"template":{"metadata":{"labels":{"status":")" + nested +
            R"("}}}},"metadata":{"name":"reader-abc","resourceVersion":")" + version + R"("}})";
        return durable_fingerprint(key, rs);
    };
    assert(fingerprint("9", 0, "yes") == fingerprint("10", 1, "yes"));
    assert(fingerprint("9", 0, "yes") != fingerprint("10", 1, "no"));
    RamFlashRegion flash(64 * 4096);
    auto options = log_options(flash);
    options.deferred_flush_delay_ms = 60000;
    auto store = create_radix_store(options);
    assert(store->recover().ok());
    auto update = [&](int revision, int desired, int ready) {
        auto rs = R"({"metadata":{"name":"reader-abc","annotations":{"deployment.kubernetes.io/revision":")" +
            std::to_string(revision) + R"("}},"spec":{"replicas":)" + std::to_string(desired) +
            R"(,"template":{"metadata":{"labels":{"status":"ignored"}}}},"status":{"readyReplicas":)" +
            std::to_string(ready) + "}}";
        assert(store->put(key, rs, true).ok());
    };
    update(1, 1, 0);
    update(1, 1, 1);
    assert(store->commit().ok());
    PersistenceStats stats;
    assert(store->persistence_stats(stats) && stats.live_keys == 1 && stats.pending_keys == 0);
    const auto baseline = stats.records_written;
    for (int i = 0; i < 10; ++i) {
        update(1, 1, i % 2);
        assert(store->commit().ok());
    }
    assert(store->persistence_stats(stats) && stats.records_written == baseline && stats.pending_keys == 1);
    update(1, 0, 0);
    assert(store->commit().ok());
    assert(store->persistence_stats(stats) && stats.records_written == baseline + 1 && stats.pending_keys == 0);
    update(3, 0, 0);
    assert(store->commit().ok());
    assert(store->persistence_stats(stats) && stats.records_written == baseline + 2);
    store = create_radix_store(options);
    assert(store->recover().ok());
    std::string old;
    assert(store->get(key, old).ok() && old.find(R"("deployment.kubernetes.io/revision":"3")") != std::string::npos);
    assert(old.find(R"("replicas":0)") != std::string::npos);
}

// A change that only moves heartbeat fields can wait for the deferred interval.
static void test_commit_leaves_heartbeats_deferred() {
    std::cout << "[RUN] test_commit_leaves_heartbeats_deferred" << std::endl;
    RamFlashRegion flash(64 * 4096);
    StoreOptions o = log_options(flash);
    o.flush_delay_ms = 60000;
    auto store = create_radix_store(o);
    assert(store->recover().ok());
    const std::string key = "/registry/nodes/board-1";
    assert(store->put(key, node_json("board-1", "True", 100), false).ok());
    assert(store->commit().ok());
    PersistenceStats ps;
    store->persistence_stats(ps);
    const uint64_t written = ps.records_written;
    const uint64_t syncs = flash.sync_count();
    for (int i = 1; i <= 20; ++i) {
        assert(store->put(key, node_json("board-1", "True", 100 + i), true).ok());
        assert(store->commit().ok());
    }
    store->persistence_stats(ps);
    assert(ps.records_written == written);
    assert(flash.sync_count() == syncs);
    assert(ps.pending_keys == 1);
    assert(store->put(key, node_json("board-1", "Unknown", 130), true).ok());
    assert(store->commit().ok());
    store->persistence_stats(ps);
    assert(ps.records_written > written);
    assert(ps.pending_keys == 0);
    std::cout << "[PASS] test_commit_leaves_heartbeats_deferred" << std::endl;
}

// A write that asks not to be persisted (a controller's status update) leaves
// its key in the journal: the flush pending for the key writes the latest
// value, not a delete, and a key not yet flushed still reaches the journal.
static void test_unpersisted_write_keeps_key_in_journal() {
    std::cout << "[RUN] test_unpersisted_write_keeps_key_in_journal" << std::endl;
    RamFlashRegion flash(64 * 4096);
    StoreOptions o = log_options(flash);
    o.flush_delay_ms = 60000;
    const std::string fresh = "/registry/ingresses/default/fresh";
    const std::string known = "/registry/ingresses/default/known";
    {
        auto store = create_radix_store(o);
        assert(store->recover().ok());
        // Already in the journal, then changed: a flush is pending
        assert(store->put(known, pod_json("known", "v1"), false).ok());
        assert(store->flush(true).ok());
        uint64_t v = 0;
        assert(store->put_extended(known, pod_json("known", "v2"), true, true, 0, &v).ok());
        assert(store->put_extended(known, pod_json("known", "v2-status"), true, false, v).ok());
        // Created, then its status written before any flush
        assert(store->put_extended(fresh, pod_json("fresh", "v1"), false, true, 0, &v).ok());
        assert(store->put_extended(fresh, pod_json("fresh", "v1-status"), true, false, v).ok());
        assert(store->flush(true).ok());
    }
    auto store = create_radix_store(o);
    assert(store->recover().ok());
    std::string json;
    assert(store->get(known, json).ok());
    assert(spec_x(json) == "v2-status");
    assert(store->get(fresh, json).ok());
    assert(spec_x(json) == "v1-status");
    std::cout << "[PASS] test_unpersisted_write_keeps_key_in_journal" << std::endl;
}

// Keys under /blobs/ (PersistClass::FlashOnly) leave RAM once the journal
// holds them: reads come back from flash, survive a restart and reclamation,
// and count against the journal's capacity like any object.
static void test_blob_ownership_and_retry() {
    RamFlashRegion flash(32 * 4096);
    const std::string key = "/blobs/transfer/0";
    std::string expected(8192, '\0');
    for (size_t i = 0; i < expected.size(); ++i) expected[i] = static_cast<char>(i);
    {
        auto opts = log_options(flash);
        opts.flush_delay_ms = 3600000;
        auto store = create_radix_store(opts);
        assert(store->recover().ok());
        auto piece = std::make_shared<const std::string>(expected);
        std::weak_ptr<const std::string> life = piece;
        assert(store->create_blob("/registry/pods/default/not-a-blob", piece).code == StatusCode::InvalidArgument);
        assert(store->create_blob(key, {}).code == StatusCode::InvalidArgument);

        // Refusal and reclamation must leave the original piece usable.
        for (int i = 0; i < 32; ++i) {
            auto s = store->put_extended("/blobs/occupied/" + std::to_string(i), expected, false, true);
            if (s.code == StatusCode::StorageFull) break;
            assert(s.ok());
        }
        assert(store->create_blob(key, piece).code == StatusCode::StorageFull);
        assert(*piece == expected);
        assert(store->remove("/blobs/occupied/0").ok());
        assert(store->remove("/blobs/occupied/1").ok());
        {
            LargestBlock fragmented(4096);
            assert(store->create_blob(key, piece).ok());
        }
        assert(store->create_blob(key, piece).code == StatusCode::AlreadyExists);
        uint64_t version = 0;
        bool shared = false;
        assert(store->visit_snapshot(key, [&](const std::string& found, const StoredValue& data) {
            shared = found == key && data == piece;
            return false;
        }, version).ok());
        assert(shared);
        piece.reset();
        assert(!life.expired());
        assert(store->commit().ok());
        assert(life.expired());
    }
    auto recovered = create_radix_store(log_options(flash));
    assert(recovered->recover().ok());
    std::string bytes;
    assert(recovered->get(key, bytes).ok() && bytes == expected);
}

static void test_flash_only_values_leave_ram() {
    std::cout << "[RUN] test_flash_only_values_leave_ram" << std::endl;
    RamFlashRegion flash(64 * 4096);
    std::string blob(8192, '\0');
    for (size_t i = 0; i < blob.size(); ++i) blob[i] = static_cast<char>(i * 31 + 7);
    // Stored as given: a value with a metadata object gets no resourceVersion
    const std::string text = std::string("{\"metadata\":{\"name\":\"opaque\"}}") + blob.substr(0, 100);
    size_t live_before = 0;
    {
        StoreOptions o = log_options(flash);
        o.flush_delay_ms = 3600 * 1000;   // nothing reaches flash before commit()
        auto store = create_radix_store(o);
        assert(store->recover().ok());
        assert(persist_class("/blobs/abc/0") == PersistClass::FlashOnly);
        assert(store->put_extended("/blobs/abc/0", blob, false, true).ok());
        assert(store->put_extended("/blobs/abc/1", text, false, true).ok());
        assert(store->put("/registry/pods/default/web", pod_json("web", "v1"), false).ok());
        std::string got;
        // Before the journal has it, the value is read from RAM
        flash.set_read_error(true);
        assert(store->get("/blobs/abc/0", got).ok() && got == blob);
        flash.set_read_error(false);
        assert(store->commit().ok());
        // Then from flash: a read error shows it, and other keys stay in RAM
        flash.set_read_error(true);
        assert(store->get("/blobs/abc/0", got).code == StatusCode::InternalError);
        assert(store->get("/registry/pods/default/web", got).ok());
        flash.set_read_error(false);
        assert(store->get("/blobs/abc/0", got).ok() && got == blob);
        assert(store->get("/blobs/abc/1", got).ok() && got == text);
        std::vector<std::string> values, keys;
        store->list_extended("/blobs/", values, &keys);
        assert(keys.size() == 2 && values[0].empty() && values[1].empty());
        PersistenceStats ps;
        assert(store->persistence_stats(ps));
        live_before = ps.live_bytes;
        // A removed value leaves the journal; one written again is in RAM until committed
        assert(store->remove("/blobs/abc/1").ok());
        assert(store->put_extended("/blobs/abc/0", blob + "x", true, true).ok());
        flash.set_read_error(true);
        assert(store->get("/blobs/abc/0", got).ok() && got == blob + "x");
        flash.set_read_error(false);
        assert(store->commit().ok());
        assert(store->get("/blobs/abc/1", got).code == StatusCode::NotFound);
    }
    {
        // Recovered from flash without reading the values into RAM
        auto store = create_radix_store(log_options(flash));
        assert(store->recover().ok());
        std::string got;
        assert(store->get("/blobs/abc/0", got).ok() && got == blob + "x");
        assert(store->get("/blobs/abc/1", got).code == StatusCode::NotFound);
        flash.set_read_error(true);
        assert(store->get("/blobs/abc/0", got).code == StatusCode::InternalError);
        flash.set_read_error(false);
        // Reclamation moves the records; they stay readable
        for (int i = 0; i < 400; ++i) {
            assert(store->put("/registry/configmaps/default/churn", pod_json("churn", std::string(900, 'c') + std::to_string(i)), true).ok());
            assert(store->flush(false).ok());
        }
        PersistenceStats ps;
        assert(store->persistence_stats(ps));
        assert(ps.records_moved > 0 && ps.live_bytes < live_before + 4096);
        assert(store->get("/blobs/abc/0", got).ok() && got == blob + "x");
        // Removing it frees its journal bytes
        assert(store->remove("/blobs/abc/0").ok());
        assert(store->flush(true).ok());
        PersistenceStats after;
        assert(store->persistence_stats(after));
        assert(after.live_bytes + 8192 < ps.live_bytes);
    }
    // Without a journal the value stays in RAM
    {
        StoreOptions o;
        o.enable_flash_persistence = false;
        auto store = create_radix_store(o);
        assert(store->put_extended("/blobs/x/0", blob, false, true).ok());
        assert(store->commit().ok());
        std::string got;
        assert(store->get("/blobs/x/0", got).ok() && got == blob);
    }
    std::cout << "[PASS] test_flash_only_values_leave_ram" << std::endl;
}

// A write or delete that runs out of memory leaves the store as it was: no
// change without its flush and its watch event
static void test_out_of_memory_writes_change_nothing() {
    std::cout << "[RUN] test_out_of_memory_writes_change_nothing" << std::endl;
    RamFlashRegion flash(64 * 4096);
    auto store = create_radix_store(log_options(flash));
    assert(store->recover().ok());
    std::vector<std::string> seen;
    store->watch("/registry/", [&](const WatchEvent& ev) { seen.push_back(ev.key); });
    // Collecting 81 subscriptions takes more than one 512-byte block on
    // both 32- and 64-bit builds. Callbacks themselves are no longer copied.
    for (int i = 0; i < 80; ++i) store->watch("/registry/", [](const WatchEvent&) {});
    assert(store->put("/registry/pods/default/a", pod_json("a", "1"), false).ok());
    const uint64_t v0 = store->current_version();
    {
        LargestBlock heap(512);
        bool threw = false;
        try { store->put("/registry/pods/default/b", pod_json("b", "1"), false); } catch (const std::bad_alloc&) { threw = true; }
        assert(threw);
        threw = false;
        try { store->remove("/registry/pods/default/a"); } catch (const std::bad_alloc&) { threw = true; }
        assert(threw);
    }
    std::string got;
    assert(store->get("/registry/pods/default/b", got).code == StatusCode::NotFound);
    assert(store->get("/registry/pods/default/a", got).ok());
    assert(store->current_version() == v0);
    assert(seen.size() == 1);
    // The journal holds what the store holds
    assert(store->flush(true).ok());
    auto again = create_radix_store(log_options(flash));
    assert(again->recover().ok());
    assert(again->get("/registry/pods/default/a", got).ok());
    assert(again->get("/registry/pods/default/b", got).code == StatusCode::NotFound);
    std::cout << "[PASS] test_out_of_memory_writes_change_nothing" << std::endl;
}

// Journal writes and reclamation take no block the size of a value: with no
// free block above 2 KiB, values of 18 KB are written, and moved when their
// sector is reclaimed
static void test_writes_on_a_fragmented_heap() {
    std::cout << "[RUN] test_writes_on_a_fragmented_heap" << std::endl;
    RamFlashRegion flash(40 * 4096);
    StoreOptions o = log_options(flash);
    o.max_value_size_bytes = 24 * 1024;
    std::map<std::string, std::string> expect;
    {
        auto store = create_radix_store(o);
        assert(store->recover().ok());
        for (int round = 0; round < 120; ++round) {
            const std::string big = "/registry/pods/default/big-" + std::to_string(round % 2);
            const std::string small = "/registry/pods/default/small-" + std::to_string(round % 5);
            const std::string big_payload = std::string(18000, static_cast<char>('a' + round % 26)) + std::to_string(round);
            const std::string small_payload = std::string(700, 'q') + std::to_string(round);
            // A big value is rewritten every tenth round only: most reclaimed
            // sectors hold one that is still live
            if (round < 2 || round % 10 == 0) {
                assert(store->put(big, pod_json("big", big_payload), true).ok());
                expect[big] = big_payload;
            }
            assert(store->put(small, pod_json("small", small_payload), true).ok());
            expect[small] = small_payload;
            LargestBlock heap(2048);
            Status s = store->flush(false);
            if (!s.ok()) std::cout << "  round " << round << ": " << s.message << std::endl;
            assert(s.ok());
        }
        PersistenceStats ps;
        store->persistence_stats(ps);
        assert(ps.records_moved > 0);
        assert(ps.write_errors == 0);
        std::cout << "  " << ps.records_written << " records, " << ps.records_moved << " moved, " << ps.sectors_erased
                  << " erases" << std::endl;
    }
    auto store = create_radix_store(o);
    assert(store->recover().ok());
    for (const auto& kv : expect) {
        std::string json;
        assert(store->get(kv.first, json).ok());
        assert(spec_x(json) == kv.second);
    }
    std::cout << "[PASS] test_writes_on_a_fragmented_heap" << std::endl;
}

// A journal whose every sector is in use (the reserve for reclamation used
// up), its oldest sector holding a live 20 KB value that no free sector can
// take: writes still succeed, the oldest records move through RAM, and every
// key keeps its value. With no memory for them, the write is refused as out
// of memory and the journal is left as it was.
static void test_journal_with_no_free_sector() {
    std::cout << "[RUN] test_journal_with_no_free_sector" << std::endl;
    const size_t sectors = 32;
    const std::string tail_payload(20000, 't');
    std::string churn_payload;
    // The log is written in a region twice as large and stops when it spans
    // `sectors` sectors; copied into a region of that size, it fills it
    RamFlashRegion wide(2 * sectors * 4096);
    {
        FlashLog log(wide, 25 * 1024);
        uint64_t max_rev = 0;
        assert(log.recover([](FlashLog::RecordType, const std::string&, std::string&, uint64_t) {}, max_rev));
        uint64_t rev = 1;
        auto put = [&](const std::string& key, const std::string& json) {
            assert(log.append_put(key, json, rev++, value_fingerprint(json)));
        };
        put("/registry/pods/default/tail", pod_json("tail", tail_payload));
        put("/registry/namespaces/default", R"({"kind":"Namespace","metadata":{"name":"default"}})");
        for (int i = 0; log.stats().head_seq < sectors; ++i) {
            churn_payload = std::string(1500, 'c') + std::to_string(i);
            put("/registry/pods/default/churn", pod_json("churn", churn_payload));
        }
        assert(log.stats().tail_seq == 1);
    }
    RamFlashRegion flash(sectors * 4096);
    for (size_t seq = 1; seq <= sectors; ++seq) {
        std::copy(wide.bytes().begin() + seq * 4096, wide.bytes().begin() + (seq + 1) * 4096,
                  flash.bytes().begin() + (seq % sectors) * 4096);
    }
    StoreOptions o = log_options(flash);
    o.max_value_size_bytes = 24 * 1024;
    {
        auto store = create_radix_store(o);
        assert(store->recover().ok());
        PersistenceStats ps;
        store->persistence_stats(ps);
        assert(ps.used_sectors == sectors && ps.sector_count == sectors);
        assert(store->put("/registry/configmaps/default/after", config_map("after", "1"), false).ok());
        // No memory for the oldest records: refused as such, nothing erased
        const std::vector<uint8_t> before = flash.bytes();
        {
            LargestBlock heap(4096);
            Status s = store->flush(false);
            assert(s.code == StatusCode::OutOfMemory);
        }
        assert(flash.bytes() == before);
        store->persistence_stats(ps);
        assert(ps.refused_out_of_memory >= 1 && std::string(ps.last_error) == "out-of-memory");
        assert(ps.pending_keys >= 1);
        // With memory, the write goes through
        assert(store->flush(true).ok());
        store->persistence_stats(ps);
        assert(ps.records_through_ram >= 1);
        assert(ps.used_sectors < sectors);
        // and the journal keeps working
        for (int i = 0; i < 40; ++i) {
            assert(store->put("/registry/configmaps/default/after", config_map("after", std::to_string(i) + std::string(900, 'a')), true).ok());
            assert(store->commit().ok());
        }
        std::cout << "  " << ps.records_through_ram << " record(s) through RAM, " << ps.used_sectors << " of " << sectors
                  << " sectors in use after" << std::endl;
    }
    auto store = create_radix_store(o);
    assert(store->recover().ok());
    std::string json;
    assert(store->get("/registry/pods/default/tail", json).ok() && spec_x(json) == tail_payload);
    assert(store->get("/registry/pods/default/churn", json).ok() && spec_x(json) == churn_payload);
    assert(store->get("/registry/namespaces/default", json).ok());
    assert(store->get("/registry/configmaps/default/after", json).ok());
    assert(json.find(std::string("39") + std::string(900, 'a')) != std::string::npos);
    std::cout << "[PASS] test_journal_with_no_free_sector" << std::endl;
}

// An allocation that fails inside the journal's append is reported as out of
// memory, not as a full journal; the change stays pending and is written once
// memory is back
static void test_journal_out_of_memory_is_reported() {
    std::cout << "[RUN] test_journal_out_of_memory_is_reported" << std::endl;
    RamFlashRegion flash(64 * 4096);
    auto store = create_radix_store(log_options(flash));
    assert(store->recover().ok());
    Status refused = Status::Ok();
    int key = 0;
    for (; key < 64 && refused.ok(); ++key) {
        assert(store->put("/registry/configmaps/default/k" + std::to_string(key), config_map("k", "v"), false).ok());
        // The journal's index grows by 16 entries of 32 bytes at a time: its
        // second growth (1 KiB) is refused
        LargestBlock heap(800);
        refused = store->commit();
    }
    assert(refused.code == StatusCode::OutOfMemory);
    PersistenceStats ps;
    store->persistence_stats(ps);
    assert(ps.refused_out_of_memory == 1 && ps.refused_no_space == 0 && ps.refused_full == 0 && ps.refused_io == 0);
    assert(std::string(ps.last_error) == "out-of-memory");
    assert(ps.pending_keys == 1);
    const std::string last = "/registry/configmaps/default/k" + std::to_string(key - 1);
    {
        RamFlashRegion copy(64 * 4096);
        copy.bytes() = flash.bytes();
        auto other = create_radix_store(log_options(copy));
        std::string json;
        assert(other->recover().ok() && other->get(last, json).code == StatusCode::NotFound);
    }
    assert(store->commit().ok());
    auto again = create_radix_store(log_options(flash));
    std::string json;
    assert(again->recover().ok() && again->get(last, json).ok());
    std::cout << "[PASS] test_journal_out_of_memory_is_reported (refused at key " << key - 1 << ")" << std::endl;
}

// The in-memory flash index sees an append before the device confirms
// durability. A repeated commit must retry the sync even on a dedup hit.
static void test_retry_sync() {
    struct FailingSync : RamFlashRegion {
        using RamFlashRegion::RamFlashRegion;
        bool broken{false};
        std::function<void()> during_sync;
        bool sync() override {
            if (during_sync) during_sync();
            return RamFlashRegion::sync() && !broken;
        }
    } flash(64 * 4096);
    auto store = create_radix_store(log_options(flash));
    assert(store->recover().ok());
    assert(store->journal_state() == JournalState::Ready);
    const std::string key = "/registry/configmaps/default/value";
    assert(store->put(key, config_map("value", "first"), false).ok());
    const auto syncs = flash.sync_count();
    flash.broken = true;
    assert(!store->commit().ok());
    assert(!store->commit().ok());
    assert(store->journal_state() == JournalState::WriteFailed);
    api::Diagnostics diag;
    api::HttpRequest probe;
    probe.method = api::HttpMethod::Get;
    probe.path = "/readyz";
    assert(diag.probe(probe, store->journal_state(), 0).status_code == 503);
    PersistenceStats stats;
    assert(store->persistence_stats(stats));
    assert(stats.pending_keys == 1 && stats.write_errors == 2 && flash.sync_count() == syncs + 2);
    flash.broken = false;
    assert(store->commit().ok() && flash.sync_count() == syncs + 3);
    assert(store->journal_state() == JournalState::Ready);
    assert(store->persistence_stats(stats) && !stats.pending_keys);
    // A writer can change a key in the batch while sync is in flight.
    // Completion of the first batch must leave the second value pending.
    assert(store->put(key, config_map("value", "second"), true).ok());
    flash.during_sync = [&] { assert(store->put(key, config_map("value", "third"), true).ok()); };
    assert(store->commit().ok());
    flash.during_sync = {};
    assert(store->persistence_stats(stats) && stats.pending_keys == 1);
    assert(store->commit().ok());
    {
        auto recovered = create_radix_store(log_options(flash));
        std::string value;
        assert(recovered->recover().ok() && recovered->get(key, value).ok());
        assert(value.find("third") != std::string::npos);
    }
    assert(store->remove(key).ok());
    flash.broken = true;
    assert(!store->commit().ok());
    assert(!store->flush(true).ok());
    flash.broken = false;
    assert(store->flush(true).ok());
    auto again = create_radix_store(log_options(flash));
    std::string value;
    assert(again->recover().ok() && !again->get(key, value).ok());
    std::cout << "[PASS] failed sync blocks acknowledgement until the device succeeds" << std::endl;
}

int main() {
    test_retry_sync();
    test_writes_on_a_fragmented_heap();
    test_journal_with_no_free_sector();
    test_journal_out_of_memory_is_reported();
    test_flash_only_values_leave_ram();
    test_blob_ownership_and_retry();
    test_out_of_memory_writes_change_nothing();
    test_store_survives_restart();
    test_writes_coalesce_and_unchanged_values_skip();
    test_node_heartbeats_are_deferred();
    test_reclamation_rotates_sectors(true);
    test_reclamation_rotates_sectors(false);
    test_large_values_span_sectors();
    test_power_cut_at_every_point(true);
    test_power_cut_at_every_point(false);
    test_full_journal_refuses_creates();
    test_file_region_survives_reopen();
    test_repeated_crashes_keep_committed_writes(true);
    test_repeated_crashes_keep_committed_writes(false);
    test_journal_moves_to_partition();
    test_unreadable_journal_is_left_alone();
    test_api_writes_are_durable_before_the_answer();
    test_commit_groups_concurrent_writers();
    test_commit_leaves_heartbeats_deferred();
    test_commit_defers_only_quota_usage();
    test_commit_defers_only_replica_counts();
    test_unpersisted_write_keeps_key_in_journal();
    std::cout << "All flash journal tests passed" << std::endl;
    return 0;
}
