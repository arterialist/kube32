#include "osal/thread.hpp"

#if defined(ESP_PLATFORM)

#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include <freertos/idf_additions.h>
#include <esp_heap_caps.h>
#include <sdkconfig.h>
#include <freertos/semphr.h>
#include <esp_timer.h>
#include <esp_task_wdt.h>
#include <cxxabi.h>
#include <esp_rom_sys.h>

namespace kube32::osal {

// Pool of control blocks for tasks that run on caller-provided stacks.
static constexpr int kStaticTcbSlots = 4;
static StaticTask_t s_static_tcbs[kStaticTcbSlots];
static TaskHandle_t s_static_tcb_task[kStaticTcbSlots] = {};

static StaticTask_t* acquire_static_tcb() {
    for (int i = 0; i < kStaticTcbSlots; ++i) {
        if (s_static_tcb_task[i] == nullptr || eTaskGetState(s_static_tcb_task[i]) == eDeleted) {
            // xTaskCreateStatic returns the TCB address as the handle
            s_static_tcb_task[i] = reinterpret_cast<TaskHandle_t>(&s_static_tcbs[i]);
            return &s_static_tcbs[i];
        }
    }
    return nullptr;
}

struct Thread::Impl {
    TaskHandle_t handle{nullptr};
    SemaphoreHandle_t join_sem{nullptr};
    bool is_valid{false};
    bool joinable{false};
    bool caps_task{false};   // created with xTaskCreatePinnedToCoreWithCaps (PSRAM stack)
    StaticTask_t* static_tcb{nullptr};   // task control block for a caller-provided stack
    EntryFn entry{nullptr};
    void* arg{nullptr};
    Config config;

    // The entry function runs one frame below the task's first frame: on
    // Xtensa the unwinder stops at a frame whose return address is zero, which
    // is how the kernel starts a task, so a catch in the first frame itself is
    // never reached. The task's exception globals are made here, while memory
    // is there: a task's first throw otherwise allocates them, and terminates
    // when it cannot.
    static void freertos_trampoline(void* user_ptr) {
        auto* impl = static_cast<Impl*>(user_ptr);
        bool caps = false;
        (void)__cxxabiv1::__cxa_get_globals();
        if (impl && impl->entry) {
            impl->entry(impl->arg);
        }

        if (impl && impl->join_sem) {
            xSemaphoreGive(impl->join_sem);
        }

        if (impl) {
            caps = impl->caps_task;
            impl->is_valid = false;
        }
#if CONFIG_SPIRAM_ALLOW_STACK_EXTERNAL_MEMORY
        if (caps) {
            vTaskDeleteWithCaps(nullptr);   // frees the external stack through the timer task
        }
#endif
        vTaskDelete(nullptr);
    }
};

Thread::Thread() : impl_(new Impl()) {}

Thread::~Thread() {
    if (impl_) {
        if (impl_->join_sem) {
            vSemaphoreDelete(impl_->join_sem);
        }
        // static_tcb stays in the pool; acquire_static_tcb() checks the kernel
        // state before handing it out again.
        delete impl_;
        impl_ = nullptr;
    }
}

Thread::Thread(Thread&& other) noexcept : impl_(other.impl_) {
    other.impl_ = nullptr;
}

Thread& Thread::operator=(Thread&& other) noexcept {
    if (this != &other) {
        if (impl_) {
            if (impl_->join_sem) vSemaphoreDelete(impl_->join_sem);
            delete impl_;
        }
        impl_ = other.impl_;
        other.impl_ = nullptr;
    }
    return *this;
}

bool Thread::start(EntryFn entry, void* arg, const Config& config) {
    if (!impl_ || impl_->is_valid || !entry) return false;
    impl_->entry = entry;
    impl_->arg = arg;
    impl_->config = config;

    if (!impl_->join_sem) {
        impl_->join_sem = xSemaphoreCreateBinary();
    }

    // A core this chip does not have: no affinity (single-core targets)
    BaseType_t core = (config.core_affinity < 0 || config.core_affinity >= portNUM_PROCESSORS) ? tskNO_AFFINITY : config.core_affinity;
    BaseType_t rc = pdFAIL;
    if (config.stack_buffer) {
        // Caller-owned stack (reserved at boot): a static task. Control blocks
        // come from a fixed pool and are never freed: the idle task touches a
        // deleted task's TCB after the deleting task has moved on, so a slot
        // is reused only once the kernel reports its previous task deleted.
        impl_->static_tcb = acquire_static_tcb();
        if (impl_->static_tcb) {
            impl_->handle = xTaskCreateStaticPinnedToCore(
                Impl::freertos_trampoline,
                config.name ? config.name : "k32_task",
                static_cast<uint32_t>(config.stack_size),
                impl_,
                config.priority,
                static_cast<StackType_t*>(config.stack_buffer),
                impl_->static_tcb,
                core
            );
            rc = impl_->handle ? pdPASS : pdFAIL;
        }
        if (rc == pdPASS) {
            impl_->is_valid = true;
            impl_->joinable = true;
            return true;
        }
        return false;
    }
#if CONFIG_SPIRAM_ALLOW_STACK_EXTERNAL_MEMORY
    if (config.stack_in_psram && heap_caps_get_free_size(MALLOC_CAP_SPIRAM) > config.stack_size + 4096) {
        // Big worker stacks live in PSRAM so internal SRAM stays for Wi-Fi, lwIP and DMA.
        rc = xTaskCreatePinnedToCoreWithCaps(
            Impl::freertos_trampoline,
            config.name ? config.name : "k32_task",
            static_cast<uint32_t>(config.stack_size),
            impl_,
            config.priority,
            &impl_->handle,
            core,
            MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT
        );
        impl_->caps_task = (rc == pdPASS);
    }
#endif
    if (rc != pdPASS) {
        rc = xTaskCreatePinnedToCore(
            Impl::freertos_trampoline,
            config.name ? config.name : "k32_task",
            static_cast<uint32_t>(config.stack_size),
            impl_,
            config.priority,
            &impl_->handle,
            core
        );
    }

    if (rc == pdPASS) {
        impl_->is_valid = true;
        impl_->joinable = true;
        return true;
    }
    return false;
}

// A thread stays joinable after its function returns (is_valid only says
// whether it is still running): joining a finished thread returns at once.
bool Thread::join() {
    if (!impl_ || !impl_->joinable || !impl_->join_sem) return false;
    BaseType_t rc = xSemaphoreTake(impl_->join_sem, portMAX_DELAY);
    if (rc == pdTRUE) {
        impl_->joinable = false;
        impl_->is_valid = false;
        if (impl_->static_tcb && impl_->handle) {
            // The trampoline gives join_sem just before vTaskDelete(NULL); a
            // caller-owned stack may only be reused once the task is gone.
            for (int i = 0; i < 100 && eTaskGetState(impl_->handle) != eDeleted; ++i) vTaskDelay(pdMS_TO_TICKS(1));
        }
        return true;
    }
    return false;
}

void Thread::detach() {
    if (impl_) {
        impl_->joinable = false;
    }
}

bool Thread::is_joinable() const {
    return impl_ && impl_->joinable;
}

// The run-time counter counts esp_timer microseconds (sdkconfig)
#if CONFIG_FREERTOS_GENERATE_RUN_TIME_STATS && CONFIG_FREERTOS_RUN_TIME_STATS_USING_ESP_TIMER && CONFIG_FREERTOS_USE_TRACE_FACILITY
bool Thread::cpu_time_us(uint64_t& out_us) const {
    if (!impl_ || !impl_->is_valid || !impl_->handle) return false;
    TaskStatus_t st;
    vTaskGetInfo(impl_->handle, &st, pdFALSE, eReady);   // a state other than eInvalid: not looked up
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

bool Thread::create(EntryFn entry, void* arg, const Config& config) {
    // A core this chip does not have: no affinity (single-core targets)
    BaseType_t core = (config.core_affinity < 0 || config.core_affinity >= portNUM_PROCESSORS) ? tskNO_AFFINITY : config.core_affinity;
    struct TempContext {
        EntryFn fn;
        void* user_arg;
        static void runner(void* p) {
            auto* c = static_cast<TempContext*>(p);
            (void)__cxxabiv1::__cxa_get_globals();   // see freertos_trampoline
            if (c && c->fn) {
                c->fn(c->user_arg);
            }
            delete c;
            vTaskDelete(nullptr);
        }
    };
    auto* ctx = new TempContext{entry, arg};
    BaseType_t rc = pdFAIL;
#if CONFIG_SPIRAM_ALLOW_STACK_EXTERNAL_MEMORY
    if (config.stack_in_psram && heap_caps_get_free_size(MALLOC_CAP_SPIRAM) > config.stack_size + 4096) {
        // Detached tasks never return (vTaskDelete in the runner), so the
        // externally allocated stack is never reclaimed; that is fine for the
        // long-lived service threads this is used for.
        rc = xTaskCreatePinnedToCoreWithCaps(
            TempContext::runner,
            config.name ? config.name : "k32_task",
            static_cast<uint32_t>(config.stack_size),
            ctx,
            config.priority,
            nullptr,
            core,
            MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT
        );
    }
#endif
    if (rc != pdPASS) {
        rc = xTaskCreatePinnedToCore(
            TempContext::runner,
            config.name ? config.name : "k32_task",
            static_cast<uint32_t>(config.stack_size),
            ctx,
            config.priority,
            nullptr,
            core
        );
    }
    if (rc != pdPASS) {
        delete ctx;
        return false;
    }
    return true;
}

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

} // namespace kube32::osal

#else // Host POSIX implementation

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

namespace kube32::osal {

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

struct Thread::Impl {
    pthread_t handle{0};
    bool is_valid{false};
    bool joinable{false};
    EntryFn entry{nullptr};
    void* arg{nullptr};
    Config config;
    char name_buf[32] = {0};

    static void* posix_trampoline(void* user_ptr) {
        auto* impl = static_cast<Impl*>(user_ptr);
        if (impl && impl->name_buf[0] != '\0') {
#if defined(__APPLE__)
            pthread_setname_np(impl->name_buf);
#elif defined(__linux__)
            // Linux allows 15 characters plus the terminator; a longer name
            // makes pthread_setname_np fail with ERANGE and leaves the
            // process name in place.
            char linux_name[16];
            std::strncpy(linux_name, impl->name_buf, sizeof(linux_name) - 1);
            linux_name[sizeof(linux_name) - 1] = '\0';
            pthread_setname_np(pthread_self(), linux_name);
#endif
        }
        if (impl && impl->entry) {
            impl->entry(impl->arg);
        }
        return nullptr;
    }
};

Thread::Thread() : impl_(new Impl()) {}

Thread::~Thread() {
    if (impl_) {
        if (impl_->joinable && impl_->is_valid) {
            pthread_detach(impl_->handle);
        }
        delete impl_;
        impl_ = nullptr;
    }
}

Thread::Thread(Thread&& other) noexcept : impl_(other.impl_) {
    other.impl_ = nullptr;
}

Thread& Thread::operator=(Thread&& other) noexcept {
    if (this != &other) {
        if (impl_) {
            if (impl_->joinable && impl_->is_valid) {
                pthread_detach(impl_->handle);
            }
            delete impl_;
        }
        impl_ = other.impl_;
        other.impl_ = nullptr;
    }
    return *this;
}

bool Thread::start(EntryFn entry, void* arg, const Config& config) {
    if (!impl_ || impl_->is_valid || !entry) return false;
    impl_->entry = entry;
    impl_->arg = arg;
    impl_->config = config;
    std::memset(impl_->name_buf, 0, sizeof(impl_->name_buf));
    if (config.name) {
        std::strncpy(impl_->name_buf, config.name, sizeof(impl_->name_buf) - 1);
        impl_->name_buf[sizeof(impl_->name_buf) - 1] = '\0';
    }

    pthread_attr_t attr;
    pthread_attr_init(&attr);
    if (config.stack_size > 0) {
        size_t actual_stack = host_stack_size(config.stack_size);
        int src = pthread_attr_setstacksize(&attr, actual_stack);
        if (src != 0) {
            std::fprintf(stderr, "[OSAL] thread %s: stack size %zu rejected: %s\n",
                         impl_->name_buf, actual_stack, std::strerror(src));
        }
    }

    int rc = pthread_create(&impl_->handle, &attr, Impl::posix_trampoline, impl_);
    pthread_attr_destroy(&attr);

    if (rc == 0) {
        impl_->is_valid = true;
        impl_->joinable = true;
        return true;
    }
    std::fprintf(stderr, "[OSAL] thread %s could not be created: %s\n", impl_->name_buf, std::strerror(rc));
    return false;
}

bool Thread::join() {
    if (!impl_ || !impl_->is_valid || !impl_->joinable) return false;
    int rc = pthread_join(impl_->handle, nullptr);
    if (rc == 0) {
        impl_->joinable = false;
        impl_->is_valid = false;
        return true;
    }
    return false;
}

void Thread::detach() {
    if (impl_ && impl_->is_valid && impl_->joinable) {
        pthread_detach(impl_->handle);
        impl_->joinable = false;
    }
}

bool Thread::is_joinable() const {
    return impl_ && impl_->is_valid && impl_->joinable;
}

bool Thread::cpu_time_us(uint64_t& out_us) const {
    if (!impl_ || !impl_->is_valid || !impl_->joinable) return false;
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

// The new thread gets its own copy of what it needs: there is no Thread
// object it could read once create() has returned.
bool Thread::create(EntryFn entry, void* arg, const Config& config) {
    struct Ctx {
        EntryFn fn;
        void* arg;
        char name[32];
    };
    auto* ctx = new Ctx{entry, arg, {}};
    if (config.name) std::strncpy(ctx->name, config.name, sizeof(ctx->name) - 1);
    pthread_attr_t attr;
    pthread_attr_init(&attr);
    pthread_attr_setstacksize(&attr, host_stack_size(config.stack_size));
    pthread_t handle;
    int rc = pthread_create(&handle, &attr, [](void* p) -> void* {
        auto* c = static_cast<Ctx*>(p);
#if defined(__APPLE__)
        if (c->name[0]) pthread_setname_np(c->name);
#elif defined(__linux__)
        char linux_name[16];
        std::strncpy(linux_name, c->name, sizeof(linux_name) - 1);
        linux_name[sizeof(linux_name) - 1] = '\0';
        if (linux_name[0]) pthread_setname_np(pthread_self(), linux_name);
#endif
        EntryFn fn = c->fn;
        void* a = c->arg;
        delete c;
        fn(a);
        return nullptr;
    }, ctx);
    pthread_attr_destroy(&attr);
    if (rc != 0) {
        delete ctx;
        return false;
    }
    pthread_detach(handle);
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

} // namespace kube32::osal

#endif
