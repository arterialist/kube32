// Exercise the API mirror with a removable storage root and a slow writer.
#include "runtime/pod_log.hpp"
#include "osal/thread.hpp"

#include <cassert>
#include <chrono>
#include <condition_variable>
#include <cstdlib>
#include <filesystem>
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
} // namespace

int main() {
    char path[] = "/tmp/kube32-logdisk-XXXXXX";
    const std::string root = mkdtemp(path);
    auto& store = PodLogStore::apiserver();
    test_reader_during_reconfiguration(store, root);
    test_quiet_pods(store, root);
    test_buffered_switch(store, root);
    store.enable_persistence(pod_log_storage_root);
    std::filesystem::remove_all(root);
    std::cout << "Pod log persistence passed\n";
}
