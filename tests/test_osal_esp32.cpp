// Linked into the two QEMU images only. Exercise real task deletion and
// immediate stack reuse before the network starts consuming internal RAM.
#include "osal/thread.hpp"

#include <esp_heap_caps.h>
#include <esp_memory_utils.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include <freertos/timers.h>

#include <atomic>
#include <cstdio>
#include <cstdlib>

using kube32::osal::Thread;

namespace {
void check(bool condition, int line) {
    if (condition) return;
    std::printf("[TEST] task handoff failed at line %d\n", line);
    std::abort();
}
#define REQUIRE(condition) check((condition), __LINE__)

struct Run {
    std::atomic<unsigned> finished{0};
    std::atomic<unsigned> external{0};
    static void entry(void* opaque) {
        auto* run = static_cast<Run*>(opaque);
        if (esp_ptr_external_ram(&run)) ++run->external;
        ++run->finished;
    }
};
} // namespace

void test_osal_esp32() {
    Thread t;
    Thread::Config cfg;
    cfg.name = "k32_test";
    cfg.stack_size = 4096;
    cfg.priority = 6;   // can finish before the creator gets the handle
    Run run;
    unsigned expected = 0;
    void* stack = heap_caps_malloc(cfg.stack_size, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    REQUIRE(stack);
    const bool psram = heap_caps_get_total_size(MALLOC_CAP_SPIRAM) != 0;
    const size_t before = heap_caps_get_free_size(MALLOC_CAP_SPIRAM);
    const auto tasks = uxTaskGetNumberOfTasks();
    for (unsigned i = 0; i < 16; ++i) {
        cfg.core_affinity = i % portNUM_PROCESSORS;
        cfg.stack_buffer = stack;
        REQUIRE(t.start(Run::entry, &run, cfg));
        REQUIRE(!t.start(Run::entry, &run, cfg));
        REQUIRE(t.join());
        REQUIRE(run.finished == ++expected);
        cfg.stack_buffer = nullptr;
        cfg.stack_in_psram = psram;
        REQUIRE(t.start(Run::entry, &run, cfg));
        REQUIRE(t.join());
        REQUIRE(run.finished == ++expected);
        REQUIRE(Thread::create(Run::entry, &run, cfg));
        ++expected;
        cfg.stack_in_psram = false;
        REQUIRE(t.start(Run::entry, &run, cfg));
        t.detach();
        ++expected;
        for (int n = 0; run.finished < expected && n < 100; ++n) vTaskDelay(1);
        REQUIRE(run.finished == expected);
    }
    heap_caps_free(stack);
    REQUIRE(run.external == (psram ? 32u : 0u));
    // Detached workers finish their entry before returning the stack to
    // the allocator. Wait for reclamation and catch even one leaked stack.
    for (int n = 0; n < 100 && uxTaskGetNumberOfTasks() > tasks; ++n) vTaskDelay(1);
    REQUIRE(uxTaskGetNumberOfTasks() <= tasks);
    REQUIRE(heap_caps_get_free_size(MALLOC_CAP_SPIRAM) + cfg.stack_size > before);
    REQUIRE(heap_caps_check_integrity_all(true));
    const auto remaining = uxTaskGetStackHighWaterMark(xTimerGetTimerDaemonTaskHandle());
    std::printf("[TEST] FreeRTOS task handoff passed (%u entries, %u on PSRAM, timer stack remaining %u)\n",
                expected, run.external.load(), static_cast<unsigned>(remaining));
}
