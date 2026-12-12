// Exercise the API mirror with a removable storage root and a slow writer.
#include "runtime/pod_log.hpp"
#include "osal/thread.hpp"

#include <cassert>
#include <chrono>
#include <condition_variable>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <mutex>
#include <thread>
#include <unistd.h>

using namespace kube32::runtime;

namespace {
struct Gate {
    std::mutex mutex;
    std::condition_variable changed;
    bool entered{false};
    bool open{false};

    void pause() {
        std::unique_lock lock(mutex);
        entered = true;
        changed.notify_all();
        assert(changed.wait_for(lock, std::chrono::seconds(8), [&] { return open; }));
    }
    void wait() {
        std::unique_lock lock(mutex);
        assert(changed.wait_for(lock, std::chrono::seconds(5), [&] { return entered; }));
    }
    void resume() {
        std::lock_guard lock(mutex);
        open = true;
        changed.notify_all();
    }
};

void line(PodLogStore& store, std::string key, uint64_t seq, std::string text, uint32_t restart = 0, std::string uid = "a") {
    PodLogRecord r;
    r.seq = seq;
    r.uptime_ms = 10 * seq;
    r.text = std::move(text);
    assert(store.accept_shipped(key, 1, r, restart, uid, "sensor"));
}

void test_reader_during_reconfiguration(PodLogStore& store, const std::string& root) {
    Gate gate;
    const auto main = std::this_thread::get_id();
    store.enable_persistence([root, main, &gate] {
        if (std::this_thread::get_id() != main && std::string(kube32::osal::Thread::get_current_name()) != "k32_logdisk")
            gate.pause();
        return root;
    });
    line(store, "default/p", 1, "sample on card A");
    store.flush_persisted();
    std::vector<PodLogRecord> out;
    std::thread reader([&] {
        assert(store.read_persisted("default/p", "sensor", false, 1, out));
    });
    gate.wait();
    store.enable_persistence([] { return std::string(); });
    gate.resume();
    reader.join();
    assert(out.size() == 1 && out[0].text == "sample on card A");
    store.clear();
}

void test_quiet_pods(PodLogStore& store, const std::string& root) {
    store.enable_persistence([root] { return root; });
    store.set_max_pods(2);
    for (int i = 0; i < 6; ++i) line(store, "default/quiet-" + std::to_string(i), 1, "last sample");
    store.flush_persisted();
    for (int i = 0; i < 6; ++i) {
        std::vector<PodLogRecord> out;
        assert(store.read_persisted("default/quiet-" + std::to_string(i), "sensor", false, 1, out));
        assert(out.size() == 1 && out[0].text == "last sample");
    }
    store.clear();
    store.set_max_pods(8);
}

void test_buffered_switch(PodLogStore& store, const std::string& root) {
    const std::string other = root + "/second";
    std::filesystem::create_directory(other);
    store.enable_persistence([root] { return root; });
    line(store, "default/move", 1, "before");
    store.enable_persistence([other] { return other; });
    line(store, "default/move", 2, "after");
    std::vector<PodLogRecord> out;
    assert(store.read_persisted("default/move", "sensor", false, 0, out));
    assert(out.size() == 1 && out[0].text == "after");
    store.enable_persistence([root] { return root; });
    out.clear();
    assert(store.read_persisted("default/move", "sensor", false, 0, out));
    assert(out.size() == 1 && out[0].text == "before");
    store.clear();
}

void test_stalled_writer(PodLogStore& store, const std::string& root) {
    Gate gate;
    store.enable_persistence([root, &gate] {
        if (std::string(kube32::osal::Thread::get_current_name()) == "k32_logdisk") gate.pause();
        return root;
    });
    std::string block(4096, 'x');
    const std::string key = "default/backlog";
    line(store, key, 1, block);
    gate.wait();
    for (unsigned seq = 2; seq <= 256; ++seq)
        line(store, key, seq, block + std::to_string(seq));
    auto stats = store.persistence_stats();
    assert(stats.running && stats.queued_bytes <= 32 * 1024 && stats.queued_operations <= 24);
    assert(stats.dropped_bytes > 900 * 1024 && !stats.errors);
    std::vector<PodLogRecord> out;
    assert(store.tail(key, 1, out) && out.size() == 1 && out[0].text.find("256") != std::string::npos);
    line(store, key, 257, "restarted", 1);
    gate.resume();
    store.flush_persisted();
    out.clear();
    assert(store.read_persisted(key, "sensor", true, 1, out));
    assert(out.size() == 1 && out[0].text == block + "256");
    out.clear();
    assert(store.read_persisted(key, "sensor", false, 1, out));
    assert(out.size() == 1 && out[0].text == "restarted");
    stats = store.persistence_stats();
    assert(!stats.queued_bytes && !stats.queued_operations && !stats.errors);
    // Stop the worker before the callback's gate goes out of scope.
    store.enable_persistence([] { return std::string(); });
    store.clear();
}

void test_no_card(PodLogStore& store) {
    store.enable_persistence([] { return std::string(); });
    line(store, "default/offline", 1, "boot");
    line(store, "default/offline", 2, "restart", 1);
    line(store, "default/offline", 3, "replacement", 0, "b");
    store.remove_persisted("default/offline");
    std::vector<PodLogRecord> out;
    assert(!store.read_persisted("default/offline", "sensor", false, 0, out));
    const auto stats = store.persistence_stats();
    assert(!stats.running && !stats.queued_bytes && !stats.errors && !stats.dropped_bytes);
    store.clear();
}

void test_disk_errors_and_tails(PodLogStore& store, const std::string& root) {
    std::ofstream(root + "/bad") << "not a directory";
    store.enable_persistence([root] { return root + "/bad"; });
    line(store, "default/bad", 1, "lost batch");
    store.flush_persisted();
    const auto failed = store.persistence_stats();
    assert(failed.errors == 1 && failed.dropped_bytes >= 10);
    store.clear();

    store.enable_persistence([root] { return root; });
    const std::string key = "default/backwards";
    for (int n = 1; n <= 10; ++n) line(store, key, n, std::string(610, 'a') + std::to_string(n));
    store.flush_persisted();
    std::vector<PodLogRecord> out;
    for (size_t count : {0, 1, 3, 9, 10, 11, 100}) {
        out.clear();
        assert(store.read_persisted(key, "sensor", false, count, out));
        assert(out.size() == (count && count < 10 ? count : 10));
        assert(out.front().uptime_ms == 10 * (11 - out.size()));
        assert(out.back().text == std::string(610, 'a') + "10");
    }
    std::ofstream(root + "/kube32/logs/default_backwards/sensor.log", std::ios::app)
        << "\n+NaNs corrupt\n+99999999999999999999999.999s overflow\n+1.234s line without newline";
    out.clear();
    assert(store.read_persisted(key, "sensor", false, 3, out) && out.size() == 3);
    assert(out[0].text == "+NaNs corrupt" && out[1].text[0] == '+');
    assert(out[2].uptime_ms == 1234 && out[2].text == "line without newline");
    assert(!store.read_persisted(key, "../bad", false, 1, out));
    assert(store.persistence_stats().errors == 1);
    store.clear();
}
} // namespace

int main() {
    char path[] = "/tmp/kube32-logdisk-XXXXXX";
    const std::string root = mkdtemp(path);
    auto& store = PodLogStore::apiserver();
    test_reader_during_reconfiguration(store, root);
    test_quiet_pods(store, root);
    test_buffered_switch(store, root);
    test_stalled_writer(store, root);
    test_no_card(store);
    test_disk_errors_and_tails(store, root);
    store.enable_persistence(pod_log_storage_root);
    std::filesystem::remove_all(root);
    std::cout << "Pod log persistence passed\n";
}
