#include "osal/mutex.hpp"

#if defined(ESP_PLATFORM)

namespace kube32::osal {

Mutex::Mutex() : sem_(xSemaphoreCreateMutex()) {}

Mutex::~Mutex() {
    if (sem_) {
        vSemaphoreDelete(sem_);
        sem_ = nullptr;
    }
}

void Mutex::lock() {
    if (sem_) {
        xSemaphoreTake(sem_, portMAX_DELAY);
    }
}

bool Mutex::try_lock(uint32_t timeout_ms) {
    if (!sem_) return false;
    TickType_t ticks = (timeout_ms == 0) ? 0 : pdMS_TO_TICKS(timeout_ms);
    return (xSemaphoreTake(sem_, ticks) == pdTRUE);
}

void Mutex::unlock() {
    if (sem_) {
        xSemaphoreGive(sem_);
    }
}

void* Mutex::native_handle() {
    return static_cast<void*>(sem_);
}

// -----------------------------------------------------------------------------
// RecursiveMutex
// -----------------------------------------------------------------------------
RecursiveMutex::RecursiveMutex() : sem_(xSemaphoreCreateRecursiveMutex()) {}

RecursiveMutex::~RecursiveMutex() {
    if (sem_) {
        vSemaphoreDelete(sem_);
        sem_ = nullptr;
    }
}

void RecursiveMutex::lock() {
    if (sem_) {
        xSemaphoreTakeRecursive(sem_, portMAX_DELAY);
    }
}

bool RecursiveMutex::try_lock(uint32_t timeout_ms) {
    if (!sem_) return false;
    TickType_t ticks = (timeout_ms == 0) ? 0 : pdMS_TO_TICKS(timeout_ms);
    return (xSemaphoreTakeRecursive(sem_, ticks) == pdTRUE);
}

void RecursiveMutex::unlock() {
    if (sem_) {
        xSemaphoreGiveRecursive(sem_);
    }
}

void* RecursiveMutex::native_handle() {
    return static_cast<void*>(sem_);
}

} // namespace kube32::osal

#elif defined(__linux__) // Linux POSIX implementation

#include <chrono>
#include <ctime>

namespace kube32::osal {

Mutex::Mutex() {
    pthread_mutex_init(&mtx_, nullptr);
}

Mutex::~Mutex() {
    pthread_mutex_destroy(&mtx_);
}

void Mutex::lock() {
    pthread_mutex_lock(&mtx_);
}

bool Mutex::try_lock(uint32_t timeout_ms) {
    if (timeout_ms == 0) {
        return pthread_mutex_trylock(&mtx_) == 0;
    }
    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    uint64_t nsec = static_cast<uint64_t>(ts.tv_nsec) + static_cast<uint64_t>(timeout_ms % 1000) * 1000000ULL;
    ts.tv_sec += static_cast<time_t>(timeout_ms / 1000) + static_cast<time_t>(nsec / 1000000000ULL);
    ts.tv_nsec = static_cast<long>(nsec % 1000000000ULL);
    return pthread_mutex_timedlock(&mtx_, &ts) == 0;
}

void Mutex::unlock() {
    pthread_mutex_unlock(&mtx_);
}

void* Mutex::native_handle() {
    return &mtx_;
}

// -----------------------------------------------------------------------------
// RecursiveMutex
// -----------------------------------------------------------------------------
RecursiveMutex::RecursiveMutex() = default;
RecursiveMutex::~RecursiveMutex() = default;

void RecursiveMutex::lock() {
    mtx_.lock();
}

bool RecursiveMutex::try_lock(uint32_t timeout_ms) {
    if (timeout_ms == 0) {
        return mtx_.try_lock();
    }
    return mtx_.try_lock_for(std::chrono::milliseconds(timeout_ms));
}

void RecursiveMutex::unlock() {
    mtx_.unlock();
}

void* RecursiveMutex::native_handle() {
    return &mtx_;
}

} // namespace kube32::osal

#else // macOS / BSD host implementation

#include <chrono>

namespace kube32::osal {

Mutex::Mutex() = default;
Mutex::~Mutex() = default;

void Mutex::lock() {
    std::unique_lock<std::mutex> lk(mtx_);
    while (locked_) {
        ++timed_waiters_;
        timed_cv_.wait(lk);
        --timed_waiters_;
    }
    locked_ = true;
}

bool Mutex::try_lock(uint32_t timeout_ms) {
    if (timeout_ms == 0) {
        std::unique_lock<std::mutex> lk(mtx_, std::try_to_lock);
        if (!lk.owns_lock() || locked_) return false;
        locked_ = true;
        return true;
    }
    std::unique_lock<std::mutex> lk(mtx_);
    if (!locked_) {
        locked_ = true;
        return true;
    }
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
    ++timed_waiters_;
    const bool acquired = timed_cv_.wait_until(lk, deadline, [this] { return !locked_; });
    --timed_waiters_;
    if (acquired) {
        locked_ = true;
    }
    return acquired;
}

void Mutex::unlock() {
    std::unique_lock<std::mutex> lk(mtx_);
    locked_ = false;
    if (timed_waiters_ > 0) {
        lk.unlock();
        timed_cv_.notify_one();
    }
}

void* Mutex::native_handle() {
    return &mtx_;
}

// -----------------------------------------------------------------------------
// RecursiveMutex
// -----------------------------------------------------------------------------
RecursiveMutex::RecursiveMutex() = default;
RecursiveMutex::~RecursiveMutex() = default;

void RecursiveMutex::lock() {
    mtx_.lock();
}

bool RecursiveMutex::try_lock(uint32_t timeout_ms) {
    if (timeout_ms == 0) {
        return mtx_.try_lock();
    }
    return mtx_.try_lock_for(std::chrono::milliseconds(timeout_ms));
}

void RecursiveMutex::unlock() {
    mtx_.unlock();
}

void* RecursiveMutex::native_handle() {
    return &mtx_;
}

} // namespace kube32::osal

#endif
