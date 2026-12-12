#include "osal/thread.hpp"

#include <atomic>
#include <new>

#if defined(ESP_PLATFORM)

#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include <freertos/timers.h>
#include <freertos/idf_additions.h>
#include <esp_heap_caps.h>
#include <sdkconfig.h>
#include <freertos/semphr.h>
#include <esp_timer.h>
#include <esp_task_wdt.h>
#include <cxxabi.h>
#include <esp_rom_sys.h>
#else
#include <pthread.h>
#include <time.h>
#if defined(__APPLE__)
#include <mach/mach.h>
#endif
#include <cstdio>
#include <chrono>
#include <thread>
#include <cstring>
#include <unistd.h>
#include <algorithm>
#endif

namespace kube32::osal {

#if defined(ESP_PLATFORM)
// Workers with a stack reserved at boot also need an internal-RAM TCB.
// eDeleted can mean "queued for idle cleanup", too early to reuse either.
struct TaskSlot {
    StaticTask_t tcb;
    std::atomic<bool> reserved{false};
};
static TaskSlot s_slots[4];
#endif

struct Thread::Impl {
    // One reference for the owner and one for the entry trampoline. The
    // thread can finish before start returns, or outlive its owner entirely.
    std::atomic<unsigned> refs{2};
    EntryFn entry;
    void* arg;

    Impl(EntryFn fn, void* data) : entry(fn), arg(data) {}
    void release() {
        if (refs.fetch_sub(1) == 1) delete this;
    }

    bool launch(const Config& config, bool detached);
#if defined(ESP_PLATFORM)
    std::atomic<TaskHandle_t> handle{nullptr};
    SemaphoreHandle_t join_sem{nullptr};
    TaskSlot* slot{nullptr};
    bool caps_task{false};

    ~Impl() {
        if (join_sem) vSemaphoreDelete(join_sem);
    }

    void finished() {
        if (join_sem) xSemaphoreGive(join_sem);
        release();
    }

    // Reclaim static buffers from a different task. The timer service
    // already exists, so even on a full board a returning PSRAM worker
    // needs no extra task and stack to delete itself.
    static void reap(void* ptr, uint32_t) {
        auto* impl = static_cast<Impl*>(ptr);
        TaskHandle_t task = impl->handle.exchange(nullptr);
#if CONFIG_SPIRAM_ALLOW_STACK_EXTERNAL_MEMORY
        if (impl->caps_task) {
            vTaskDeleteWithCaps(task);
        } else
#endif
        {
            // The callback can preempt the worker as it queues this call.
            vTaskSuspend(task);
            while (eTaskGetState(task) == eRunning) taskYIELD();
            vTaskDelete(task);
            if (impl->slot) impl->slot->reserved.store(false);
        }
        impl->finished();
    }

    static void run(void* ptr) {
        auto* impl = static_cast<Impl*>(ptr);
        impl->handle.store(xTaskGetCurrentTaskHandle());
        // On Xtensa the unwinder stops at the kernel's first frame. The
        // entry and its exception handlers must run at least one frame in.
        // Allocate the exception globals before the first possible OOM.
        (void)__cxxabiv1::__cxa_get_globals();
        impl->entry(impl->arg);
        // Self-deleting tasks leave stacks on the idle queue. A series
        // of immediate restarts can exhaust a C3 before idle gets a turn.
        while (xTimerPendFunctionCall(reap, impl, 0, portMAX_DELAY) != pdPASS) vTaskDelay(1);
        for (;;) vTaskSuspend(nullptr);
    }
#else
    pthread_t handle{};
    char name[32]{};
    static void* run(void* ptr);
#endif
};

Thread::Thread() = default;
Thread::~Thread() { detach(); }

Thread::Thread(Thread&& other) noexcept : impl_(other.impl_) {
    other.impl_ = nullptr;
}

Thread& Thread::operator=(Thread&& other) noexcept {
    if (this != &other) {
        detach();
        impl_ = other.impl_;
        other.impl_ = nullptr;
    }
    return *this;
}

bool Thread::start(EntryFn entry, void* arg, const Config& config) {
    if (impl_ || !entry) return false;
    auto* task = new (std::nothrow) Impl(entry, arg);
    if (!task || !task->launch(config, false)) {
        delete task;
        return false;
    }
    impl_ = task;
    return true;
}

bool Thread::create(EntryFn entry, void* arg, const Config& config) {
    if (!entry) return false;
    auto* task = new (std::nothrow) Impl(entry, arg);
    if (!task || !task->launch(config, true)) {
        delete task;
        return false;
    }
    task->release();
    return true;
}

bool Thread::join() {
    if (!impl_) return false;
#if defined(ESP_PLATFORM)
    if (impl_->handle.load() == xTaskGetCurrentTaskHandle() ||
        xSemaphoreTake(impl_->join_sem, portMAX_DELAY) != pdTRUE) return false;
#else
    if (pthread_join(impl_->handle, nullptr) != 0) return false;
#endif
    impl_->release();
    impl_ = nullptr;
    return true;
}

void Thread::detach() {
    if (!impl_) return;
#if !defined(ESP_PLATFORM)
    pthread_detach(impl_->handle);
#endif
    impl_->release();
    impl_ = nullptr;
}

bool Thread::is_joinable() const { return impl_ != nullptr; }

#if defined(ESP_PLATFORM)

bool Thread::Impl::launch(const Config& config, bool detached) {
    if (!detached) {
        join_sem = xSemaphoreCreateBinary();
        if (!join_sem) return false;
    }
    const BaseType_t core = (config.core_affinity < 0 || config.core_affinity >= portNUM_PROCESSORS)
                              ? tskNO_AFFINITY : config.core_affinity;
    const char* name = config.name ? config.name : "k32_task";
    const auto bytes = static_cast<uint32_t>(config.stack_size);
    if (config.stack_buffer) {
        for (auto& candidate : s_slots) {
            if (candidate.reserved.exchange(true)) continue;
            slot = &candidate;
            if (xTaskCreateStaticPinnedToCore(run, name, bytes, this, config.priority,
                                              static_cast<StackType_t*>(config.stack_buffer), &slot->tcb, core)) return true;
            slot->reserved.store(false);
            return false;
        }
        return false;
    }
#if CONFIG_SPIRAM_ALLOW_STACK_EXTERNAL_MEMORY
    if (config.stack_in_psram && heap_caps_get_free_size(MALLOC_CAP_SPIRAM) > config.stack_size + 4096) {
        // The task can return before creation does. Set its deletion
        // method before publishing the entry to the scheduler.
        caps_task = true;
        if (xTaskCreatePinnedToCoreWithCaps(run, name, bytes, this, config.priority, nullptr, core,
                                            MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT) == pdPASS) return true;
        caps_task = false;
    }
#endif
    return xTaskCreatePinnedToCore(run, name, bytes, this, config.priority, nullptr, core) == pdPASS;
}

// The run-time counter counts esp_timer microseconds (sdkconfig)
#if CONFIG_FREERTOS_GENERATE_RUN_TIME_STATS && CONFIG_FREERTOS_RUN_TIME_STATS_USING_ESP_TIMER && CONFIG_FREERTOS_USE_TRACE_FACILITY
bool Thread::cpu_time_us(uint64_t& out_us) const {
    TaskHandle_t handle = impl_ ? impl_->handle.load() : nullptr;
    if (!handle) return false;
    TaskStatus_t st;
    vTaskGetInfo(handle, &st, pdFALSE, eReady);   // a state other than eInvalid: not looked up
    out_us = static_cast<uint64_t>(st.ulRunTimeCounter);
    return true;
}

bool Thread::current_cpu_time_us(uint64_t& out_us) {
    // The kernel adds the time a task ran to its counter when it switches
    // the task out: a yield counts the slice running now
    taskYIELD();
    TaskStatus_t st;
    vTaskGetInfo(nullptr, &st, pdFALSE, eRunning);
    out_us = static_cast<uint64_t>(st.ulRunTimeCounter);
    return true;
}
#else
bool Thread::cpu_time_us(uint64_t&) const { return false; }
bool Thread::current_cpu_time_us(uint64_t&) { return false; }
#endif

void Thread::sleep_ms(uint32_t ms) {
    vTaskDelay(pdMS_TO_TICKS(ms));
}

void Thread::sleep_us(uint64_t us) {
    esp_rom_delay_us(static_cast<uint32_t>(us));
}

void Thread::yield() {
    taskYIELD();
    if (esp_task_wdt_status(NULL) == ESP_OK) {
        esp_task_wdt_reset();
    }
}

uint64_t Thread::get_time_ms() {
    return static_cast<uint64_t>(esp_timer_get_time() / 1000ULL);
}

uint64_t Thread::get_time_us() {
    return static_cast<uint64_t>(esp_timer_get_time());
}

const char* Thread::get_current_name() {
    return pcTaskGetName(nullptr);
}

int Thread::get_current_core() {
    return xPortGetCoreID();
}

uintptr_t Thread::current_id() {
    return reinterpret_cast<uintptr_t>(xTaskGetCurrentTaskHandle());
}

#else // Host POSIX implementation

#if defined(__has_feature)
#if __has_feature(address_sanitizer) || __has_feature(thread_sanitizer)
#define K32_OSAL_SANITIZED
#endif
#endif

static size_t host_stack_size(size_t requested) {
    // A controller may start a worker from inside a reconcile. On macOS the
    // ASan pthread_create interceptor alone needs about 55 KiB of caller stack.
#if defined(K32_OSAL_SANITIZED) || defined(__SANITIZE_ADDRESS__) || defined(__SANITIZE_THREAD__)
    size_t minimum = 256 * 1024;
#else
    size_t minimum = 64 * 1024;
#endif
#if defined(PTHREAD_STACK_MIN)
    minimum = std::max(minimum, static_cast<size_t>(PTHREAD_STACK_MIN));
#endif
    return std::max(requested, minimum);
}

void* Thread::Impl::run(void* ptr) {
    auto* impl = static_cast<Impl*>(ptr);
    if (impl->name[0]) {
#if defined(__APPLE__)
        pthread_setname_np(impl->name);
#elif defined(__linux__)
        // Linux accepts 15 bytes plus a terminator.
        impl->name[15] = '\0';
        pthread_setname_np(pthread_self(), impl->name);
#endif
    }
    EntryFn fn = impl->entry;
    void* data = impl->arg;
    impl->release();
    fn(data);
    return nullptr;
}

bool Thread::Impl::launch(const Config& config, bool detached) {
    if (config.name) std::strncpy(name, config.name, sizeof(name) - 1);
    pthread_attr_t attr;
    if (pthread_attr_init(&attr) != 0) return false;
    int rc = 0;
    if (config.stack_size > 0) rc = pthread_attr_setstacksize(&attr, host_stack_size(config.stack_size));
    if (!rc && detached) rc = pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
    if (!rc) rc = pthread_create(&handle, &attr, run, this);
    pthread_attr_destroy(&attr);
    if (rc) std::fprintf(stderr, "[OSAL] thread %s could not be created: %s\n", name, std::strerror(rc));
    return rc == 0;
}

bool Thread::cpu_time_us(uint64_t& out_us) const {
    if (!impl_) return false;
#if defined(__APPLE__)
    thread_basic_info_data_t info;
    mach_msg_type_number_t count = THREAD_BASIC_INFO_COUNT;
    if (thread_info(pthread_mach_thread_np(impl_->handle), THREAD_BASIC_INFO, reinterpret_cast<thread_info_t>(&info), &count) != KERN_SUCCESS) {
        return false;
    }
    out_us = static_cast<uint64_t>(info.user_time.seconds + info.system_time.seconds) * 1000000ULL +
             static_cast<uint64_t>(info.user_time.microseconds + info.system_time.microseconds);
    return true;
#else
    clockid_t clock;
    struct timespec ts;
    if (pthread_getcpuclockid(impl_->handle, &clock) != 0 || clock_gettime(clock, &ts) != 0) return false;
    out_us = static_cast<uint64_t>(ts.tv_sec) * 1000000ULL + static_cast<uint64_t>(ts.tv_nsec) / 1000ULL;
    return true;
#endif
}

bool Thread::current_cpu_time_us(uint64_t& out_us) {
    struct timespec ts;
    if (clock_gettime(CLOCK_THREAD_CPUTIME_ID, &ts) != 0) return false;
    out_us = static_cast<uint64_t>(ts.tv_sec) * 1000000ULL + static_cast<uint64_t>(ts.tv_nsec) / 1000ULL;
    return true;
}

void Thread::sleep_ms(uint32_t ms) {
    std::this_thread::sleep_for(std::chrono::milliseconds(ms));
}

void Thread::sleep_us(uint64_t us) {
    std::this_thread::sleep_for(std::chrono::microseconds(us));
}

void Thread::yield() {
    std::this_thread::yield();
}

uint64_t Thread::get_time_ms() {
    using namespace std::chrono;
    return duration_cast<milliseconds>(steady_clock::now().time_since_epoch()).count();
}

uint64_t Thread::get_time_us() {
    using namespace std::chrono;
    return duration_cast<microseconds>(steady_clock::now().time_since_epoch()).count();
}

const char* Thread::get_current_name() {
    static thread_local char name_buf[32] = {0};
#if defined(__APPLE__)
    pthread_getname_np(pthread_self(), name_buf, sizeof(name_buf));
#elif defined(__linux__)
    pthread_getname_np(pthread_self(), name_buf, sizeof(name_buf));
#endif
    return name_buf;
}

int Thread::get_current_core() {
    return 0; // Host simulation runs in OS scheduler pool
}

uintptr_t Thread::current_id() {
    return (uintptr_t)pthread_self();   // a pointer on macOS, an integer on Linux
}

#endif

} // namespace kube32::osal
