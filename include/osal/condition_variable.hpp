#pragma once

#include "osal/mutex.hpp"
#include "osal/thread.hpp"

#include <atomic>

#if defined(ESP_PLATFORM)
#include <freertos/FreeRTOS.h>
#include <freertos/portmacro.h>
#include <freertos/task.h>
#elif defined(__linux__)
#include <pthread.h>
#else
#include <condition_variable>
#endif

namespace kube32::osal {

class ConditionVariable {
public:
    ConditionVariable();
    ~ConditionVariable();

    ConditionVariable(const ConditionVariable&) = delete;
    ConditionVariable& operator=(const ConditionVariable&) = delete;

    void notify_one();
    void notify_all();

    void wait(UniqueLock<Mutex>& lock);

    template <typename Predicate>
    void wait(UniqueLock<Mutex>& lock, Predicate pred) {
        while (!pred()) {
            wait(lock);
        }
    }

    // Returns false if timeout expired before notification, true otherwise
    bool wait_for(UniqueLock<Mutex>& lock, uint32_t timeout_ms);

    template <typename Predicate>
    bool wait_for(UniqueLock<Mutex>& lock, uint32_t timeout_ms, Predicate pred) {
        uint64_t start_ms = Thread::get_time_ms();
        while (!pred()) {
            uint64_t elapsed_ms = Thread::get_time_ms() - start_ms;
            if (elapsed_ms >= timeout_ms) {
                return pred();
            }
            if (!wait_for(lock, static_cast<uint32_t>(timeout_ms - elapsed_ms))) {
                return pred();
            }
        }
        return true;
    }

private:
#if defined(ESP_PLATFORM)
    struct Waiter {
        SemaphoreHandle_t sem{nullptr};
        Waiter* next{nullptr};
        bool signaled{false};
    };
    portMUX_TYPE lock_ = portMUX_INITIALIZER_UNLOCKED;
    Waiter* head_{nullptr};
    Waiter* tail_{nullptr};
    std::atomic<uint32_t> waiters_{0};
    bool wait_ticks(UniqueLock<Mutex>& lock, TickType_t ticks);
#elif defined(__linux__)
    pthread_cond_t cond_;
    std::atomic<uint32_t> waiters_{0};
#else
    std::condition_variable cv_;
    std::atomic<uint32_t> waiters_{0};
#endif
};

} // namespace kube32::osal
