#include "osal/condition_variable.hpp"

#if defined(ESP_PLATFORM)

#include <esp_memory_utils.h>

namespace kube32::osal {

ConditionVariable::ConditionVariable() = default;
ConditionVariable::~ConditionVariable() = default;

void ConditionVariable::notify_one() {
    if (waiters_.load(std::memory_order_seq_cst) == 0) return;
    SemaphoreHandle_t to_wake = nullptr;
    portENTER_CRITICAL(&lock_);
    if (head_) {
        Waiter* w = head_;
        head_ = w->next;
        if (!head_) tail_ = nullptr;
        w->next = nullptr;
        w->signaled = true;
        to_wake = w->sem;
    }
    portEXIT_CRITICAL(&lock_);
    if (to_wake) {
        xSemaphoreGive(to_wake);
    }
}

void ConditionVariable::notify_all() {
    if (waiters_.load(std::memory_order_seq_cst) == 0) return;
    // Drain the waiter list into a local list under the spinlock, then wake
    // every semaphore outside the critical section.
    Waiter* list = nullptr;
    portENTER_CRITICAL(&lock_);
    list = head_;
    head_ = nullptr;
    tail_ = nullptr;
    for (Waiter* w = list; w != nullptr; w = w->next) {
        w->signaled = true;
    }
    portEXIT_CRITICAL(&lock_);
    while (list) {
        SemaphoreHandle_t sem = list->sem;
        list = list->next;
        if (sem) xSemaphoreGive(sem);
    }
}

bool ConditionVariable::wait_ticks(UniqueLock<Mutex>& lock, TickType_t ticks) {
    // Use an inline StaticSemaphore_t when running on an internal-RAM stack;
    // fall back to a heap binary semaphore when the task stack lives in PSRAM.
    StaticSemaphore_t sem_buf;
    bool dynamic_sem = false;
    SemaphoreHandle_t sem = nullptr;
    if (!esp_ptr_external_ram(&dynamic_sem)) {
        sem = xSemaphoreCreateBinaryStatic(&sem_buf);
    } else {
        sem = xSemaphoreCreateBinary();
        dynamic_sem = true;
    }
    if (!sem) {
        lock.unlock();
        if (ticks != portMAX_DELAY && ticks > 0) vTaskDelay(ticks);
        else vTaskDelay(1);
        lock.lock();
        return false;
    }

    Waiter w;
    w.sem = sem;
    w.next = nullptr;
    w.signaled = false;

    waiters_.fetch_add(1, std::memory_order_seq_cst);
    portENTER_CRITICAL(&lock_);
    if (tail_) {
        tail_->next = &w;
        tail_ = &w;
    } else {
        head_ = tail_ = &w;
    }
    portEXIT_CRITICAL(&lock_);

    lock.unlock();
    const bool woken = (xSemaphoreTake(sem, ticks) == pdTRUE);

    bool was_signaled = woken;
    portENTER_CRITICAL(&lock_);
    if (!w.signaled) {
        // Timed out before a notifier popped us: unlink from the queue.
        Waiter* prev = nullptr;
        for (Waiter* cur = head_; cur != nullptr; cur = cur->next) {
            if (cur == &w) {
                if (prev) prev->next = cur->next;
                else head_ = cur->next;
                if (tail_ == cur) tail_ = prev;
                cur->next = nullptr;
                break;
            }
            prev = cur;
        }
    } else {
        was_signaled = true;
    }
    portEXIT_CRITICAL(&lock_);
    waiters_.fetch_sub(1, std::memory_order_relaxed);

    // Wait for any in-flight notifier that popped `w` to finish xSemaphoreGive
    // before destroying the semaphore.
    if (was_signaled && !woken) {
        xSemaphoreTake(sem, portMAX_DELAY);
    }
    if (dynamic_sem) {
        vSemaphoreDelete(sem);
    }

    lock.lock();
    return was_signaled;
}

void ConditionVariable::wait(UniqueLock<Mutex>& lock) {
    wait_ticks(lock, portMAX_DELAY);
}

bool ConditionVariable::wait_for(UniqueLock<Mutex>& lock, uint32_t timeout_ms) {
    if (timeout_ms == 0) {
        return false;
    }
    // Monotonic FreeRTOS tick timeout (immune to SNTP wall-clock jumps).
    // Add 1 tick so we never expire before the requested timeout_ms.
    const uint64_t ticks64 = (static_cast<uint64_t>(timeout_ms) + portTICK_PERIOD_MS - 1) / portTICK_PERIOD_MS + 1;
    const TickType_t ticks = (ticks64 >= portMAX_DELAY) ? (portMAX_DELAY - 1) : static_cast<TickType_t>(ticks64);
    return wait_ticks(lock, ticks);
}

} // namespace kube32::osal

#elif defined(__linux__) // Linux POSIX implementation

#include <cerrno>
#include <ctime>

namespace kube32::osal {

ConditionVariable::ConditionVariable() {
    pthread_condattr_t attr;
    pthread_condattr_init(&attr);
    pthread_condattr_setclock(&attr, CLOCK_MONOTONIC);
    pthread_cond_init(&cond_, &attr);
    pthread_condattr_destroy(&attr);
}

ConditionVariable::~ConditionVariable() {
    pthread_cond_destroy(&cond_);
}

void ConditionVariable::notify_one() {
    if (waiters_.load(std::memory_order_seq_cst) == 0) return;
    pthread_cond_signal(&cond_);
}

void ConditionVariable::notify_all() {
    if (waiters_.load(std::memory_order_seq_cst) == 0) return;
    pthread_cond_broadcast(&cond_);
}

void ConditionVariable::wait(UniqueLock<Mutex>& lock) {
    Mutex* m = lock.mutex();
    if (!m) return;
    waiters_.fetch_add(1, std::memory_order_seq_cst);
    pthread_cond_wait(&cond_, &m->mtx_);
    waiters_.fetch_sub(1, std::memory_order_relaxed);
}

bool ConditionVariable::wait_for(UniqueLock<Mutex>& lock, uint32_t timeout_ms) {
    Mutex* m = lock.mutex();
    if (!m) return false;
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    uint64_t nsec = static_cast<uint64_t>(ts.tv_nsec) + static_cast<uint64_t>(timeout_ms % 1000) * 1000000ULL;
    ts.tv_sec += static_cast<time_t>(timeout_ms / 1000) + static_cast<time_t>(nsec / 1000000000ULL);
    ts.tv_nsec = static_cast<long>(nsec % 1000000000ULL);

    waiters_.fetch_add(1, std::memory_order_seq_cst);
    int rc = pthread_cond_timedwait(&cond_, &m->mtx_, &ts);
    waiters_.fetch_sub(1, std::memory_order_relaxed);
    return (rc == 0);
}

} // namespace kube32::osal

#else // macOS / BSD host implementation

#include <chrono>

namespace kube32::osal {

ConditionVariable::ConditionVariable() = default;
ConditionVariable::~ConditionVariable() = default;

void ConditionVariable::notify_one() {
    if (waiters_.load(std::memory_order_seq_cst) == 0) return;
    cv_.notify_one();
}

void ConditionVariable::notify_all() {
    if (waiters_.load(std::memory_order_seq_cst) == 0) return;
    cv_.notify_all();
}

void ConditionVariable::wait(UniqueLock<Mutex>& lock) {
    Mutex* m = lock.mutex();
    if (!m) return;
    std::unique_lock<std::mutex> lk(m->mtx_);
    // Register as waiter BEFORE releasing Mutex::locked_, so a notifier that
    // acquires Mutex and calls notify_* outside the lock is guaranteed to see
    // waiters_ > 0 (preventing a missed wakeup on the atomic fast-path).
    waiters_.fetch_add(1, std::memory_order_seq_cst);
    m->locked_ = false;
    if (m->timed_waiters_ > 0) {
        m->timed_cv_.notify_one();
    }
    cv_.wait(lk);
    waiters_.fetch_sub(1, std::memory_order_relaxed);
    // Re-acquire logical ownership of Mutex before returning
    while (m->locked_) {
        ++m->timed_waiters_;
        m->timed_cv_.wait(lk);
        --m->timed_waiters_;
    }
    m->locked_ = true;
}

bool ConditionVariable::wait_for(UniqueLock<Mutex>& lock, uint32_t timeout_ms) {
    Mutex* m = lock.mutex();
    if (!m) return false;
    std::unique_lock<std::mutex> lk(m->mtx_);
    waiters_.fetch_add(1, std::memory_order_seq_cst);
    m->locked_ = false;
    if (m->timed_waiters_ > 0) {
        m->timed_cv_.notify_one();
    }
    const auto status = cv_.wait_for(lk, std::chrono::milliseconds(timeout_ms));
    waiters_.fetch_sub(1, std::memory_order_relaxed);
    while (m->locked_) {
        ++m->timed_waiters_;
        m->timed_cv_.wait(lk);
        --m->timed_waiters_;
    }
    m->locked_ = true;
    return (status == std::cv_status::no_timeout);
}

} // namespace kube32::osal

#endif
