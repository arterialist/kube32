#include "osal/osal.hpp"
#include <cassert>
#include <thread>
#include <iostream>
#include <atomic>
#include <vector>
#include <cstring>

using namespace kube32::osal;

void test_thread_lifecycle() {
    std::cout << "[RUN] test_thread_lifecycle" << std::endl;
    std::atomic<int> counter{0};

    Thread t;
    bool started = t.start([](void* arg) {
        auto* cnt = static_cast<std::atomic<int>*>(arg);
        (*cnt)++;
    }, &counter);

    assert(started);
    assert(t.is_joinable());
    bool joined = t.join();
    assert(joined);
    assert(!t.is_joinable());
    assert(counter.load() == 1);
    std::cout << "[PASS] test_thread_lifecycle" << std::endl;
}

void test_thread_handoff() {
    struct Batch {
        std::atomic<int> finished{0};
        std::atomic<int> named{0};
    } batch;
    auto run = [](void* arg) {
        auto& b = *static_cast<Batch*>(arg);
        if (std::strcmp(Thread::get_current_name(), "pod-restart") == 0) ++b.named;
        ++b.finished;
    };
    Thread::Config cfg;
    cfg.name = "pod-restart";
    int expected = 0;
    for (int i = 0; i < 48; ++i) {
        {
            Thread task;
            assert(task.start(run, &batch, cfg));
            ++expected;
            if (i % 3 == 0) {
                task.detach();
                assert(!task.is_joinable() && !task.join());
                assert(task.start(run, &batch, cfg));
                ++expected;
            }
            else if (i % 3 == 1) task = Thread{};
            // The owner is allowed to go away before the worker runs.
        }
        assert(Thread::create(run, &batch, cfg));
        ++expected;
        const auto deadline = Thread::get_time_ms() + 2000;
        while (batch.finished.load() < expected && Thread::get_time_ms() < deadline) Thread::yield();
        assert(batch.finished.load() == expected);
    }
    Thread reusable;
    assert(!reusable.start(nullptr, nullptr));
    assert(!Thread::create(nullptr, nullptr));
    for (int i = 0; i < 24; ++i) {
        assert(reusable.start(run, &batch, cfg));
        ++expected;
        assert(!reusable.start(run, &batch, cfg));
        Thread moved(std::move(reusable));
        assert(!reusable.is_joinable() && moved.is_joinable());
        assert(moved.join());
        assert(!moved.join());
        reusable = std::move(moved);
    }
    assert(batch.finished.load() == expected && batch.named.load() == expected);
}

void test_thread_static_utilities() {
    std::cout << "[RUN] test_thread_static_utilities" << std::endl;
    uint64_t t1 = Thread::get_time_ms();
    Thread::sleep_ms(20);
    uint64_t t2 = Thread::get_time_ms();
    assert(t2 >= t1 + 15);

    Thread::yield(); // Ensure yield executes without crashing
    std::cout << "[PASS] test_thread_static_utilities" << std::endl;
}

void test_mutex_basic() {
    std::cout << "[RUN] test_mutex_basic" << std::endl;
    Mutex mtx;
    mtx.lock();
    mtx.unlock();

    bool locked = mtx.try_lock();
    assert(locked);
    mtx.unlock();

    // Test LockGuard
    {
        LockGuard<Mutex> guard(mtx);
    }

    // Test UniqueLock
    {
        UniqueLock<Mutex> ulock(mtx);
        assert(ulock.owns_lock());
        ulock.unlock();
        assert(!ulock.owns_lock());
        ulock.lock();
        assert(ulock.owns_lock());
    }

    std::cout << "[PASS] test_mutex_basic" << std::endl;
}

void test_recursive_mutex() {
    std::cout << "[RUN] test_recursive_mutex" << std::endl;
    RecursiveMutex rmtx;
    rmtx.lock();
    rmtx.lock(); // Nested lock
    rmtx.unlock();
    rmtx.unlock();

    assert(rmtx.try_lock(10));
    assert(rmtx.try_lock(10));
    rmtx.unlock();
    rmtx.unlock();
    std::cout << "[PASS] test_recursive_mutex" << std::endl;
}

void test_condition_variable() {
    std::cout << "[RUN] test_condition_variable" << std::endl;
    Mutex mtx;
    ConditionVariable cv;
    bool ready = false;

    struct CvContext {
        Mutex* m;
        ConditionVariable* cv;
        bool* flag;
    };
    CvContext ctx{&mtx, &cv, &ready};

    Thread t;
    t.start([](void* arg) {
        auto* c = static_cast<CvContext*>(arg);
        Thread::sleep_ms(30);
        {
            LockGuard<Mutex> lk(*c->m);
            *c->flag = true;
        }
        c->cv->notify_one();
    }, &ctx);

    UniqueLock<Mutex> lock(mtx);
    bool notified = cv.wait_for(lock, 200, [&ready] { return ready; });
    assert(notified);
    assert(ready);
    t.join();
    std::cout << "[PASS] test_condition_variable" << std::endl;
}

void test_timer_oneshot_and_periodic() {
    std::cout << "[RUN] test_timer_oneshot_and_periodic" << std::endl;
    std::atomic<int> callbacks{0};

    Timer timer;
    Timer::Config cfg;
    cfg.name = "unit_timer";
    cfg.callback = [](void* arg) {
        auto* c = static_cast<std::atomic<int>*>(arg);
        (*c)++;
    };
    cfg.arg = &callbacks;

    timer.init(cfg);
    // Shared CI runners can delay a timer by tens of milliseconds: wait for
    // the expected count with a deadline instead of a fixed sleep
    auto wait_for_count = [&callbacks](int want, uint32_t limit_ms) {
        for (uint32_t waited = 0; callbacks.load() < want && waited < limit_ms; waited += 5) Thread::sleep_ms(5);
    };

    timer.start(25, false); // 25ms one-shot
    wait_for_count(1, 2000);
    Thread::sleep_ms(100);  // a one-shot timer must not fire again
    timer.stop();
    assert(callbacks.load() == 1);

    // Periodic
    callbacks.store(0);
    timer.start(20, true); // 20ms periodic
    wait_for_count(2, 2000);
    timer.stop();
    assert(callbacks.load() >= 2);
    std::cout << "[PASS] test_timer_oneshot_and_periodic" << std::endl;
}

void test_socket_loopback() {
    std::cout << "[RUN] test_socket_loopback" << std::endl;
    Socket server;
    assert(server.create(SocketType::Tcp));
    assert(server.set_reuse_addr(true));
    assert(server.bind("127.0.0.1", 0));
    assert(server.listen(5));

    // Other cluster tests and the local worker proxy can use port 16443.
    struct Client {
        uint16_t port;
        std::atomic<bool> done{false};
    } state{server.local_port()};
    assert(state.port != 0);

    Thread client_th;
    client_th.start([](void* arg) {
        auto* state = static_cast<Client*>(arg);
        Thread::sleep_ms(20);
        Socket client;
        if (client.create(SocketType::Tcp)) {
            if (client.connect("127.0.0.1", state->port, 2000)) {
                const char msg[] = "PING";
                client.send_all(msg, 4);
                char buf[8] = {0};
                client.recv(buf, 4);
                if (std::memcmp(buf, "PONG", 4) == 0) {
                    state->done = true;
                }
            }
        }
    }, &state);

    std::string client_ip;
    uint16_t client_port = 0;
    Socket accepted = server.accept(&client_ip, &client_port);
    assert(accepted.is_valid());

    char buf[16] = {0};
    ssize_t n = accepted.recv(buf, 4);
    assert(n == 4);
    assert(std::memcmp(buf, "PING", 4) == 0);

    accepted.send_all("PONG", 4);
    client_th.join();
    assert(state.done.load());
    std::cout << "[PASS] test_socket_loopback" << std::endl;
}

void test_system_telemetry() {
    std::cout << "[RUN] test_system_telemetry" << std::endl;
    // Host figures are the machine's: physical and available memory, its core
    // count, and no PSRAM. The CPU clock is not reported on the host.
    size_t total = System::get_total_heap_bytes();
    size_t avail = System::get_free_heap_bytes();
    assert(total > 0);
    assert(avail > 0 && avail <= total);
    assert(System::get_free_psram_bytes() == 0);
    assert(System::get_total_psram_bytes() == 0);
    assert(System::get_cpu_cores() == std::thread::hardware_concurrency());
    assert(System::get_cpu_freq_mhz() == 0);
    uint64_t uptime = System::get_uptime_ms();
    assert(uptime >= 0);

    System::feed_watchdog(); // Must not crash
    std::cout << "[PASS] test_system_telemetry" << std::endl;
}

void test_condition_variable_lost_wakeup_guard() {
    std::cout << "[RUN] test_condition_variable_lost_wakeup_guard" << std::endl;
    Mutex mtx;
    ConditionVariable cv;
    std::atomic<int> completed_consumers{0};
    constexpr int NUM_CONSUMERS = 4;
    constexpr int PULSES = 20;

    std::vector<Thread> consumers(NUM_CONSUMERS);
    std::atomic<bool> start_flag{false};
    int pulse_sequence = 0;

    struct ConsumerCtx {
        Mutex* mtx;
        ConditionVariable* cv;
        int* seq;
        std::atomic<bool>* flag;
        std::atomic<int>* completed;
        int last_seen{0};
    };

    std::vector<ConsumerCtx> ctxs(NUM_CONSUMERS);
    for (int i = 0; i < NUM_CONSUMERS; ++i) {
        ctxs[i] = {&mtx, &cv, &pulse_sequence, &start_flag, &completed_consumers, 0};
        consumers[i].start([](void* arg) {
            auto* c = static_cast<ConsumerCtx*>(arg);
            while (!c->flag->load()) {
                Thread::yield();
            }
            while (c->last_seen < PULSES) {
                UniqueLock<Mutex> lock(*c->mtx);
                c->cv->wait(lock, [&]() { return *c->seq > c->last_seen; });
                c->last_seen = *c->seq;
            }
            c->completed->fetch_add(1);
        }, &ctxs[i]);
    }

    start_flag.store(true);
    for (int p = 1; p <= PULSES; ++p) {
        Thread::sleep_ms(2);
        {
            LockGuard<Mutex> lock(mtx);
            pulse_sequence = p;
        }
        cv.notify_all();
    }

    for (int i = 0; i < NUM_CONSUMERS; ++i) {
        consumers[i].join();
    }
    assert(completed_consumers.load() == NUM_CONSUMERS);
    std::cout << "[PASS] test_condition_variable_lost_wakeup_guard" << std::endl;
}

void test_timer_oneshot_state_reset() {
    std::cout << "[RUN] test_timer_oneshot_state_reset" << std::endl;
    std::atomic<bool> fired{false};

    Timer timer;
    Timer::Config cfg;
    cfg.name = "oneshot_reset_test";
    cfg.callback = [](void* arg) {
        auto* f = static_cast<std::atomic<bool>*>(arg);
        f->store(true);
    };
    cfg.arg = &fired;

    assert(timer.init(cfg));
    assert(timer.start(20, false)); // 20ms one-shot
    assert(timer.is_running());

    // Wait until callback fires (up to 1 s: CI runners can stall a timer thread)
    uint64_t start = Thread::get_time_ms();
    while (!fired.load() && (Thread::get_time_ms() - start < 1000)) {
        Thread::sleep_ms(5);
    }
    assert(fired.load());

    // Allow worker thread / callback to finish state update
    Thread::sleep_ms(10);

    // Verify timer is NO LONGER running without calling stop()
    assert(!timer.is_running());
    std::cout << "[PASS] test_timer_oneshot_state_reset" << std::endl;
}

// Thread CPU time counts running, not waiting: a thread that sleeps uses
// almost none, and one thread never uses more than the wall time it spans
static void spin_cpu_us(uint64_t us) {
    volatile uint64_t x = 0;
    uint64_t start = 0, now = 0;
    Thread::current_cpu_time_us(start);
    do {
        for (int i = 0; i < 1000; ++i) x = x + 1;
        Thread::current_cpu_time_us(now);
    } while (now - start < us);
}

void test_thread_cpu_time() {
    std::cout << "[RUN] test_thread_cpu_time" << std::endl;
    uint64_t c0 = 0, c1 = 0, c2 = 0;
    assert(Thread::current_cpu_time_us(c0));
    Thread::sleep_ms(200);
    assert(Thread::current_cpu_time_us(c1));
    assert(c1 - c0 < 50000);   // asleep: not CPU time
    const uint64_t w0 = Thread::get_time_us();
    spin_cpu_us(100000);
    const uint64_t wall = Thread::get_time_us() - w0;
    assert(Thread::current_cpu_time_us(c2));
    assert(c2 - c1 >= 100000 && c2 - c1 <= wall + 2000);

    // Another thread's CPU time, read while it runs
    struct Shared { std::atomic<int> phase{0}; } sh;
    Thread t;
    assert(t.start([](void* arg) {
        auto* s = static_cast<Shared*>(arg);
        spin_cpu_us(150000);
        s->phase.store(1);
        while (s->phase.load() != 2) Thread::sleep_ms(5);
    }, &sh));
    while (sh.phase.load() != 1) Thread::sleep_ms(5);
    uint64_t busy = 0;
    assert(t.cpu_time_us(busy));
    assert(busy >= 150000 && busy < 250000);
    Thread::sleep_ms(100);   // it sleeps now: its CPU time stays
    uint64_t later = 0;
    assert(t.cpu_time_us(later));
    assert(later - busy < 50000);
    sh.phase.store(2);
    assert(t.join());
    assert(!t.cpu_time_us(busy));   // joined: nothing to read
    std::cout << "[PASS] test_thread_cpu_time" << std::endl;
}

int main() {
    std::cout << "=== Running Kube32 OSAL Tests ===" << std::endl;
    test_thread_lifecycle();
    test_thread_handoff();
    test_thread_static_utilities();
    test_thread_cpu_time();
    test_mutex_basic();
    test_recursive_mutex();
    test_condition_variable();
    test_condition_variable_lost_wakeup_guard();
    test_timer_oneshot_and_periodic();
    test_timer_oneshot_state_reset();
    test_socket_loopback();
    test_system_telemetry();
    std::cout << "=== All OSAL Tests Passed Successfully ===" << std::endl;
    return 0;
}
