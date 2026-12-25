#include "runtime/app_pod.hpp"
#include "runtime/host_functions.hpp"
#include "runtime/pod_memory_pool.h"
#include "runtime/container_lifecycle.hpp"
#include "runtime/pod_cpu.hpp"
#include "runtime/pod_log.hpp"
#include "runtime/pod_fs.hpp"
#include "runtime/pod_linalg.hpp"
#include "runtime/pod_raster.hpp"
#include "runtime/pod_blobs.hpp"
#include "runtime/k32_app_abi.h"
#include "hal/board.hpp"
#include "hal/capability_firewall.hpp"
#include "ipc/channel.hpp"
#include "osal/system.hpp"
#include "osal/thread.hpp"
#include "runtime/pod_fs.hpp"

#include "wasm3.h"
#include "m3_env.h"
#include "m3_host.h"

#include <algorithm>
#include <atomic>
#include <cctype>
#include <cstring>
#include <cstdio>
#include <mutex>
#include <map>

#if defined(ESP_PLATFORM)
#include "esp_idf_version.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#endif


namespace kube32::runtime {

// -----------------------------------------------------------------------------
// Request encoding (two-pass size + direct-write avoids intermediate heap string)
// -----------------------------------------------------------------------------
static size_t encoded_app_request_size(const AppRequest& req) {
    size_t n = req.method.size() + 1 + req.path_and_query.size() + 1;
    auto add = [&](size_t name_len, std::string_view v) {
        if (!v.empty()) n += name_len + 2 + v.size() + 1;
    };
    add(6, req.cookie);          // "Cookie"
    add(12, req.content_type);   // "Content-Type"
    add(12, req.request_id);     // "X-Request-Id"
    add(15, req.forwarded_for);  // "X-Forwarded-For"
    n += 1 + req.body.size();
    return n;
}

static size_t write_encoded_app_request(const AppRequest& req, uint8_t* dst) {
    uint8_t* p = dst;
    auto put_bytes = [&](const char* s, size_t len) {
        if (len > 0) {
            std::memcpy(p, s, len);
            p += len;
        }
    };
    put_bytes(req.method.data(), req.method.size());
    *p++ = ' ';
    put_bytes(req.path_and_query.data(), req.path_and_query.size());
    *p++ = '\n';
    auto add = [&](const char* name, size_t name_len, std::string_view v) {
        if (v.empty()) return;
        put_bytes(name, name_len);
        *p++ = ':';
        *p++ = ' ';
        for (char c : v) *p++ = static_cast<uint8_t>((c == '\n' || c == '\r') ? ' ' : c);
        *p++ = '\n';
    };
    add("Cookie", 6, req.cookie);
    add("Content-Type", 12, req.content_type);
    add("X-Request-Id", 12, req.request_id);
    add("X-Forwarded-For", 15, req.forwarded_for);
    *p++ = '\n';
    put_bytes(req.body.data(), req.body.size());
    return static_cast<size_t>(p - dst);
}

std::string encode_app_request(const AppRequest& req) {
    const size_t n = encoded_app_request_size(req);
    std::string out(n, '\0');
    write_encoded_app_request(req, reinterpret_cast<uint8_t*>(out.data()));
    return out;
}

bool BufferResponseSink::write(const uint8_t* data, size_t len) {
    if (len_ < cap_) {
        size_t take = (cap_ - len_ < len) ? cap_ - len_ : len;
        std::memcpy(buf_ + len_, data, take);
        len_ += take;
    }
    total_ += len;
    return true;   // the rest is counted (overflow), the guest goes on writing
}

// True when `pod` is one of the comma separated entries of `chain`
static bool chain_contains(std::string_view chain, std::string_view pod) {
    size_t start = 0;
    while (start <= chain.size()) {
        size_t end = chain.find(',', start);
        if (end == std::string_view::npos) end = chain.size();
        if (chain.substr(start, end - start) == pod) return true;
        start = end + 1;
    }
    return false;
}

// -----------------------------------------------------------------------------
// Platform hooks
// -----------------------------------------------------------------------------
static AppPlatformHooks s_hooks;
static bool s_verbose_requests = false;

// The pod worker this thread is (AppPodHost::start_workers), or -1
static thread_local int t_worker = -1;

void set_app_request_logging(bool verbose) { s_verbose_requests = verbose; }

// Every host-initiated entry (k32_init, k32_alloc, k32_handle, k32_tick,
// k32_event) gets a fresh budget: a runaway call traps instead of pinning the
// pod, and no call runs on what an earlier call left over.
// wasm3 charges 45-120 units per ordinary instruction and 10,000 per
// indirect call; the budget is per pod (ContainerConfig::gas_budget_per_call).
static void arm_call_budget(ContainerLifecycleController* ctrl) {
#if d_m3HasGasMetering
    IM3Runtime rt = ctrl ? static_cast<IM3Runtime>(ctrl->m3_runtime_handle()) : nullptr;
    if (!rt || ctrl->config().gas_budget_per_call == 0) return;   // unmetered pod
    uint64_t budget = ctrl->config().gas_budget_per_call;
    m3_SetResourceLimit(rt, c_m3Limit_GasUnits, budget);
#else
    (void)ctrl;
#endif
}

static std::mutex s_peak_mutex;
static std::map<std::string, uint64_t> s_peak;

static void clear_peak_cost(const std::string& pod_id) {
#if d_m3HasGasMetering
    std::lock_guard<std::mutex> lock(s_peak_mutex);
    s_peak.erase(pod_id);
#else
    (void)pod_id;
#endif
}

// Gas spent by the call that just returned; logs new per-pod peaks so the
// budget can be sized from measurements (bounded output).
static void note_call_cost(ContainerLifecycleController* ctrl, const char* fn) {
#if d_m3HasGasMetering
    IM3Runtime rt = ctrl ? static_cast<IM3Runtime>(ctrl->m3_runtime_handle()) : nullptr;
    if (!rt || ctrl->config().gas_budget_per_call == 0) return;
    uint64_t used = m3_GetResourceUsage(rt, c_m3Limit_GasUnits);
    static int s_logged = 0;
    std::lock_guard<std::mutex> lock(s_peak_mutex);
    uint64_t& peak = s_peak[ctrl->config().pod_id];
    if (used > peak + peak / 4 && s_logged < 24) {
        s_logged++;
        printf("[POD] %s: new peak call cost %llu gas units in %s (budget %llu)\n", ctrl->config().pod_id.c_str(),
               (unsigned long long)used, fn, (unsigned long long)m3_GetResourceLimit(rt, c_m3Limit_GasUnits));
    }
    if (used > peak) peak = used;
#else
    (void)ctrl; (void)fn;
#endif
}

void set_app_platform_hooks(AppPlatformHooks hooks) {
    s_hooks = std::move(hooks);
}

const AppPlatformHooks& app_platform_hooks() {
    return s_hooks;
}

void set_board_hooks(AppPlatformHooks& hooks, hal::Board& board) {
    hal::Board* b = &board;
    hooks.display_text = [b](int32_t x, int32_t y, const char* text, size_t len, uint32_t fg, uint32_t bg) -> int32_t {
        return b->display_text(x, y, text, len, static_cast<uint16_t>(fg), static_cast<uint16_t>(bg));
    };
    hooks.display_rect = [b](int32_t x, int32_t y, int32_t w, int32_t h, uint32_t color) -> int32_t {
        return b->display_rect(x, y, w, h, static_cast<uint16_t>(color));
    };
    hooks.display_bar = [b](int32_t x, int32_t y, int32_t w, int32_t h, uint32_t pct, uint32_t fg, uint32_t bg) -> int32_t {
        return b->display_bar(x, y, w, h, pct, static_cast<uint16_t>(fg), static_cast<uint16_t>(bg));
    };
    hooks.display_blit = [b](int32_t x, int32_t y, int32_t w, int32_t h, const uint16_t* pixels) -> int32_t {
        return b->display_blit(x, y, w, h, pixels);
    };
    hooks.display_info = [b](hal::DisplayInfo& info) -> int32_t {
        info = b->display_info();
        return info.width > 0 ? hal::HAL_OK : hal::HAL_ERR_NODEV;
    };
    hooks.touch_read = [b](hal::TouchPoint* out, uint32_t max) -> int32_t { return b->touch_read(out, max); };
    hooks.key_read = [b]() -> int32_t { return b->key_read(); };
    hooks.tone = [b](uint32_t f, uint32_t ms, uint32_t vol) -> int32_t { return b->tone(f, ms, vol); };
    hooks.audio_play = [b](const int16_t* samples, uint32_t count, uint32_t rate, uint32_t vol) -> int32_t {
        return b->audio_play(samples, count, rate, vol);
    };
    hooks.mic_read = [b](int16_t* out, uint32_t max, uint32_t timeout_ms) -> int32_t { return b->mic_read(out, max, timeout_ms); };
    hooks.led_set = [b](uint32_t index, uint32_t rgb) -> int32_t { return b->led_set(index, rgb); };
    hooks.qr_scan = [b](char* out, uint32_t out_cap, uint32_t timeout_ms) -> int32_t {
        return b->qr_scan(out, out_cap, timeout_ms);
    };
}

// -----------------------------------------------------------------------------
// Per-call context, keyed by the wasm3 runtime pointer the raw imports receive
// -----------------------------------------------------------------------------
struct CallContext {
    std::string pod_id;
    AppResponseSink* sink{nullptr};
    bool began{false};
    bool ended{false};
    int status{0};
    bool write_failed{false};
    bool accepts_gzip{false};
    std::string chain;    // pods serving this request, this one last (service calls)
    std::vector<std::pair<std::string, std::string>> pending_headers;   // set before the response began
};

static constexpr size_t kMaxPendingHeaders = 8;

// Starts the response: status line, then the headers the guest set earlier
static void begin_response(CallContext* c, int status, std::string_view ctype) {
    c->began = true;
    c->status = status;
    c->sink->begin(status, ctype);
    for (const auto& h : c->pending_headers) c->sink->header(h.first, h.second);
    c->pending_headers.clear();
}

static std::mutex s_ctx_mutex;
static std::map<const void*, CallContext*> s_ctx_by_runtime;
static std::map<const void*, std::string> s_pod_by_runtime;
static std::map<const void*, int32_t> s_http_status_by_runtime;   // k32_http_status
static std::atomic<size_t> s_fallback_ctx_count{0};

static inline HostRuntimeContext* app_host_ctx_of(IM3Runtime rt) {
    return rt ? static_cast<HostRuntimeContext*>(rt->userdata) : nullptr;
}

static inline HostRuntimeContext* app_host_ctx_of(const void* rt) {
    return rt ? static_cast<HostRuntimeContext*>(static_cast<const M3Runtime*>(rt)->userdata) : nullptr;
}

static void set_http_status(IM3Runtime rt, int32_t status) {
    if (HostRuntimeContext* hctx = app_host_ctx_of(rt)) {
        hctx->last_http_status = status;
        return;
    }
    std::lock_guard<std::mutex> lock(s_ctx_mutex);
    s_http_status_by_runtime[rt] = status;
    s_fallback_ctx_count.store(s_ctx_by_runtime.size() + s_pod_by_runtime.size() + s_http_status_by_runtime.size(), std::memory_order_release);
}

static CallContext* ctx_for(IM3Runtime rt) {
    if (HostRuntimeContext* hctx = app_host_ctx_of(rt)) {
        return hctx->active_ctx;
    }
    if (s_fallback_ctx_count.load(std::memory_order_acquire) == 0) return nullptr;
    std::lock_guard<std::mutex> lock(s_ctx_mutex);
    auto it = s_ctx_by_runtime.find(rt);
    return (it == s_ctx_by_runtime.end()) ? nullptr : it->second;
}

// The pod a host call comes from, by reference: O(1) lock-free through
// M3Runtime::userdata, with a fallback map for externally created test runtimes.
static const std::string& pod_for(IM3Runtime rt, IM3ImportContext) {
    if (HostRuntimeContext* hctx = app_host_ctx_of(rt)) {
        return hctx->pod_id;
    }
    static const std::string kUnknown("default-pod");
    if (s_fallback_ctx_count.load(std::memory_order_acquire) == 0) return kUnknown;
    std::lock_guard<std::mutex> lock(s_ctx_mutex);
    auto it = s_pod_by_runtime.find(rt);
    return it != s_pod_by_runtime.end() ? it->second : kUnknown;
}

static inline bool check_app_perm(IM3Runtime rt, const std::string& pod_id,
                                  hal::PeripheralType type, uint32_t pin_or_port, hal::AccessMode mode) {
    auto& fw = hal::CapabilityFirewall::instance();
    if (HostRuntimeContext* hctx = app_host_ctx_of(rt)) {
        return fw.check_permission_fast(hctx->pod_id, hctx->fw_handle, type, pin_or_port, mode);
    }
    return fw.check_permission(pod_id, type, pin_or_port, mode);
}

// Clocks of restored pods, by wasm3 runtime. Managed containers store the
// offset directly in M3Runtime::userdata (lock-free); external test runtimes
// fall back to s_clock_offsets.
static std::mutex s_clock_mutex;
static std::vector<std::pair<const void*, int64_t>> s_clock_offsets;
static std::atomic<size_t> s_clock_count{0};

int64_t pod_clock_offset_ms(const void* rt) {
    if (HostRuntimeContext* hctx = app_host_ctx_of(rt)) {
        return hctx->clock_offset_ms.load(std::memory_order_relaxed);
    }
    if (s_clock_count.load(std::memory_order_acquire) == 0) return 0;
    std::lock_guard<std::mutex> lock(s_clock_mutex);
    for (const auto& c : s_clock_offsets) if (c.first == rt) return c.second;
    return 0;
}

void set_pod_clock_offset(const void* rt, int64_t offset) {
    if (HostRuntimeContext* hctx = app_host_ctx_of(rt)) {
        hctx->clock_offset_ms.store(offset, std::memory_order_relaxed);
        return;
    }
    std::lock_guard<std::mutex> lock(s_clock_mutex);
    auto it = std::find_if(s_clock_offsets.begin(), s_clock_offsets.end(), [rt](const std::pair<const void*, int64_t>& c) { return c.first == rt; });
    if (it != s_clock_offsets.end()) s_clock_offsets.erase(it);
    if (offset != 0) s_clock_offsets.emplace_back(rt, offset);
    s_clock_count.store(s_clock_offsets.size(), std::memory_order_release);
}

const std::string& app_pod_id(IM3Runtime runtime) { return pod_for(runtime, nullptr); }

static bool guest_range_ok(void* mem, uint32_t off, uint32_t len) {
    size_t size = m3_GetMemorySizeAt(mem);
    return static_cast<uint64_t>(off) + len <= size;
}

// -----------------------------------------------------------------------------
// Raw imports
// -----------------------------------------------------------------------------
static const void* raw_resp_begin(IM3Runtime rt, IM3ImportContext, uint64_t* sp, void* mem) {
    int32_t status = static_cast<int32_t>(sp[0]);
    uint32_t off = static_cast<uint32_t>(sp[1]);
    uint32_t len = static_cast<uint32_t>(sp[2]);
    CallContext* c = ctx_for(rt);
    if (!c || !c->sink || c->began) return m3Err_none;
    std::string_view ctype("application/json");
    if (len > 0 && len < 128 && guest_range_ok(mem, off, len)) {
        ctype = std::string_view(static_cast<const char*>(mem) + off, len);
    }
    begin_response(c, status, ctype);
    return m3Err_none;
}

static const void* raw_resp_header(IM3Runtime rt, IM3ImportContext, uint64_t* sp, void* mem) {
    uint32_t noff = static_cast<uint32_t>(sp[0]);
    uint32_t nlen = static_cast<uint32_t>(sp[1]);
    uint32_t voff = static_cast<uint32_t>(sp[2]);
    uint32_t vlen = static_cast<uint32_t>(sp[3]);
    CallContext* c = ctx_for(rt);
    if (!c || !c->sink || c->ended) return m3Err_none;
    if (nlen == 0 || nlen > 64 || vlen > K32_MAX_HEADER_BYTES) return m3Err_none;
    if (!guest_range_ok(mem, noff, nlen) || !guest_range_ok(mem, voff, vlen)) return m3Err_none;
    std::string_view name(static_cast<const char*>(mem) + noff, nlen);
    std::string_view value(static_cast<const char*>(mem) + voff, vlen);
    if (name.find_first_of("\r\n:") != std::string_view::npos || value.find_first_of("\r\n") != std::string_view::npos) return m3Err_none;
    if (c->began) {
        if (!value.empty()) c->sink->header(name, value);
        return m3Err_none;
    }
    // Kept for k32_resp_begin or k32_resp_asset; an empty value withdraws
    // the headers of that name set earlier (names compare without case)
    auto same = [&](const std::string& n) {
        if (n.size() != name.size()) return false;
        for (size_t i = 0; i < n.size(); ++i) {
            if (std::tolower(static_cast<unsigned char>(n[i])) != std::tolower(static_cast<unsigned char>(name[i]))) return false;
        }
        return true;
    };
    if (value.empty()) {
        c->pending_headers.erase(std::remove_if(c->pending_headers.begin(), c->pending_headers.end(),
                                                [&](const std::pair<std::string, std::string>& h) { return same(h.first); }),
                                 c->pending_headers.end());
    } else if (c->pending_headers.size() < kMaxPendingHeaders) {
        c->pending_headers.emplace_back(std::string(name), std::string(value));
    }
    return m3Err_none;
}

static const void* raw_resp_write(IM3Runtime rt, IM3ImportContext, uint64_t* sp, void* mem) {
    uint32_t off = static_cast<uint32_t>(sp[1]);
    uint32_t len = static_cast<uint32_t>(sp[2]);
    CallContext* c = ctx_for(rt);
    if (!c || !c->sink || !c->began || c->ended) {
        *reinterpret_cast<int32_t*>(sp) = K32_ERR_INVAL;
        return m3Err_none;
    }
    if (c->write_failed) {
        *reinterpret_cast<int32_t*>(sp) = hal::HAL_ERR_IO;
        return m3Err_none;
    }
    if (!guest_range_ok(mem, off, len)) {
        c->write_failed = true;
        *reinterpret_cast<int32_t*>(sp) = hal::HAL_ERR_FAULT;
        return m3Err_none;
    }
    if (len == 0) {
        *reinterpret_cast<int32_t*>(sp) = 0;
        return m3Err_none;
    }
    bool ok = c->sink->write(static_cast<const uint8_t*>(mem) + off, len);
    if (!ok) c->write_failed = true;
    *reinterpret_cast<int32_t*>(sp) = ok ? static_cast<int32_t>(len) : hal::HAL_ERR_IO;
    return m3Err_none;
}

static const void* raw_resp_end(IM3Runtime rt, IM3ImportContext, uint64_t*, void*) {
    CallContext* c = ctx_for(rt);
    if (!c || !c->sink || !c->began || c->ended) return m3Err_none;
    c->ended = true;
    if (!c->write_failed) c->sink->end();
    return m3Err_none;
}

// k32_event_emit (up to K32_MAX_EVENT_BYTES) and k32_publish (up to
// K32_MAX_MESSAGE_BYTES)
static const void* publish_import(IM3Runtime rt, IM3ImportContext ictx, uint64_t* sp, void* mem, size_t max_len) {
    uint32_t toff = static_cast<uint32_t>(sp[1]);
    uint32_t tlen = static_cast<uint32_t>(sp[2]);
    uint32_t doff = static_cast<uint32_t>(sp[3]);
    uint32_t dlen = static_cast<uint32_t>(sp[4]);
    const std::string& pod_id = pod_for(rt, ictx);
    if (!check_app_perm(rt, pod_id, hal::PeripheralType::IPC, 0, hal::AccessMode::Write)) {
        *reinterpret_cast<int32_t*>(sp) = hal::HAL_ERR_PERM;
        return m3Err_none;
    }
    if (tlen == 0 || tlen > 64 || dlen > max_len || !guest_range_ok(mem, toff, tlen) || !guest_range_ok(mem, doff, dlen)) {
        *reinterpret_cast<int32_t*>(sp) = K32_ERR_INVAL;
        return m3Err_none;
    }
    std::string_view topic(static_cast<const char*>(mem) + toff, tlen);
    int32_t res = hal::HAL_ERR_IO;
    if (s_hooks.event_emit) {
        res = s_hooks.event_emit(pod_id, topic, static_cast<const uint8_t*>(mem) + doff, dlen);
    }
    *reinterpret_cast<int32_t*>(sp) = res;
    return m3Err_none;
}

static const void* raw_event_emit(IM3Runtime rt, IM3ImportContext ictx, uint64_t* sp, void* mem) {
    return publish_import(rt, ictx, sp, mem, K32_MAX_EVENT_BYTES);
}

static const void* raw_publish(IM3Runtime rt, IM3ImportContext ictx, uint64_t* sp, void* mem) {
    return publish_import(rt, ictx, sp, mem, K32_MAX_MESSAGE_BYTES);
}

static const void* raw_time_ms(IM3Runtime rt, IM3ImportContext, uint64_t* sp, void*) {
    *reinterpret_cast<int64_t*>(sp) = static_cast<int64_t>(osal::System::get_uptime_ms()) + pod_clock_offset_ms(rt);
    return m3Err_none;
}

static const void* raw_unix_time_ms(IM3Runtime, IM3ImportContext, uint64_t* sp, void*) {
    *reinterpret_cast<int64_t*>(sp) = static_cast<int64_t>(osal::System::get_unix_time_ms());
    return m3Err_none;
}

static const void* raw_log(IM3Runtime rt, IM3ImportContext ictx, uint64_t* sp, void* mem) {
    uint32_t off = static_cast<uint32_t>(sp[0]);
    uint32_t len = static_cast<uint32_t>(sp[1]);
    if (len > 512 || !guest_range_ok(mem, off, len)) return m3Err_none;
    const std::string& pod_id = pod_for(rt, ictx);
    std::string_view text(static_cast<const char*>(mem) + off, len);
    while (!text.empty() && (text.back() == '\n' || text.back() == '\r')) text.remove_suffix(1);
    printf("[POD %s] %.*s\n", pod_id.c_str(), static_cast<int>(text.size()), text.data());
    // The pod's log ring is what `kubectl logs` serves. A line that finds no
    // memory is dropped: an exception must not leave through wasm3's C frames.
    try {
        PodLogStore::runtime().append(pod_id, text);
    } catch (...) {
    }
    return m3Err_none;
}

static const void* raw_random(IM3Runtime, IM3ImportContext, uint64_t* sp, void*) {
    uint32_t v = s_hooks.random ? s_hooks.random() : static_cast<uint32_t>(osal::System::get_uptime_ms() * 2654435761u);
    *reinterpret_cast<uint32_t*>(sp) = v;
    return m3Err_none;
}

static const void* raw_env_get(IM3Runtime rt, IM3ImportContext ictx, uint64_t* sp, void* mem) {
    uint32_t koff = static_cast<uint32_t>(sp[1]);
    uint32_t klen = static_cast<uint32_t>(sp[2]);
    uint32_t ooff = static_cast<uint32_t>(sp[3]);
    uint32_t ocap = static_cast<uint32_t>(sp[4]);
    if (klen == 0 || klen > 64 || !guest_range_ok(mem, koff, klen) || !guest_range_ok(mem, ooff, ocap)) {
        *reinterpret_cast<int32_t*>(sp) = hal::HAL_ERR_FAULT;
        return m3Err_none;
    }
    const std::string& pod_id = pod_for(rt, ictx);
    std::string value;
    int32_t n = AppPodHost::instance().env_get(pod_id, std::string_view(static_cast<const char*>(mem) + koff, klen), value);
    if (n < 0) {
        *reinterpret_cast<int32_t*>(sp) = -1;
        return m3Err_none;
    }
    size_t copy = value.size() < ocap ? value.size() : ocap;
    if (copy > 0) std::memcpy(static_cast<uint8_t*>(mem) + ooff, value.data(), copy);
    if (copy < ocap) static_cast<uint8_t*>(mem)[ooff + copy] = 0;
    *reinterpret_cast<int32_t*>(sp) = static_cast<int32_t>(value.size());
    return m3Err_none;
}

static const void* raw_mem_stats(IM3Runtime rt, IM3ImportContext, uint64_t* sp, void* mem) {
    uint32_t uoff = static_cast<uint32_t>(sp[1]);
    uint32_t loff = static_cast<uint32_t>(sp[2]);
    if (!guest_range_ok(mem, uoff, 4) || !guest_range_ok(mem, loff, 4)) {
        *reinterpret_cast<int32_t*>(sp) = hal::HAL_ERR_FAULT;
        return m3Err_none;
    }
    uint32_t used = static_cast<uint32_t>(m3_GetMemorySizeAt(mem));
    uint64_t limit = rt ? rt->memoryBytesLimit : 0;
    std::memcpy(static_cast<uint8_t*>(mem) + uoff, &used, 4);
    uint32_t lim32 = static_cast<uint32_t>(limit);
    std::memcpy(static_cast<uint8_t*>(mem) + loff, &lim32, 4);
    *reinterpret_cast<int32_t*>(sp) = 0;
    return m3Err_none;
}

// k32_resp_asset(path, path_len, status) -> 0 or K32_ERR_*
static const void* raw_resp_asset(IM3Runtime rt, IM3ImportContext ictx, uint64_t* sp, void* mem) {
    uint32_t off = static_cast<uint32_t>(sp[1]);
    uint32_t len = static_cast<uint32_t>(sp[2]);
    uint32_t status = static_cast<uint32_t>(sp[3]);
    int32_t& ret = *reinterpret_cast<int32_t*>(sp);
    CallContext* c = ctx_for(rt);
    if (!c || !c->sink || c->began) { ret = K32_ERR_INVAL; return m3Err_none; }   // only as the whole response
    if (len == 0 || len > K32_FS_MAX_PATH || !guest_range_ok(mem, off, len)) {
        ret = (len > K32_FS_MAX_PATH) ? K32_ERR_NAMETOOLONG : K32_ERR_INVAL;
        return m3Err_none;
    }
    if (status == 0) status = 200;
    if (status < 100 || status > 599) { ret = K32_ERR_INVAL; return m3Err_none; }
    AppAssetSource src = AppPodHost::instance().assets(pod_for(rt, ictx));
    if (src.empty()) { ret = K32_ERR_NOENT; return m3Err_none; }
    // The sink is driven directly: the CallContext only records that the
    // response is complete
    ret = send_bundle_file(src, std::string_view(static_cast<const char*>(mem) + off, len), static_cast<int>(status), c->accepts_gzip,
                           c->pending_headers, *c->sink);
    if (ret == 0) {
        c->pending_headers.clear();
        c->began = true;
        c->ended = true;
        c->status = static_cast<int>(status);
    }
    return m3Err_none;
}

// k32_http_call(method, method_len, url, url_len, headers, headers_len, body,
//               body_len, resp, resp_cap, resp_len_ptr, timeout_ms) -> status or K32_ERR_*
static const void* raw_http_call(IM3Runtime rt, IM3ImportContext ictx, uint64_t* sp, void* mem) {
    uint32_t a[12];
    for (int i = 0; i < 12; ++i) a[i] = static_cast<uint32_t>(sp[i + 1]);
    int32_t& ret = *reinterpret_cast<int32_t*>(sp);
    const std::string& pod_id = pod_for(rt, ictx);
    set_http_status(rt, 0);
    if (!check_app_perm(rt, pod_id, hal::PeripheralType::ServiceCall, 0, hal::AccessMode::ReadWrite)) {
        ret = K32_ERR_PERM;
        return m3Err_none;
    }
    const uint32_t mlen = a[1], ulen = a[3], hlen = a[5], blen = a[7], rcap = a[9];
    if (mlen == 0 || mlen > 16 || ulen == 0 || ulen > 512 || hlen > 2048 || blen > K32_MAX_REQUEST_BYTES ||
        !guest_range_ok(mem, a[0], mlen) || !guest_range_ok(mem, a[2], ulen) || !guest_range_ok(mem, a[4], hlen) ||
        !guest_range_ok(mem, a[6], blen) || !guest_range_ok(mem, a[8], rcap) || !guest_range_ok(mem, a[10], 4)) {
        ret = K32_ERR_FAULT;
        return m3Err_none;
    }
    if (!s_hooks.service_call) { ret = K32_ERR_IO; return m3Err_none; }
    const char* base = static_cast<const char*>(mem);
    CallContext* c = ctx_for(rt);
    // The caller is suspended in this call, so its memory cannot move or grow
    BufferResponseSink sink(static_cast<uint8_t*>(mem) + a[8], rcap);
    // An exception must not unwind through the interpreter's C frames (that
    // ends the node in std::terminate): a heap that runs out fails the call
    int32_t rc;
    try {
        std::string chain = c ? c->chain : pod_id;   // k32_init / k32_tick: the pod alone
        ServiceCallRequest req;
        req.caller_pod = pod_id;
        req.method = std::string_view(base + a[0], mlen);
        req.url = std::string_view(base + a[2], ulen);
        req.headers = std::string_view(base + a[4], hlen);
        req.body = std::string_view(base + a[6], blen);
        req.call_chain = chain;
        req.timeout_ms = a[11] ? (a[11] > 60000 ? 60000 : a[11]) : 5000;
        req.caller_runtime = rt;
        rc = s_hooks.service_call(req, sink);
    } catch (const std::bad_alloc&) {
        rc = K32_ERR_NOMEM;
    } catch (const std::exception&) {
        rc = K32_ERR_IO;
    }
    if (rc >= 0 && sink.overflow()) rc = K32_ERR_TOOBIG;
    set_http_status(rt, sink.status());
    uint32_t copied = static_cast<uint32_t>(sink.copied());
    std::memcpy(static_cast<uint8_t*>(mem) + a[10], &copied, 4);
    ret = rc;
    if (runtime_stop_requested(rt)) return m3Err_trapInterrupted;   // being stopped: end the guest here
    return m3Err_none;
}

// k32_http_status() -> the status of the answer to the pod's last
// k32_http_call (also when its body did not fit), 0 when none arrived
static const void* raw_http_status(IM3Runtime rt, IM3ImportContext, uint64_t* sp, void*) {
    if (HostRuntimeContext* hctx = app_host_ctx_of(rt)) {
        *reinterpret_cast<int32_t*>(sp) = hctx->last_http_status;
        return m3Err_none;
    }
    if (s_fallback_ctx_count.load(std::memory_order_acquire) == 0) {
        *reinterpret_cast<int32_t*>(sp) = 0;
        return m3Err_none;
    }
    std::lock_guard<std::mutex> lock(s_ctx_mutex);
    auto it = s_http_status_by_runtime.find(rt);
    *reinterpret_cast<int32_t*>(sp) = it != s_http_status_by_runtime.end() ? it->second : 0;
    return m3Err_none;
}

// Hardware imports -------------------------------------------------------------
static const void* raw_display_text(IM3Runtime rt, IM3ImportContext ictx, uint64_t* sp, void* mem) {
    int32_t x = static_cast<int32_t>(sp[1]);
    int32_t y = static_cast<int32_t>(sp[2]);
    uint32_t off = static_cast<uint32_t>(sp[3]);
    uint32_t len = static_cast<uint32_t>(sp[4]);
    uint32_t fg = static_cast<uint32_t>(sp[5]);
    uint32_t bg = static_cast<uint32_t>(sp[6]);
    const std::string& pod_id = pod_for(rt, ictx);
    if (!check_app_perm(rt, pod_id, hal::PeripheralType::Display, 0, hal::AccessMode::Write)) {
        *reinterpret_cast<int32_t*>(sp) = hal::HAL_ERR_PERM;
        return m3Err_none;
    }
    if (len > 64 || !guest_range_ok(mem, off, len)) {
        *reinterpret_cast<int32_t*>(sp) = hal::HAL_ERR_FAULT;
        return m3Err_none;
    }
    int32_t r = s_hooks.display_text ? s_hooks.display_text(x, y, static_cast<const char*>(mem) + off, len, fg, bg) : hal::HAL_ERR_NODEV;
    *reinterpret_cast<int32_t*>(sp) = r;
    return m3Err_none;
}

static const void* raw_display_rect(IM3Runtime rt, IM3ImportContext ictx, uint64_t* sp, void*) {
    const std::string& pod_id = pod_for(rt, ictx);
    if (!check_app_perm(rt, pod_id, hal::PeripheralType::Display, 0, hal::AccessMode::Write)) {
        *reinterpret_cast<int32_t*>(sp) = hal::HAL_ERR_PERM;
        return m3Err_none;
    }
    int32_t r = s_hooks.display_rect
        ? s_hooks.display_rect(static_cast<int32_t>(sp[1]), static_cast<int32_t>(sp[2]), static_cast<int32_t>(sp[3]), static_cast<int32_t>(sp[4]), static_cast<uint32_t>(sp[5]))
        : hal::HAL_ERR_NODEV;
    *reinterpret_cast<int32_t*>(sp) = r;
    return m3Err_none;
}

static const void* raw_display_bar(IM3Runtime rt, IM3ImportContext ictx, uint64_t* sp, void*) {
    const std::string& pod_id = pod_for(rt, ictx);
    if (!check_app_perm(rt, pod_id, hal::PeripheralType::Display, 0, hal::AccessMode::Write)) {
        *reinterpret_cast<int32_t*>(sp) = hal::HAL_ERR_PERM;
        return m3Err_none;
    }
    int32_t r = s_hooks.display_bar
        ? s_hooks.display_bar(static_cast<int32_t>(sp[1]), static_cast<int32_t>(sp[2]), static_cast<int32_t>(sp[3]), static_cast<int32_t>(sp[4]),
                              static_cast<uint32_t>(sp[5]), static_cast<uint32_t>(sp[6]), static_cast<uint32_t>(sp[7]))
        : hal::HAL_ERR_NODEV;
    *reinterpret_cast<int32_t*>(sp) = r;
    return m3Err_none;
}

// k32_display_blit(x, y, w, h, pixels): w x h RGB565 pixels from the pod's memory
constexpr int32_t kBlitMaxSide = 1024;
static const void* raw_display_blit(IM3Runtime rt, IM3ImportContext ictx, uint64_t* sp, void* mem) {
    const int32_t x = static_cast<int32_t>(sp[1]), y = static_cast<int32_t>(sp[2]), w = static_cast<int32_t>(sp[3]), h = static_cast<int32_t>(sp[4]);
    const uint32_t off = static_cast<uint32_t>(sp[5]);
    const std::string& pod_id = pod_for(rt, ictx);
    if (!check_app_perm(rt, pod_id, hal::PeripheralType::Display, 0, hal::AccessMode::Write)) {
        *reinterpret_cast<int32_t*>(sp) = hal::HAL_ERR_PERM;
        return m3Err_none;
    }
    if (w <= 0 || h <= 0 || w > kBlitMaxSide || h > kBlitMaxSide) {
        *reinterpret_cast<int32_t*>(sp) = K32_ERR_INVAL;
        return m3Err_none;
    }
    if (!guest_range_ok(mem, off, static_cast<uint32_t>(w) * static_cast<uint32_t>(h) * 2u)) {
        *reinterpret_cast<int32_t*>(sp) = hal::HAL_ERR_FAULT;
        return m3Err_none;
    }
    const uint16_t* px = reinterpret_cast<const uint16_t*>(static_cast<const uint8_t*>(mem) + off);
    *reinterpret_cast<int32_t*>(sp) = s_hooks.display_blit ? s_hooks.display_blit(x, y, w, h, px) : hal::HAL_ERR_NODEV;
    return m3Err_none;
}

// k32_display_blit_pal(x, y, w, h, idx, pal): w x h palette indices through 256 RGB565 entries,
// converted in bands of up to kBlitPalRows rows while capping the stack buffer to 4 KiB
constexpr int32_t kBlitPalRows = 8;
constexpr int32_t kBlitPalMaxPixels = 2048;
static const void* raw_display_blit_pal(IM3Runtime rt, IM3ImportContext ictx, uint64_t* sp, void* mem) {
    const int32_t x = static_cast<int32_t>(sp[1]), y = static_cast<int32_t>(sp[2]), w = static_cast<int32_t>(sp[3]), h = static_cast<int32_t>(sp[4]);
    const uint32_t idx = static_cast<uint32_t>(sp[5]), pal = static_cast<uint32_t>(sp[6]);
    const std::string& pod_id = pod_for(rt, ictx);
    if (!check_app_perm(rt, pod_id, hal::PeripheralType::Display, 0, hal::AccessMode::Write)) {
        *reinterpret_cast<int32_t*>(sp) = hal::HAL_ERR_PERM;
        return m3Err_none;
    }
    if (w <= 0 || h <= 0 || w > kBlitMaxSide || h > kBlitMaxSide) {
        *reinterpret_cast<int32_t*>(sp) = K32_ERR_INVAL;
        return m3Err_none;
    }
    if (!guest_range_ok(mem, idx, static_cast<uint32_t>(w) * static_cast<uint32_t>(h)) || !guest_range_ok(mem, pal, 512)) {
        *reinterpret_cast<int32_t*>(sp) = hal::HAL_ERR_FAULT;
        return m3Err_none;
    }
    if (!s_hooks.display_blit) {
        *reinterpret_cast<int32_t*>(sp) = hal::HAL_ERR_NODEV;
        return m3Err_none;
    }
    const uint8_t* src = static_cast<const uint8_t*>(mem) + idx;
    uint16_t palette[256];
    std::memcpy(palette, static_cast<const uint8_t*>(mem) + pal, sizeof palette);
    uint16_t band[kBlitPalMaxPixels];
    const int32_t rows_per_band = std::clamp<int32_t>(kBlitPalMaxPixels / w, 1, kBlitPalRows);
    int32_t rc = 0;
    for (int32_t row = 0; row < h && rc == 0; row += rows_per_band) {
        const int32_t rows = h - row < rows_per_band ? h - row : rows_per_band;
        const uint8_t* s = src + static_cast<size_t>(row) * w;
        for (int32_t i = 0; i < rows * w; i++) band[i] = palette[s[i]];
        rc = s_hooks.display_blit(x, y + row, w, rows, band);
    }
    *reinterpret_cast<int32_t*>(sp) = rc;
    return m3Err_none;
}

static const void* raw_key_read(IM3Runtime rt, IM3ImportContext ictx, uint64_t* sp, void*) {
    const std::string& pod_id = pod_for(rt, ictx);
    if (!check_app_perm(rt, pod_id, hal::PeripheralType::Keyboard, 0, hal::AccessMode::Read)) {
        *reinterpret_cast<int32_t*>(sp) = hal::HAL_ERR_PERM;
        return m3Err_none;
    }
    int32_t key = s_hooks.key_read ? s_hooks.key_read() : hal::HAL_ERR_NODEV;
    *reinterpret_cast<int32_t*>(sp) = key;
    return m3Err_none;
}

static const void* raw_tone(IM3Runtime rt, IM3ImportContext ictx, uint64_t* sp, void*) {
    const std::string& pod_id = pod_for(rt, ictx);
    if (!check_app_perm(rt, pod_id, hal::PeripheralType::Speaker, 0, hal::AccessMode::Write)) {
        *reinterpret_cast<int32_t*>(sp) = hal::HAL_ERR_PERM;
        return m3Err_none;
    }
    uint32_t freq = static_cast<uint32_t>(sp[1]);
    uint32_t ms = static_cast<uint32_t>(sp[2]);
    uint32_t vol = static_cast<uint32_t>(sp[3]);
    if (runtime_stop_requested(rt)) return m3Err_trapInterrupted;   // being stopped: end here, no new sound
    if (ms > 2000) ms = 2000;
    if (vol > 100) vol = 100;
    *reinterpret_cast<int32_t*>(sp) = s_hooks.tone ? s_hooks.tone(freq, ms, vol) : hal::HAL_ERR_NODEV;
    return m3Err_none;
}

// k32_audio_play(samples, count, sample_rate, volume_pct) -> count or K32_ERR_*
static const void* raw_audio_play(IM3Runtime rt, IM3ImportContext ictx, uint64_t* sp, void* mem) {
    const std::string& pod_id = pod_for(rt, ictx);
    if (!check_app_perm(rt, pod_id, hal::PeripheralType::Speaker, 0, hal::AccessMode::Write)) {
        *reinterpret_cast<int32_t*>(sp) = hal::HAL_ERR_PERM;
        return m3Err_none;
    }
    const uint32_t off = static_cast<uint32_t>(sp[1]), count = static_cast<uint32_t>(sp[2]);
    const uint32_t rate = static_cast<uint32_t>(sp[3]), vol = static_cast<uint32_t>(sp[4]);
    if (count > 48000 || !guest_range_ok(mem, off, count * 2)) {
        *reinterpret_cast<int32_t*>(sp) = K32_ERR_FAULT;
        return m3Err_none;
    }
    if (runtime_stop_requested(rt)) return m3Err_trapInterrupted;   // being stopped: end here, no new sound
    *reinterpret_cast<int32_t*>(sp) = s_hooks.audio_play
        ? s_hooks.audio_play(reinterpret_cast<const int16_t*>(static_cast<uint8_t*>(mem) + off), count, rate, vol)
        : hal::HAL_ERR_NODEV;
    return m3Err_none;
}

// k32_display_info(width, height, format) -> K32_OK or K32_ERR_*
static const void* raw_display_info(IM3Runtime rt, IM3ImportContext ictx, uint64_t* sp, void* mem) {
    int32_t& ret = *reinterpret_cast<int32_t*>(sp);
    const uint32_t w_off = static_cast<uint32_t>(sp[1]), h_off = static_cast<uint32_t>(sp[2]), f_off = static_cast<uint32_t>(sp[3]);
    const std::string& pod_id = pod_for(rt, ictx);
    if (!check_app_perm(rt, pod_id, hal::PeripheralType::Display, 0, hal::AccessMode::Read)) {
        ret = hal::HAL_ERR_PERM;
        return m3Err_none;
    }
    if (!guest_range_ok(mem, w_off, 4) || !guest_range_ok(mem, h_off, 4) || !guest_range_ok(mem, f_off, 4)) {
        ret = hal::HAL_ERR_FAULT;
        return m3Err_none;
    }
    hal::DisplayInfo info;
    const int32_t rc = s_hooks.display_info ? s_hooks.display_info(info) : hal::HAL_ERR_NODEV;
    if (rc != 0) {
        ret = rc;
        return m3Err_none;
    }
    std::memcpy(static_cast<uint8_t*>(mem) + w_off, &info.width, 4);
    std::memcpy(static_cast<uint8_t*>(mem) + h_off, &info.height, 4);
    std::memcpy(static_cast<uint8_t*>(mem) + f_off, &info.format, 4);
    ret = hal::HAL_OK;
    return m3Err_none;
}

// k32_touch_read(points, max_points) -> points touching now, or K32_ERR_*
static const void* raw_touch_read(IM3Runtime rt, IM3ImportContext ictx, uint64_t* sp, void* mem) {
    int32_t& ret = *reinterpret_cast<int32_t*>(sp);
    const uint32_t off = static_cast<uint32_t>(sp[1]);
    uint32_t max = static_cast<uint32_t>(sp[2]);
    const std::string& pod_id = pod_for(rt, ictx);
    if (!check_app_perm(rt, pod_id, hal::PeripheralType::Touch, 0, hal::AccessMode::Read)) {
        ret = hal::HAL_ERR_PERM;
        return m3Err_none;
    }
    if (max > 10) max = 10;
    if (!guest_range_ok(mem, off, max * sizeof(hal::TouchPoint))) {
        ret = hal::HAL_ERR_FAULT;
        return m3Err_none;
    }
    hal::TouchPoint points[10];
    int32_t n = s_hooks.touch_read ? s_hooks.touch_read(points, max) : hal::HAL_ERR_NODEV;
    if (n > 0) std::memcpy(static_cast<uint8_t*>(mem) + off, points, static_cast<size_t>(n) * sizeof(hal::TouchPoint));
    ret = n;
    return m3Err_none;
}

// k32_led_set(index, rgb) -> K32_OK or K32_ERR_*
static const void* raw_led_set(IM3Runtime rt, IM3ImportContext ictx, uint64_t* sp, void*) {
    int32_t& ret = *reinterpret_cast<int32_t*>(sp);
    const std::string& pod_id = pod_for(rt, ictx);
    if (!check_app_perm(rt, pod_id, hal::PeripheralType::Led, 0, hal::AccessMode::Write)) {
        ret = hal::HAL_ERR_PERM;
        return m3Err_none;
    }
    const uint32_t index = static_cast<uint32_t>(sp[1]);
    const uint32_t rgb = static_cast<uint32_t>(sp[2]) & 0xFFFFFFu;
    ret = s_hooks.led_set ? s_hooks.led_set(index, rgb) : hal::HAL_ERR_NODEV;
    return m3Err_none;
}

// k32_qr_scan(out, out_cap, timeout_ms) -> byte length or K32_ERR_*
static const void* raw_qr_scan(IM3Runtime rt, IM3ImportContext ictx, uint64_t* sp, void* mem) {
    int32_t& ret = *reinterpret_cast<int32_t*>(sp);
    const std::string& pod_id = pod_for(rt, ictx);
    if (!check_app_perm(rt, pod_id, hal::PeripheralType::QrScanner, 0, hal::AccessMode::Read)) {
        ret = hal::HAL_ERR_PERM;
        return m3Err_none;
    }
    const uint32_t off = static_cast<uint32_t>(sp[1]);
    uint32_t cap = static_cast<uint32_t>(sp[2]);
    uint32_t timeout_ms = static_cast<uint32_t>(sp[3]);
    if (cap == 0) {
        ret = K32_ERR_INVAL;
        return m3Err_none;
    }
    if (cap > 512) cap = 512;
    if (timeout_ms > 5000) timeout_ms = 5000;
    if (!guest_range_ok(mem, off, cap)) {
        ret = K32_ERR_FAULT;
        return m3Err_none;
    }
    if (runtime_stop_requested(rt)) return m3Err_trapInterrupted;
    ret = s_hooks.qr_scan
        ? s_hooks.qr_scan(static_cast<char*>(mem) + off, cap, timeout_ms)
        : hal::HAL_ERR_NODEV;
    return m3Err_none;
}

// k32_need(resources, len) -> K32_OK, K32_NEED_MOVING or K32_ERR_*
static const void* raw_need(IM3Runtime rt, IM3ImportContext ictx, uint64_t* sp, void* mem) {
    const uint32_t off = static_cast<uint32_t>(sp[1]), len = static_cast<uint32_t>(sp[2]);
    *reinterpret_cast<int32_t*>(sp) = guest_range_ok(mem, off, len)
        ? AppPodHost::instance().need(pod_for(rt, ictx), std::string_view(static_cast<const char*>(mem) + off, len))
        : K32_ERR_FAULT;
    return m3Err_none;
}

// k32_mic_read(out, max_samples, timeout_ms) -> samples or K32_ERR_*
static const void* raw_mic_read(IM3Runtime rt, IM3ImportContext ictx, uint64_t* sp, void* mem) {
    const std::string& pod_id = pod_for(rt, ictx);
    if (!check_app_perm(rt, pod_id, hal::PeripheralType::Microphone, 0, hal::AccessMode::Read)) {
        *reinterpret_cast<int32_t*>(sp) = hal::HAL_ERR_PERM;
        return m3Err_none;
    }
    const uint32_t off = static_cast<uint32_t>(sp[1]);
    uint32_t max = static_cast<uint32_t>(sp[2]);
    const uint32_t timeout = static_cast<uint32_t>(sp[3]);
    if (max > 16000) max = 16000;
    if (!guest_range_ok(mem, off, max * 2)) {
        *reinterpret_cast<int32_t*>(sp) = K32_ERR_FAULT;
        return m3Err_none;
    }
    if (runtime_stop_requested(rt)) return m3Err_trapInterrupted;
    *reinterpret_cast<int32_t*>(sp) = s_hooks.mic_read
        ? s_hooks.mic_read(reinterpret_cast<int16_t*>(static_cast<uint8_t*>(mem) + off), max, timeout)
        : hal::HAL_ERR_NODEV;
    return m3Err_none;
}

// Pod storage imports ----------------------------------------------------------
// Permission is checked inside PodFs on every call; these only marshal guest
// memory. Guest pointers are validated against linear memory before use.
static const void* raw_fs_open(IM3Runtime rt, IM3ImportContext ictx, uint64_t* sp, void* mem) {
    uint32_t off = static_cast<uint32_t>(sp[1]);
    uint32_t len = static_cast<uint32_t>(sp[2]);
    uint32_t flags = static_cast<uint32_t>(sp[3]);
    if (len > K32_FS_MAX_PATH || !guest_range_ok(mem, off, len)) {
        *reinterpret_cast<int32_t*>(sp) = (len > K32_FS_MAX_PATH) ? K32_ERR_NAMETOOLONG : K32_ERR_FAULT;
        return m3Err_none;
    }
    const std::string& pod_id = pod_for(rt, ictx);
    *reinterpret_cast<int32_t*>(sp) = PodFs::instance().open(pod_id, std::string_view(static_cast<const char*>(mem) + off, len), flags);
    return m3Err_none;
}

static const void* raw_fs_read(IM3Runtime rt, IM3ImportContext ictx, uint64_t* sp, void* mem) {
    int32_t fd = static_cast<int32_t>(sp[1]);
    uint32_t off = static_cast<uint32_t>(sp[2]);
    uint32_t len = static_cast<uint32_t>(sp[3]);
    if (len > K32_FS_MAX_IO) len = K32_FS_MAX_IO;
    if (!guest_range_ok(mem, off, len)) {
        *reinterpret_cast<int32_t*>(sp) = K32_ERR_FAULT;
        return m3Err_none;
    }
    const std::string& pod_id = pod_for(rt, ictx);
    *reinterpret_cast<int32_t*>(sp) = PodFs::instance().read(pod_id, fd, static_cast<uint8_t*>(mem) + off, len);
    return m3Err_none;
}

static const void* raw_fs_write(IM3Runtime rt, IM3ImportContext ictx, uint64_t* sp, void* mem) {
    int32_t fd = static_cast<int32_t>(sp[1]);
    uint32_t off = static_cast<uint32_t>(sp[2]);
    uint32_t len = static_cast<uint32_t>(sp[3]);
    if (len > K32_FS_MAX_IO) len = K32_FS_MAX_IO;
    if (!guest_range_ok(mem, off, len)) {
        *reinterpret_cast<int32_t*>(sp) = K32_ERR_FAULT;
        return m3Err_none;
    }
    const std::string& pod_id = pod_for(rt, ictx);
    *reinterpret_cast<int32_t*>(sp) = PodFs::instance().write(pod_id, fd, static_cast<const uint8_t*>(mem) + off, len);
    return m3Err_none;
}

static const void* raw_fs_close(IM3Runtime rt, IM3ImportContext ictx, uint64_t* sp, void*) {
    int32_t fd = static_cast<int32_t>(sp[1]);
    const std::string& pod_id = pod_for(rt, ictx);
    *reinterpret_cast<int32_t*>(sp) = PodFs::instance().close(pod_id, fd);
    return m3Err_none;
}

static const void* raw_fs_size(IM3Runtime rt, IM3ImportContext ictx, uint64_t* sp, void*) {
    int32_t fd = static_cast<int32_t>(sp[1]);
    const std::string& pod_id = pod_for(rt, ictx);
    *reinterpret_cast<int32_t*>(sp) = PodFs::instance().size(pod_id, fd);
    return m3Err_none;
}

static const void* raw_fs_list(IM3Runtime rt, IM3ImportContext ictx, uint64_t* sp, void* mem) {
    uint32_t doff = static_cast<uint32_t>(sp[1]);
    uint32_t dlen = static_cast<uint32_t>(sp[2]);
    uint32_t ooff = static_cast<uint32_t>(sp[3]);
    uint32_t ocap = static_cast<uint32_t>(sp[4]);
    if (ocap > K32_FS_MAX_IO) ocap = K32_FS_MAX_IO;
    if (dlen > K32_FS_MAX_PATH || !guest_range_ok(mem, doff, dlen) || !guest_range_ok(mem, ooff, ocap)) {
        *reinterpret_cast<int32_t*>(sp) = (dlen > K32_FS_MAX_PATH) ? K32_ERR_NAMETOOLONG : K32_ERR_FAULT;
        return m3Err_none;
    }
    const std::string& pod_id = pod_for(rt, ictx);
    *reinterpret_cast<int32_t*>(sp) = PodFs::instance().list(pod_id, std::string_view(static_cast<const char*>(mem) + doff, dlen),
                                                             static_cast<char*>(mem) + ooff, ocap);
    return m3Err_none;
}

static const void* raw_fs_remove(IM3Runtime rt, IM3ImportContext ictx, uint64_t* sp, void* mem) {
    uint32_t off = static_cast<uint32_t>(sp[1]);
    uint32_t len = static_cast<uint32_t>(sp[2]);
    if (len > K32_FS_MAX_PATH || !guest_range_ok(mem, off, len)) {
        *reinterpret_cast<int32_t*>(sp) = (len > K32_FS_MAX_PATH) ? K32_ERR_NAMETOOLONG : K32_ERR_FAULT;
        return m3Err_none;
    }
    const std::string& pod_id = pod_for(rt, ictx);
    *reinterpret_cast<int32_t*>(sp) = PodFs::instance().remove(pod_id, std::string_view(static_cast<const char*>(mem) + off, len));
    return m3Err_none;
}

void unlink_app_host_functions(IM3Runtime runtime) {
    if (HostRuntimeContext* hctx = app_host_ctx_of(runtime)) {
        hctx->reset_transient();
        if (s_fallback_ctx_count.load(std::memory_order_acquire) == 0) return;
    }
    if (s_clock_count.load(std::memory_order_acquire)) set_pod_clock_offset(runtime, 0);
    if (s_fallback_ctx_count.load(std::memory_order_acquire) == 0) return;
    std::lock_guard<std::mutex> lock(s_ctx_mutex);
    s_ctx_by_runtime.erase(runtime);
    s_pod_by_runtime.erase(runtime);
    s_http_status_by_runtime.erase(runtime);
    s_fallback_ctx_count.store(s_ctx_by_runtime.size() + s_pod_by_runtime.size() + s_http_status_by_runtime.size(), std::memory_order_release);
}

void link_app_host_functions(IM3Module module, const std::string& pod_id) {
    if (!module) return;
    IM3Runtime rt = m3_GetModuleRuntime(module);
    if (rt && !rt->userdata) {
        std::lock_guard<std::mutex> lock(s_ctx_mutex);
        s_pod_by_runtime[rt] = pod_id;
        s_fallback_ctx_count.store(s_ctx_by_runtime.size() + s_pod_by_runtime.size() + s_http_status_by_runtime.size(), std::memory_order_release);
    }
    m3_LinkRawFunction(module, "env", "k32_resp_begin",   "v(iii)",     &raw_resp_begin);
    m3_LinkRawFunction(module, "env", "k32_resp_header",  "v(iiii)",    &raw_resp_header);
    m3_LinkRawFunction(module, "env", "k32_resp_write",   "i(ii)",      &raw_resp_write);
    m3_LinkRawFunction(module, "env", "k32_resp_end",     "v()",        &raw_resp_end);
    m3_LinkRawFunction(module, "env", "k32_event_emit",   "i(iiii)",    &raw_event_emit);
    m3_LinkRawFunction(module, "env", "k32_publish",      "i(iiii)",    &raw_publish);
    m3_LinkRawFunction(module, "env", "k32_time_ms",      "I()",        &raw_time_ms);
    m3_LinkRawFunction(module, "env", "k32_unix_time_ms", "I()",        &raw_unix_time_ms);
    m3_LinkRawFunction(module, "env", "k32_log",          "v(ii)",      &raw_log);
    m3_LinkRawFunction(module, "env", "k32_random",       "i()",        &raw_random);
    m3_LinkRawFunction(module, "env", "k32_env_get",      "i(iiii)",    &raw_env_get);
    m3_LinkRawFunction(module, "env", "k32_mem_stats",    "i(ii)",      &raw_mem_stats);
    m3_LinkRawFunction(module, "env", "k32_resp_asset",   "i(iii)",     &raw_resp_asset);
    m3_LinkRawFunction(module, "env", "k32_http_call",    "i(iiiiiiiiiiii)", &raw_http_call);
    m3_LinkRawFunction(module, "env", "k32_http_status",  "i()",        &raw_http_status);
    m3_LinkRawFunction(module, "env", "k32_display_text", "i(iiiiii)",  &raw_display_text);
    m3_LinkRawFunction(module, "env", "k32_display_rect", "i(iiiii)",   &raw_display_rect);
    m3_LinkRawFunction(module, "env", "k32_display_bar",  "i(iiiiiii)", &raw_display_bar);
    m3_LinkRawFunction(module, "env", "k32_display_blit", "i(iiiii)",   &raw_display_blit);
    m3_LinkRawFunction(module, "env", "k32_display_blit_pal", "i(iiiiii)", &raw_display_blit_pal);
    m3_LinkRawFunction(module, "env", "k32_key_read",     "i()",        &raw_key_read);
    m3_LinkRawFunction(module, "env", "k32_tone",         "i(iii)",     &raw_tone);
    m3_LinkRawFunction(module, "env", "k32_audio_play",   "i(iiii)",    &raw_audio_play);
    m3_LinkRawFunction(module, "env", "k32_mic_read",     "i(iii)",     &raw_mic_read);
    m3_LinkRawFunction(module, "env", "k32_display_info", "i(iii)",     &raw_display_info);
    m3_LinkRawFunction(module, "env", "k32_touch_read",   "i(ii)",      &raw_touch_read);
    m3_LinkRawFunction(module, "env", "k32_led_set",      "i(ii)",      &raw_led_set);
    m3_LinkRawFunction(module, "env", "k32_qr_scan",      "i(iii)",     &raw_qr_scan);
    m3_LinkRawFunction(module, "env", "k32_need",         "i(ii)",      &raw_need);
    m3_LinkRawFunction(module, "env", "k32_fs_open",      "i(iii)",     &raw_fs_open);
    m3_LinkRawFunction(module, "env", "k32_fs_read",      "i(iii)",     &raw_fs_read);
    m3_LinkRawFunction(module, "env", "k32_fs_write",     "i(iii)",     &raw_fs_write);
    m3_LinkRawFunction(module, "env", "k32_fs_close",     "i(i)",       &raw_fs_close);
    m3_LinkRawFunction(module, "env", "k32_fs_size",      "i(i)",       &raw_fs_size);
    m3_LinkRawFunction(module, "env", "k32_fs_list",      "i(iiii)",    &raw_fs_list);
    m3_LinkRawFunction(module, "env", "k32_fs_remove",    "i(ii)",      &raw_fs_remove);
    link_linalg_host_functions(module);
    link_blob_host_functions(module);
    link_raster_host_functions(module);
}

// -----------------------------------------------------------------------------
// AppPodHost
// -----------------------------------------------------------------------------
AppPodHost& AppPodHost::instance() {
    static AppPodHost s_host;
    return s_host;
}

void AppPodHost::set_env(const std::string& pod_id, const std::vector<std::pair<std::string, std::string>>& env) {
    osal::LockGuard guard(mutex_);
    env_[pod_id] = env;
}

int32_t AppPodHost::env_get(const std::string& pod_id, std::string_view key, std::string& out) const {
    osal::LockGuard guard(mutex_);
    auto it = env_.find(pod_id);
    if (it == env_.end()) return -1;
    for (const auto& kv : it->second) {
        if (kv.first.size() == key.size() && std::memcmp(kv.first.data(), key.data(), key.size()) == 0) {
            out = kv.second;
            return static_cast<int32_t>(out.size());
        }
    }
    return -1;
}

void AppPodHost::set_event_topics(const std::string& pod_id, const std::vector<std::string>& topics) {
    osal::LockGuard guard(mutex_);
    if (topics.empty()) event_topics_.erase(pod_id);
    else event_topics_[pod_id] = topics;
    sync_topic_subscriptions_locked();
}

void AppPodHost::sync_topic_subscriptions_locked() {
    topic_subscribers_.clear();
    std::vector<std::string> wanted;
    for (const auto& kv : event_topics_) {
        auto pod = pods_.find(kv.first);
        if (pod == pods_.end() || !pod->second.has_event) continue;
        for (const auto& t : kv.second) {
            auto& subs = topic_subscribers_[t];
            const bool dup = std::any_of(subs.begin(), subs.end(), [&](const TopicSubscriber& s) { return s.pod_id == kv.first; });
            if (!dup) subs.push_back(TopicSubscriber{kv.first, pod->second.target});
            if (subs.size() == 1) wanted.push_back(t);
        }
    }
    for (auto it = topic_subs_.begin(); it != topic_subs_.end();) {
        if (topic_subscribers_.find(it->first) == topic_subscribers_.end()) {
            ipc::ChannelManager::instance().unsubscribe(it->second);
            it = topic_subs_.erase(it);
        } else {
            ++it;
        }
    }
    for (const auto& t : wanted) {
        if (topic_subs_.count(t)) continue;
        // Runs on the channel dispatcher thread
        topic_subs_[t] = ipc::ChannelManager::instance().subscribe_messages(t, [this](std::string_view topic, const ipc::MessagePtr& msg) {
            deliver_topic(topic, msg, msg->data, msg->len);
        });
    }
    {
        osal::LockGuard guard(event_mutex_);
        event_thread_wanted_ = !wanted.empty();
    }
    if (wanted.empty()) event_cv_.notify_all();
    else start_event_thread();
}

// Runs on the channel dispatcher thread, whose stack is too small for the
// interpreter: the message is queued for the event thread.
void AppPodHost::deliver_topic(std::string_view topic, std::shared_ptr<const void> owner, const uint8_t* data, size_t len) {
    if (len > K32_MAX_MESSAGE_BYTES) return;
    // Lookup subscribers via topic_subscribers_ reverse index (O(subscribers)
    // instead of scanning every pod's event_topics_), keeping common small
    // fanout stack-buffered before falling back to heap.
    const std::string_view body(reinterpret_cast<const char*>(data), len);
    constexpr size_t kInlineReady = 4;
    PendingEvent inline_ready[kInlineReady];
    size_t inline_count = 0;
    std::vector<PendingEvent> overflow_ready;
    {
        osal::LockGuard guard(mutex_);
        auto tit = topic_subscribers_.find(topic);
        if (tit == topic_subscribers_.end()) return;
        for (const auto& sub : tit->second) {
            auto pod = pods_.find(sub.pod_id);
            if (pod == pods_.end() || !pod->second.has_event || pod->second.target != sub.target) continue;
            PendingEvent ev = owner ? PendingEvent(sub.pod_id, topic, owner, body, pod->second.worker)
                                    : PendingEvent(sub.pod_id, topic, body, pod->second.worker);
            ev.target = pod->second.target;
            if (inline_count < kInlineReady) inline_ready[inline_count++] = std::move(ev);
            else overflow_ready.push_back(std::move(ev));
        }
    }
    if (inline_count == 0) return;
    const size_t cap = (osal::System::get_total_psram_bytes() > 0 ? kMaxQueuedEvents : kMaxQueuedEventsSmall) * std::max<size_t>(1, worker_n_.load());
    {
        osal::LockGuard guard(event_mutex_);
        auto enqueue = [&](PendingEvent& ev) {
            if (event_queue_.size() >= cap) {
                event_queue_.pop_front();   // a slow handler loses the oldest message, not the newest
                if (events_dropped_++ < 4) printf("[POD] event queue full, dropping the oldest message\n");
            }
            event_queue_.push_back(std::move(ev));
        };
        for (size_t i = 0; i < inline_count; ++i) enqueue(inline_ready[i]);
        for (auto& ev : overflow_ready) enqueue(ev);
    }
    start_event_thread();   // normally running already; retried here if it could not start
    // The workers wait on the one condition, each for its own pods' events
    if (worker_n_.load()) event_cv_.notify_all();
    else event_cv_.notify_one();
}

// The event thread runs while some pod subscribes to a topic: it is started
// with the first subscription (so a pod that cannot get one fails visibly at
// start, not message by message) and ends when the last one goes.
void AppPodHost::start_event_thread() {
    {
        osal::LockGuard guard(event_mutex_);
        if (workers_stop_ || event_thread_running_ || !event_thread_wanted_ || worker_n_.load()) return;
        event_thread_running_ = true;
    }
    osal::Thread::Config cfg;
    cfg.name = "k32_events";
#if defined(ESP_PLATFORM)
    const bool psram = osal::System::get_total_psram_bytes() > 0;
    cfg.stack_size = event_stack_bytes_ ? event_stack_bytes_ : (psram ? 32768 : 16384);
    cfg.stack_in_psram = event_stack_bytes_ ? event_stack_in_psram_ : psram;
#else
    cfg.stack_size = event_stack_bytes_ ? event_stack_bytes_ : 262144;
#endif
    cfg.priority = 4;
    cfg.core_affinity = 1;
    if (!osal::Thread::create([](void* self) { static_cast<AppPodHost*>(self)->event_thread_main(); }, this, cfg)) {
        printf("[POD] cannot start the event thread (%u byte stack); queued messages wait for the next attempt\n", (unsigned)cfg.stack_size);
        osal::LockGuard guard(event_mutex_);
        event_thread_running_ = false;
        event_cv_.notify_all();
    }
}

// Read the per-registration clock without taking the Pod table lock under
// the queue lock. Skip waiting Pods, preserving FIFO order for each Pod.
uint32_t AppPodHost::event_delay_locked(size_t worker) const {
    uint32_t delay = 1000;
    for (const auto& ev : event_queue_) {
        if (worker != SIZE_MAX && ev.worker != worker) continue;
        delay = std::min(delay, ev.target->delay_ms());
        if (!delay) break;
    }
    return delay;
}

void AppPodHost::event_thread_main() {
    for (;;) {
        PendingEvent ev;
        {
            osal::UniqueLock<osal::Mutex> lock(event_mutex_);
            if (workers_stop_ || worker_n_.load() || (event_queue_.empty() && !event_thread_wanted_)) {
                event_thread_running_ = false;
                event_cv_.notify_all();
                return;
            }
            const auto wait = event_delay_locked(SIZE_MAX);
            if (wait) {
                event_cv_.wait_for(lock, std::max<uint32_t>(10, wait));
                continue;
            }
            auto ready = std::find_if(event_queue_.begin(), event_queue_.end(),
                                      [](const PendingEvent& e) { return !e.target->delay_ms(); });
            if (ready == event_queue_.end()) continue;
            ev = std::move(*ready);
            event_queue_.erase(ready);
        }
        try {
            deliver_event(ev.target, std::string(ev.pod_id()), ev.topic(), reinterpret_cast<const uint8_t*>(ev.data().data()), ev.data().size());
        } catch (const std::exception& e) {
            // out of memory: this event is dropped, the next one is delivered
            printf("[POD] event delivery skipped: %s\n", e.what());
        }
        osal::System::feed_watchdog();
    }
}

void AppPodHost::set_event_thread_stack(size_t bytes, bool in_psram) {
    osal::LockGuard guard(event_mutex_);
    event_stack_bytes_ = bytes;
    event_stack_in_psram_ = in_psram;
}

uint64_t AppPodHost::events_dropped() const {
    osal::LockGuard guard(event_mutex_);
    return events_dropped_;
}

bool AppPodHost::register_pod(const std::string& pod_id, ContainerLifecycleController* ctrl) {
    if (!ctrl) return false;
    Entry e;
    e.has_handle = ctrl->has_export(K32_EXPORT_HANDLE);
    e.has_event = ctrl->has_export(K32_EXPORT_EVENT);
    e.has_tick = ctrl->has_export(K32_EXPORT_TICK);
    e.has_init = ctrl->has_export(K32_EXPORT_INIT);
    if (!e.has_handle && !e.has_event && !e.has_tick && !e.has_init) return false;
    // The tick thread may look at the pod between this and init_pod: its
    // first tick waits for k32_init to return
    e.ticking = !e.has_init;
    e.target = std::make_shared<CallTarget>();
    e.target->ctrl = ctrl;
    e.target->budget = ctrl->cpu_budget();
    e.target->has_alloc = ctrl->has_export(K32_EXPORT_ALLOC);
    osal::LockGuard guard(mutex_);
    auto interval = tick_intervals_.find(pod_id);
    if (interval != tick_intervals_.end()) e.tick_interval_ms = interval->second;
    auto core = core_requests_.find(pod_id);
    if (core != core_requests_.end()) e.core_request = core->second;
    e.group = ++group_seq_;
    e.worker = place_locked(e.core_request);
    if (worker_n_.load() > 1 && (e.has_tick || e.has_event)) {
        printf("[POD] %s: core %d (%s)\n", pod_id.c_str(), workers_[e.worker]->opts.core, e.core_request >= 0 ? "kube32.io/core" : "least busy");
    }
    pods_[pod_id] = std::move(e);
    sync_topic_subscriptions_locked();
    return true;
}

void AppPodHost::set_assets(const std::string& pod_id, AppAssetSource src) {
    osal::LockGuard guard(mutex_);
    if (src.empty()) assets_.erase(pod_id);
    else assets_[pod_id] = std::move(src);
}

AppAssetSource AppPodHost::assets(const std::string& pod_id) const {
    osal::LockGuard guard(mutex_);
    auto it = assets_.find(pod_id);
    return it == assets_.end() ? AppAssetSource{} : it->second;
}

void AppPodHost::unregister_pod(const std::string& pod_id) {
    std::shared_ptr<CallTarget> hold;
    {
        osal::LockGuard guard(mutex_);
        auto it = pods_.find(pod_id);
        if (it != pods_.end()) {
            for (auto& probe : it->second.probes) if (probe) probe->finish(ProbeRequest::kCancelled);
            hold = std::move(it->second.target);
            pods_.erase(it);
            osal::LockGuard events(event_mutex_);
            event_queue_.erase(std::remove_if(event_queue_.begin(), event_queue_.end(),
                [&](const PendingEvent& ev) { return ev.target == hold; }), event_queue_.end());
        }
        env_.erase(pod_id);
        assets_.erase(pod_id);
        event_topics_.erase(pod_id);
        tick_intervals_.erase(pod_id);
        core_requests_.erase(pod_id);
        migration_.erase(pod_id);
        sync_topic_subscriptions_locked();
    }
    clear_peak_cost(pod_id);
    if (hold) {
        // A running call still uses the controller. Queued calls will
        // observe the unregistration once they acquire this same lock.
        osal::LockGuard wait(hold->mutex);
    }
}

bool AppPodHost::has_pod(const std::string& pod_id) const {
    osal::LockGuard guard(mutex_);
    return pods_.find(pod_id) != pods_.end();
}

bool AppPodHost::pod_handles_requests(const std::string& pod_id) const {
    osal::LockGuard guard(mutex_);
    auto it = pods_.find(pod_id);
    return it != pods_.end() && it->second.has_handle;
}

std::vector<std::string> AppPodHost::list_pods() const {
    std::vector<std::string> out;
    list_pods(out);
    return out;
}

void AppPodHost::list_pods(std::vector<std::string>& out) const {
    osal::LockGuard guard(mutex_);
    // Strings past the current count keep their buffers for later lists
    size_t n = 0;
    for (const auto& kv : pods_) {
        if (n < out.size()) out[n].assign(kv.first);
        else out.push_back(kv.first);
        ++n;
    }
    out.resize(n);
}

std::string AppPodHost::default_request_pod() const {
    osal::LockGuard guard(mutex_);
    for (const auto& kv : pods_) {
        if (kv.second.has_handle) return kv.first;
    }
    return "";
}

AppPodHost::Entry* AppPodHost::find_locked(const std::string& pod_id) {
    auto it = pods_.find(pod_id);
    return (it == pods_.end()) ? nullptr : &it->second;
}

AppPodHost::Entry* AppPodHost::find_locked(const std::string& pod_id, const std::shared_ptr<CallTarget>& target) {
    auto* e = find_locked(pod_id);
    return e && e->target == target ? e : nullptr;
}

std::string AppPodHost::in_flight(uint32_t& out_age_ms) const {
    // The call that has run longest across registered pods
    osal::LockGuard guard(mutex_);
    const std::string* oldest_pod = nullptr;
    const char* oldest_fn = nullptr;
    uint64_t oldest_since = 0;
    for (const auto& kv : pods_) {
        const auto& target = kv.second.target;
        if (!target) continue;
        const char* fn = target->inflight_fn.load(std::memory_order_acquire);
        if (!fn) continue;
        const uint64_t since = target->inflight_since_ms.load(std::memory_order_relaxed);
        if (!oldest_pod || since < oldest_since) {
            oldest_pod = &kv.first;
            oldest_fn = fn;
            oldest_since = since;
        }
    }
    if (!oldest_pod) {
        out_age_ms = 0;
        return std::string();
    }
    out_age_ms = static_cast<uint32_t>(osal::System::get_uptime_ms() - oldest_since);
    std::string out;
    out.reserve(oldest_pod->size() + 1 + std::strlen(oldest_fn));
    out.append(*oldest_pod);
    out.push_back(' ');
    out.append(oldest_fn);
    return out;
}

AppPodStats AppPodHost::stats(const std::string& pod_id) const {
    osal::LockGuard guard(mutex_);
    auto it = pods_.find(pod_id);
    return (it == pods_.end()) ? AppPodStats{} : it->second.stats;
}

int32_t AppPodHost::init_pod(const std::string& pod_id) {
    std::shared_ptr<CallTarget> target;
    {
        osal::LockGuard guard(mutex_);
        Entry* e = find_locked(pod_id);
        if (!e) return -2;
        if (!e->has_init) return 0;
        target = e->target;
    }
    osal::LockGuard call_guard(target->mutex);
    {
        osal::LockGuard guard(mutex_);
        if (!find_locked(pod_id, target)) return -2;
    }
    int32_t init_rc = call_export(pod_id, target->ctrl, K32_EXPORT_INIT);
    if (init_rc == 0) {
        osal::LockGuard guard(mutex_);
        if (Entry* e = find_locked(pod_id, target)) {
            e->ticking = true;
            e->next_tick_ms = 0;
        }
    }
    if (init_rc == 0) wake_workers();   // its first tick is due now
    return init_rc;
}

static void send_error(AppResponseSink& sink, int status, const char* body) {
    sink.begin(status, "application/json");
    sink.write(reinterpret_cast<const uint8_t*>(body), std::strlen(body));
    sink.end();
}

// Copies a block into guest memory via k32_alloc and calls `fn(ptr,len)` or
// `fn(topic_ptr, topic_len, ptr, len)` for events. When `req != nullptr && data == nullptr`,
// writes the encoded AppRequest directly into guest linear memory (zero intermediate heap copy).
int32_t AppPodHost::call_with_block(CallTarget& target, const std::string& pod_id, const char* fn, std::string_view topic,
                                    const uint8_t* data, size_t len, AppResponseSink* sink, const AppRequest* req, uint64_t* out_cpu_us) {
    ContainerLifecycleController* ctrl = target.ctrl;
    if (!target.has_alloc) return -1;

    // The call's CPU time goes to the pod; a pod it calls on this thread is
    // charged its own. Callers that already update pods_ (dispatch) can fold
    // the CPU accounting into their single final mutex_ lock via out_cpu_us.
    struct Charge {
        AppPodHost* host;
        const std::string& id;
        ContainerLifecycleController* ctrl;
        uint64_t* out_cpu_us;
        PodCpuRegion cpu;
        ~Charge() {
            const uint64_t us = cpu.finish();
            if (out_cpu_us) {
                *out_cpu_us = us;
                if (us > 0 && ctrl->cpu_budget()) ctrl->cpu_budget()->charge(us, osal::Thread::get_time_us());
            } else {
                host->add_cpu(id, ctrl, us);
            }
        }
    } charge{this, pod_id, ctrl, out_cpu_us, {}};
    const uint32_t total = static_cast<uint32_t>(len + topic.size());
    const uint64_t now_ms = osal::System::get_uptime_ms();
    const char* prev_fn = target.inflight_fn.load(std::memory_order_relaxed);
    const uint64_t prev_since = target.inflight_since_ms.load(std::memory_order_relaxed);
    target.inflight_since_ms.store(now_ms, std::memory_order_relaxed);
    target.inflight_fn.store(fn, std::memory_order_release);
    struct Idle {
        CallTarget& target;
        const char* prev_fn;
        uint64_t prev_since;
        ~Idle() {
            target.inflight_since_ms.store(prev_since, std::memory_order_relaxed);
            target.inflight_fn.store(prev_fn, std::memory_order_release);
        }
    } idle{target, prev_fn, prev_since};
    arm_call_budget(ctrl);
    int32_t ptr = ctrl->call_function(K32_EXPORT_ALLOC, {static_cast<int32_t>(total + 1)});
    arm_call_budget(ctrl);   // the entry point itself gets a full budget too
    if (ptr < 0) return -1;

    size_t mem_size = 0;
    uint8_t* mem = ctrl->guest_memory(mem_size);
    if (!mem || static_cast<uint32_t>(ptr) > mem_size) return -1;
    if (!ptr || total >= mem_size - static_cast<uint32_t>(ptr)) {
        if (!sink) return -1;
        send_error(*sink, 413, "{\"error\":\"too_large\",\"message\":\"request does not fit the Pod's input buffer\"}");
        return 413;
    }

    uint8_t* dst = mem + static_cast<uint32_t>(ptr);
    if (!topic.empty()) std::memcpy(dst, topic.data(), topic.size());
    if (len > 0) {
        if (data) std::memcpy(dst + topic.size(), data, len);
        else if (req) write_encoded_app_request(*req, dst + topic.size());
    }
    dst[total] = 0;

    CallContext ctx;
    ctx.pod_id = pod_id;
    ctx.sink = sink;
    if (req) {
        ctx.accepts_gzip = req->accepts_gzip;
        ctx.chain.reserve(req->call_chain.size() + pod_id.size() + 1);
        ctx.chain.assign(req->call_chain.data(), req->call_chain.size());
        if (!ctx.chain.empty()) ctx.chain.push_back(',');
    }
    ctx.chain.append(pod_id);
    IM3Runtime rt = static_cast<IM3Runtime>(ctrl->m3_runtime_handle());
    HostRuntimeContext* hctx = app_host_ctx_of(rt);
    CallContext* prev_ctx = nullptr;
    if (hctx) {
        prev_ctx = hctx->active_ctx;
        hctx->active_ctx = &ctx;
    } else {
        std::lock_guard<std::mutex> lock(s_ctx_mutex);
        auto it = s_ctx_by_runtime.find(rt);
        if (it != s_ctx_by_runtime.end()) prev_ctx = it->second;
        s_ctx_by_runtime[rt] = &ctx;
        s_fallback_ctx_count.store(s_ctx_by_runtime.size() + s_pod_by_runtime.size() + s_http_status_by_runtime.size(), std::memory_order_release);
    }
    struct RestoreCtx {
        IM3Runtime rt;
        HostRuntimeContext* hctx;
        CallContext* prev_ctx;
        ~RestoreCtx() {
            if (hctx) {
                hctx->active_ctx = prev_ctx;
            } else {
                std::lock_guard<std::mutex> lock(s_ctx_mutex);
                if (prev_ctx) s_ctx_by_runtime[rt] = prev_ctx;
                else s_ctx_by_runtime.erase(rt);
                s_fallback_ctx_count.store(s_ctx_by_runtime.size() + s_pod_by_runtime.size() + s_http_status_by_runtime.size(), std::memory_order_release);
            }
        }
    } restore_ctx{rt, hctx, prev_ctx};

    uint64_t t_call = osal::Thread::get_time_us();
    if (s_verbose_requests) {
        printf("[APP] > %s %s%.*s\n", pod_id.c_str(), fn, (int)(len > 48 ? 48 : len),
               reinterpret_cast<const char*>(dst + topic.size()));
    }

    int32_t result;
    if (topic.empty()) {
        result = ctrl->call_function(fn, {ptr, static_cast<int32_t>(len)});
    } else {
        result = ctrl->call_function(fn, {ptr, static_cast<int32_t>(topic.size()),
                                          ptr + static_cast<int32_t>(topic.size()), static_cast<int32_t>(len)});
    }
    note_call_cost(ctrl, fn);

    uint32_t call_us = static_cast<uint32_t>(osal::Thread::get_time_us() - t_call);
    if (s_verbose_requests || call_us > 2000000u) {
        printf("[APP] < %s %s rc=%d %u us\n", pod_id.c_str(), fn, (int)result, (unsigned)call_us);
    }

    if (sink) {
        if (!ctx.began || ctx.write_failed || (!ctx.ended && result < 0)) {
            // Never mark a partial result successful. This also covers a
            // probe or a nested Service call whose caller owns the buffer.
            if (ctx.began && !sink->discard_partial()) return -1;
            send_error(*sink, 500, ctx.began ? "{\"error\":\"pod_failure\",\"message\":\"workload response interrupted\"}"
                                            : "{\"error\":\"pod_failure\",\"message\":\"workload produced no response\"}");
            return -1;
        }
        if (!ctx.ended) sink->end();
        return ctx.status > 0 ? ctx.status : result;
    }
    return result;
}

int32_t AppPodHost::handle(const std::string& pod_id, const AppRequest& req, AppResponseSink& sink) {
    return dispatch(pod_id, req, sink, 0, false);
}

int32_t AppPodHost::call_nested(const std::string& pod_id, const AppRequest& req, AppResponseSink& sink, uint32_t timeout_ms) {
    return dispatch(pod_id, req, sink, timeout_ms ? timeout_ms : 1, true);
}

// A frozen pod (a checkpoint or a move in progress) asks the client to retry
static int32_t send_frozen(AppResponseSink& sink) {
    static const char kBody[] = "{\"error\":\"unavailable\",\"message\":\"the pod is frozen for a checkpoint\"}";
    sink.begin(503, "application/json");
    sink.header("Retry-After", "1");
    sink.write(reinterpret_cast<const uint8_t*>(kBody), sizeof(kBody) - 1);
    sink.end();
    return 503;
}

int32_t AppPodHost::dispatch(const std::string& pod_id, const AppRequest& req, AppResponseSink& sink, uint32_t wait_ms, bool nested) {
    std::shared_ptr<CallTarget> target;
    bool stack_held_by_chain = false;
    {
        osal::LockGuard guard(mutex_);
        const auto* e = find_locked(pod_id);
        if (!e || !e->has_handle) return nested ? K32_ERR_NOENT : -2;
        if (e->frozen) return send_frozen(sink);
        target = e->target;
        // The caller, last in the chain, and this pod go to one worker
        if (nested && worker_n_.load() > 1 && !req.call_chain.empty()) {
            const size_t comma = req.call_chain.rfind(',');
            const std::string caller(req.call_chain.substr(comma == std::string_view::npos ? 0 : comma + 1));
            link_locked(caller, pod_id, osal::System::get_uptime_ms());
        }
        // A pod of this node earlier in the chain waits in a service call on
        // the node's one interpreter stack: this call could only run once
        // that one had timed out
        if (!nested && kube32_interp_stack_active()) {
            for (size_t start = 0; start < req.call_chain.size() && !stack_held_by_chain;) {
                size_t end = req.call_chain.find(',', start);
                if (end == std::string_view::npos) end = req.call_chain.size();
                const Entry* c = find_locked(std::string(req.call_chain.substr(start, end - start)));
                stack_held_by_chain = c && c->has_handle;
                start = end + 1;
            }
        }
    }
    if (stack_held_by_chain && !chain_contains(req.call_chain, pod_id)) {
        send_error(sink, 508, "{\"error\":\"loop_detected\",\"message\":\"a pod of this node earlier in the call chain holds its interpreter\"}");
        return 508;
    }
    if (chain_contains(req.call_chain, pod_id)) {
        // The pod is already serving this request further up the chain:
        // entering it again would wait on itself
        if (nested) return K32_ERR_LOOP;
        send_error(sink, 508, "{\"error\":\"loop_detected\",\"message\":\"the pod is already serving this call chain\"}");
        return 508;
    }
    if (nested) {
        // The callee interprets on this thread's stack, below the caller
        const uint8_t* base = static_cast<const uint8_t*>(m3_HostStackBase());
        const uint8_t* here = static_cast<const uint8_t*>(__builtin_frame_address(0));
        if (base && base < here && static_cast<size_t>(here - base) < nested_stack_reserve_) {
            printf("[APP] %s: in-process call refused, %u bytes of stack left (%u needed)\n", pod_id.c_str(),
                   (unsigned)(here - base), (unsigned)nested_stack_reserve_);
            return K32_ERR_NOMEM;
        }
    }
    const size_t block_size = encoded_app_request_size(req);
    if (block_size > K32_MAX_REQUEST_BYTES) {
        send_error(sink, 413, "{\"error\":\"too_large\",\"message\":\"request exceeds 16 KiB\"}");
        return 413;
    }

    uint64_t t0 = osal::Thread::get_time_us();
    uint64_t cpu_us = 0;
    int32_t status;
    {
        // A nested call waits for a busy pod at most its timeout: two pods
        // calling each other from two threads time out instead of deadlocking
        if (wait_ms == 0) target->mutex.lock();
        else if (!target->mutex.try_lock(wait_ms)) return K32_ERR_TIMEOUT;
        std::lock_guard<osal::Mutex> call_guard(target->mutex, std::adopt_lock);
        // Entry may have been unregistered (or frozen) while we waited
        {
            osal::LockGuard guard(mutex_);
            Entry* e = find_locked(pod_id, target);
            if (!e) return nested ? K32_ERR_NOENT : -2;
            if (e->frozen) return send_frozen(sink);
            e->busy_fn = K32_EXPORT_HANDLE;
            e->busy_since_ms = osal::System::get_uptime_ms();
        }
        if (const auto wait = target->delay_ms()) {
            {
                osal::LockGuard guard(mutex_);
                if (Entry* e = find_locked(pod_id, target)) e->busy_fn = nullptr;
            }
            static const char body[] = "{\"error\":\"cpu_throttled\"}";
            sink.begin(429, "application/json");
            sink.header("Retry-After", std::to_string(1 + (wait - 1) / 1000));
            sink.write(reinterpret_cast<const uint8_t*>(body), sizeof(body) - 1);
            sink.end();
            status = 429;
        } else {
            status = call_with_block(*target, pod_id, K32_EXPORT_HANDLE, std::string_view(), nullptr, block_size, &sink, &req, &cpu_us);
        }
    }
    if (nested && status < 0) status = 500;   // the callee trapped or gave no response
    uint32_t us = static_cast<uint32_t>(osal::Thread::get_time_us() - t0);
    if (status < 0 || status >= 500) {
        printf("[APP] %s %.*s %.*s -> %d (%u us)\n", pod_id.c_str(), (int)req.method.size(), req.method.data(),
               (int)req.path_and_query.size(), req.path_and_query.data(), (int)status, (unsigned)us);
    }
    {
        osal::LockGuard guard(mutex_);
        Entry* e2 = find_locked(pod_id, target);
        if (e2) {
            e2->busy_fn = nullptr;
            e2->stats.requests++;
            e2->stats.last_us = us;
            if (us > e2->stats.max_us) e2->stats.max_us = us;
            if (status < 0 || status >= 500) e2->stats.errors++;
            if (cpu_us > 0) {
                e2->stats.cpu_us += cpu_us;
                if (t_worker >= 0) e2->worker_cpu_us += cpu_us;
            }
        }
    }
    return status;
}

int32_t AppPodHost::tick(const std::string& pod_id, uint32_t uptime_ms) {
    std::shared_ptr<CallTarget> target;
    {
        osal::LockGuard guard(mutex_);
        Entry* e = find_locked(pod_id);
        if (!e || !e->has_tick) return -2;
        target = e->target;
    }
    int32_t rc;
    {
        osal::LockGuard call_guard(target->mutex);
        int64_t offset = 0;
        {
            osal::LockGuard guard(mutex_);
            Entry* e = find_locked(pod_id, target);
            if (!e || e->frozen || target->delay_ms()) return 0;
            offset = e->clock_offset_ms;
            e->busy_fn = K32_EXPORT_TICK;
            e->busy_since_ms = osal::System::get_uptime_ms();
        }
        target->inflight_since_ms.store(osal::System::get_uptime_ms(), std::memory_order_relaxed);
        target->inflight_fn.store(K32_EXPORT_TICK, std::memory_order_release);
        PodCpuRegion cpu;
        auto* ctrl = target->ctrl;
        arm_call_budget(ctrl);
        rc = ctrl->call_function(K32_EXPORT_TICK, {static_cast<int32_t>(static_cast<int64_t>(uptime_ms) + offset)});
        note_call_cost(ctrl, K32_EXPORT_TICK);
        target->inflight_fn.store(nullptr, std::memory_order_release);
        const uint64_t cpu_us = cpu.finish();
        if (cpu_us > 0 && ctrl->cpu_budget()) ctrl->cpu_budget()->charge(cpu_us, osal::Thread::get_time_us());
        {
            osal::LockGuard guard(mutex_);
            if (Entry* e = find_locked(pod_id, target)) {
                e->busy_fn = nullptr;
                if (cpu_us > 0) {
                    e->stats.cpu_us += cpu_us;
                    if (t_worker >= 0) e->worker_cpu_us += cpu_us;
                }
            }
        }
    }
    return rc;
}

void AppPodHost::set_tick_interval(const std::string& pod_id, uint32_t ms) {
    osal::LockGuard guard(mutex_);
    tick_intervals_[pod_id] = ms ? ms : 1000;
    Entry* e = find_locked(pod_id);
    if (e) e->tick_interval_ms = tick_intervals_[pod_id];
}

void AppPodHost::queue_probe(const std::string& pod_id, const std::shared_ptr<ProbeRequest>& request) {
    {
        osal::LockGuard guard(mutex_);
        auto* e = find_locked(pod_id);
        if (!e || !e->has_handle) return request->finish(ProbeRequest::kNoHandler);
        if (e->frozen) return request->finish(ProbeRequest::kCancelled);
        auto& slot = e->probes[request->readiness ? 1 : 0];
        if (slot) slot->finish(ProbeRequest::kCancelled);
        slot = request;
    }
    wake_workers();
}

void AppPodHost::run_probe(const std::string& id, const std::shared_ptr<CallTarget>& target) {
    // A busy handler should not stall the other Pods on this worker. Leave
    // the request queued and retry on another pass until its deadline.
    if (!target->mutex.try_lock()) return;
    std::lock_guard<osal::Mutex> call_guard(target->mutex, std::adopt_lock);
    std::shared_ptr<ProbeRequest> request;
    {
        osal::LockGuard guard(mutex_);
        auto* e = find_locked(id, target);
        if (!e || !e->probe_due() || e->frozen || target->delay_ms()) return;
        auto& priority = e->probes[0];
        auto& ready = e->probes[1];
        request = std::move(!priority || (ready && ready->deadline_ms < priority->deadline_ms) ? ready : priority);
    }
    if (request->status.load() != ProbeRequest::kPending) return;
    if (osal::System::get_uptime_ms() >= request->deadline_ms) return request->finish(ProbeRequest::kTimeout);

    // Probe the application, including its normal Wasm call budget. Going
    // via PodServer would hit the node's own /healthz handler.
    AppRequest req;
    req.method = "GET";
    req.path_and_query = request->path;
    req.request_id = "kube-probe";
    BufferResponseSink sink(nullptr, 0);
    const size_t block_size = encoded_app_request_size(req);
    const int rc = call_with_block(*target, id, K32_EXPORT_HANDLE, {}, nullptr, block_size, &sink, &req);
    request->finish(osal::System::get_uptime_ms() >= request->deadline_ms ? ProbeRequest::kTimeout : (rc > 0 ? rc : -1));
}

uint32_t AppPodHost::tick_due(uint64_t now_ms, uint32_t max_wait_ms) {
    return tick_worker(0, tick_scratch_, now_ms, max_wait_ms);
}

int32_t AppPodHost::event(const std::string& pod_id, std::string_view topic, const uint8_t* data, size_t len) {
    return deliver_event(nullptr, pod_id, topic, data, len);
}

int32_t AppPodHost::deliver_event(const std::shared_ptr<CallTarget>& expected, const std::string& pod_id,
                                 std::string_view topic, const uint8_t* data, size_t len) {
    std::shared_ptr<CallTarget> target;
    if (topic.empty() || len > K32_MAX_MESSAGE_BYTES) return K32_ERR_INVAL;
    // A frozen pod holds the event; it is delivered after a thaw or a restore
    auto hold = [&](Entry& f) {
        if (f.held.size() >= kMaxHeldEvents) {
            if (f.held_dropped++ < 4) printf("[POD] %s: frozen with %u events held, dropping one\n", pod_id.c_str(), (unsigned)f.held.size());
            return 0;
        }
        f.held.push_back(HeldEvent{std::string(topic), std::string(reinterpret_cast<const char*>(data), len)});
        return 0;
    };
    {
        osal::LockGuard guard(mutex_);
        auto* e = find_locked(pod_id);
        if (!e || !e->has_event || (expected && expected != e->target)) return -2;
        if (e->frozen) return hold(*e);
        target = e->target;
    }
    int32_t rc;
    {
        osal::LockGuard call_guard(target->mutex);
        {
            osal::LockGuard guard(mutex_);
            auto* e = find_locked(pod_id, target);
            if (!e) return -2;
            if (e->frozen) return hold(*e);
            if (!expected && target->delay_ms()) return K32_ERR_BUSY;
            e->busy_fn = K32_EXPORT_EVENT;
            e->busy_since_ms = osal::System::get_uptime_ms();
        }
        uint64_t cpu_us = 0;
        rc = call_with_block(*target, pod_id, K32_EXPORT_EVENT, topic, data, len, nullptr, nullptr, &cpu_us);
        {
            osal::LockGuard guard(mutex_);
            if (Entry* e = find_locked(pod_id, target)) {
                e->busy_fn = nullptr;
                if (cpu_us > 0) {
                    e->stats.cpu_us += cpu_us;
                    if (t_worker >= 0) e->worker_cpu_us += cpu_us;
                }
            }
        }
    }
    return rc;
}

// -----------------------------------------------------------------------------
// Migration
// -----------------------------------------------------------------------------
int32_t AppPodHost::call_export(const std::string& pod_id, ContainerLifecycleController* ctrl, const char* fn) {
    set_busy(pod_id, fn);
    PodCpuRegion cpu;
    arm_call_budget(ctrl);
    const int32_t rc = ctrl->call_function(fn);
    note_call_cost(ctrl, fn);
    add_cpu(pod_id, ctrl, cpu.finish());
    set_busy(pod_id, nullptr);
    return rc;
}

void AppPodHost::add_cpu(const std::string& pod_id, ContainerLifecycleController* ctrl, uint64_t us) {
    if (us == 0) return;
    if (ctrl->cpu_budget()) ctrl->cpu_budget()->charge(us, osal::Thread::get_time_us());
    osal::LockGuard guard(mutex_);
    if (Entry* e = find_locked(pod_id); e && e->target->ctrl == ctrl) {
        e->stats.cpu_us += us;
        if (t_worker >= 0) e->worker_cpu_us += us;   // what the balance weighs
    }
}

void AppPodHost::set_busy(const std::string& pod_id, const char* fn) {
    osal::LockGuard guard(mutex_);
    if (Entry* e = find_locked(pod_id)) {
        e->busy_fn = fn;
        if (fn) e->busy_since_ms = osal::System::get_uptime_ms();
    }
}

// -----------------------------------------------------------------------------
// Pod workers
// -----------------------------------------------------------------------------
size_t AppPodHost::start_workers(const std::vector<PodWorkerOptions>& workers) {
    if (worker_n_.load() || workers.empty()) return worker_n_.load();
    {
        osal::LockGuard guard(event_mutex_);
        workers_stop_ = false;
    }
    // No worker reads the list before worker_n_ counts it
    workers_.reserve(workers.size());
    for (const auto& o : workers) {
        auto w = std::make_unique<Worker>();
        w->host = this;
        w->index = workers_.size();
        w->opts = o;
        osal::Thread::Config cfg;
        cfg.name = "k32_pods";
#if defined(ESP_PLATFORM)
        cfg.stack_size = o.stack_bytes ? o.stack_bytes : 8192;
#else
        cfg.stack_size = o.stack_bytes ? o.stack_bytes : 262144;
#endif
        cfg.stack_in_psram = o.stack_in_psram;
        cfg.stack_buffer = o.stack_buffer;
        cfg.priority = o.priority;
        cfg.core_affinity = o.pinned ? o.core : -1;
        w->opts.stack_bytes = cfg.stack_size;
        Worker* raw = w.get();
        workers_.push_back(std::move(w));
        if (!raw->thread.start([](void* p) { auto* wk = static_cast<Worker*>(p); wk->host->worker_main(*wk); }, raw, cfg)) {
            printf("[POD] cannot start the pod worker for core %d (%u byte stack)\n", o.core, (unsigned)cfg.stack_size);
            workers_.pop_back();
        }
    }
    {
        osal::LockGuard guard(mutex_);
        worker_n_.store(workers_.size());
        // Pods registered before the workers are placed now, their queued
        // events with them
        for (auto& kv : pods_) kv.second.worker = place_locked(kv.second.core_request);
        osal::LockGuard events(event_mutex_);
        for (auto& ev : event_queue_) {
            auto it = pods_.find(std::string(ev.pod_id()));
            if (it != pods_.end()) ev.worker = static_cast<uint16_t>(it->second.worker);
        }
    }
    wake_workers();
    return worker_n_.load();
}

void AppPodHost::stop_workers() {
    {
        osal::LockGuard guard(event_mutex_);
        workers_stop_ = true;
    }
    event_cv_.notify_all();
    for (auto& w : workers_) w->thread.join();
    {
        osal::UniqueLock<osal::Mutex> lock(event_mutex_);
        event_cv_.wait(lock, [this] { return !event_thread_running_; });
    }
    osal::LockGuard guard(mutex_);
    osal::LockGuard events(event_mutex_);
    worker_n_.store(0);
    workers_.clear();
    for (auto& kv : pods_) kv.second.worker = 0;
}

void AppPodHost::set_core(const std::string& pod_id, int core) {
    osal::LockGuard guard(mutex_);
    if (core < 0) core_requests_.erase(pod_id);
    else core_requests_[pod_id] = core;
}

int AppPodHost::pod_core(const std::string& pod_id) const {
    osal::LockGuard guard(mutex_);
    auto it = pods_.find(pod_id);
    if (it == pods_.end() || it->second.worker >= worker_n_.load()) return -1;
    return workers_[it->second.worker]->opts.core;
}

void AppPodHost::wake_workers() {
    if (!worker_n_.load()) return;
    {
        osal::LockGuard guard(event_mutex_);
        for (size_t i = 0; i < worker_n_.load(); ++i) workers_[i]->kick = true;
    }
    event_cv_.notify_all();
}

// The worker of the core asked for; else the one whose pods used the least
// CPU in the last window, then the one with the fewest pods
size_t AppPodHost::place_locked(int core_request) const {
    const size_t n = worker_n_.load();
    if (n < 2) return 0;
    if (core_request >= 0) {
        for (size_t i = 0; i < n; ++i) {
            if (workers_[i]->opts.core == core_request) return i;
        }
    }
    std::vector<size_t> pods(n, 0);
    for (const auto& kv : pods_) {
        if (kv.second.worker < n) pods[kv.second.worker]++;
    }
    size_t best = 0;
    for (size_t i = 1; i < n; ++i) {
        const uint64_t a = workers_[i]->load_us, b = workers_[best]->load_us;
        if (a < b || (a == b && pods[i] < pods[best])) best = i;
    }
    return best;
}

void AppPodHost::move_group_locked(uint32_t group, size_t to, uint64_t now_ms, const char* why) {
    std::vector<std::string> moved;
    for (auto& kv : pods_) {
        Entry& e = kv.second;
        if (e.group != group || e.worker == to) continue;
        e.worker = to;
        e.moved_ms = now_ms;
        moved.push_back(kv.first);
        printf("[POD] %s: core %d (%s)\n", kv.first.c_str(), workers_[to]->opts.core, why);
    }
    if (moved.empty()) return;
    {
        osal::LockGuard guard(event_mutex_);
        for (auto& ev : event_queue_) {
            for (const auto& id : moved) {
                if (ev.pod_id() == id) {
                    ev.worker = static_cast<uint16_t>(to);
                    break;
                }
            }
        }
        workers_[to]->kick = true;
    }
    event_cv_.notify_all();
}

void AppPodHost::link_locked(const std::string& caller, const std::string& callee, uint64_t now_ms) {
    Entry* a = find_locked(caller);
    Entry* b = find_locked(callee);
    // Pods placed by kube32.io/core stay where they are
    if (!a || !b || a->group == b->group || a->core_request >= 0 || b->core_request >= 0) return;
    const uint32_t from = b->group, into = a->group;
    for (auto& kv : pods_) {
        if (kv.second.group == from) kv.second.group = into;
    }
    move_group_locked(into, a->worker, now_ms, "calls in-process");
}

void AppPodHost::balance(uint64_t now_ms) {
    const size_t n = worker_n_.load();
    if (n < 2) return;
    osal::LockGuard guard(mutex_);
    if (balance_at_ms_ != 0 && now_ms - balance_at_ms_ < kBalanceWindowMs) return;
    const uint64_t window_us = balance_at_ms_ ? (now_ms - balance_at_ms_) * 1000 : 0;
    balance_at_ms_ = now_ms;
    struct Group {
        uint32_t id;
        size_t worker;
        uint64_t load;
        bool movable;
    };
    std::vector<Group> groups;
    std::vector<uint64_t> load(n, 0);
    for (auto& kv : pods_) {
        Entry& e = kv.second;
        const uint64_t d = e.worker_cpu_us - e.balance_mark_us;
        e.balance_mark_us = e.worker_cpu_us;
        if (e.worker >= n) continue;
        load[e.worker] += d;
        auto g = std::find_if(groups.begin(), groups.end(), [&](const Group& x) { return x.id == e.group; });
        if (g == groups.end()) {
            groups.push_back(Group{e.group, e.worker, 0, true});
            g = groups.end() - 1;
        }
        g->load += d;
        g->movable = g->movable && e.core_request < 0 && (e.moved_ms == 0 || now_ms - e.moved_ms >= kMoveHoldMs);
    }
    for (size_t i = 0; i < n; ++i) workers_[i]->load_us = load[i];
    if (window_us == 0) return;
    size_t busy = 0, idle = 0;
    for (size_t i = 1; i < n; ++i) {
        if (load[i] > load[busy]) busy = i;
        if (load[i] < load[idle]) idle = i;
    }
    if (load[busy] - load[idle] < window_us / 4) return;
    const Group* pick = nullptr;
    uint64_t best = load[busy];
    for (const auto& g : groups) {
        if (g.worker != busy || !g.movable || g.load == 0) continue;
        const uint64_t after = std::max(load[busy] - g.load, load[idle] + g.load);
        if (after + window_us / 10 < best) {
            best = after;
            pick = &g;
        }
    }
    if (!pick) return;
    char why[64];
    snprintf(why, sizeof(why), "balance: cores busy %u%% and %u%%", (unsigned)(load[busy] * 100 / window_us),
             (unsigned)(load[idle] * 100 / window_us));
    move_group_locked(pick->id, idle, now_ms, why);
}

uint32_t AppPodHost::tick_worker(size_t index, std::vector<std::string>& due, uint64_t now_ms, uint32_t max_wait_ms) {
    size_t n = 0;
    {
        osal::LockGuard guard(mutex_);
        for (const auto& kv : pods_) {
            const Entry& e = kv.second;
            if (e.worker != index || e.frozen || e.in_worker) continue;
            if (!e.probe_due() && !(e.has_tick && e.ticking && e.next_tick_ms <= now_ms)) continue;
            if (e.target->delay_ms()) continue;
            if (n < due.size()) due[n].assign(kv.first);
            else due.push_back(kv.first);
            ++n;
        }
    }
    for (size_t i = 0; i < n; ++i) {
        const std::string& id = due[i];
        std::shared_ptr<CallTarget> target;
        bool probe, ticking;
        {
            osal::LockGuard guard(mutex_);
            Entry* e = find_locked(id);
            if (!e || e->worker != index || e->frozen || e->in_worker) continue;
            target = e->target;
            probe = e->probe_due();
            ticking = e->has_tick && e->ticking && e->next_tick_ms <= now_ms;
            e->in_worker = true;
        }
        int32_t rc = 0;
        try {
            if (probe) run_probe(id, target);
            if (ticking) rc = tick(id, static_cast<uint32_t>(now_ms));
        } catch (...) {
            osal::LockGuard guard(mutex_);
            if (Entry* e = find_locked(id, target)) e->in_worker = false;
            throw;
        }
        osal::LockGuard guard(mutex_);
        if (Entry* e = find_locked(id, target)) {
            e->in_worker = false;
            if (ticking) e->next_tick_ms = now_ms + (rc > 0 ? 10 : e->tick_interval_ms);
        }
    }
    const uint64_t done_ms = osal::System::get_uptime_ms();
    uint64_t wait = max_wait_ms;
    osal::LockGuard guard(mutex_);
    for (const auto& kv : pods_) {
        const Entry& e = kv.second;
        if (e.worker != index || e.frozen) continue;
        const auto delay = e.target->delay_ms();
        if (e.probe_due()) wait = std::min<uint64_t>(wait, std::max<uint32_t>(25, delay));
        if (e.has_tick && e.ticking)
            wait = std::min(wait, std::max<uint64_t>(delay, e.next_tick_ms > done_ms ? e.next_tick_ms - done_ms : 0));
    }
    return static_cast<uint32_t>(wait);
}

// The oldest queued event of the worker's pods, unless another worker still
// delivers one to that pod (it moved): a pod gets its events in order
bool AppPodHost::deliver_worker_event(Worker& w) {
    PendingEvent ev;
    {
        osal::LockGuard guard(event_mutex_);
        auto it = event_queue_.begin();
        for (; it != event_queue_.end(); ++it) {
            if (it->worker != w.index || it->target->delay_ms()) continue;
            bool elsewhere = false;
            for (size_t i = 0; i < worker_n_.load() && !elsewhere; ++i) {
                elsewhere = i != w.index && workers_[i]->event_pod == it->pod_id();
            }
            if (!elsewhere) break;
        }
        if (it == event_queue_.end()) return false;
        ev = std::move(*it);
        event_queue_.erase(it);
        w.event_pod.assign(ev.pod_id());
    }
    try {
        deliver_event(ev.target, std::string(ev.pod_id()), ev.topic(), reinterpret_cast<const uint8_t*>(ev.data().data()), ev.data().size());
    } catch (const std::exception& e) {
        printf("[POD] event delivery skipped: %s\n", e.what());   // out of memory: the next one is delivered
    }
    osal::LockGuard guard(event_mutex_);
    w.event_pod.clear();
    return true;
}

void AppPodHost::worker_main(Worker& w) {
    t_worker = static_cast<int>(w.index);
#if defined(ESP_PLATFORM)
    // Calls into pods run here, on this stack
    if (w.opts.own_interpreter_stack) {
        void* stack = w.opts.stack_buffer;
#if ESP_IDF_VERSION >= ESP_IDF_VERSION_VAL(6, 1, 0)
        if (!stack) stack = xTaskGetStackStart(nullptr);
#else
        if (!stack) stack = pxTaskGetStackStart(nullptr);
#endif
        kube32_interp_stack_add(stack, w.opts.stack_bytes);
    }
#endif
    uint64_t last_sleep_ms = osal::System::get_uptime_ms();
    for (;;) {
        uint32_t wait = 1000;
        try {
            // A few events, then the ticks that are due
            for (int i = 0; i < 8 && deliver_worker_event(w); ++i) {
            }
            wait = tick_worker(w.index, w.due, osal::System::get_uptime_ms(), 1000);
            balance(osal::System::get_uptime_ms());
        } catch (const std::exception& e) {
            printf("[POD] core %d: pass skipped: %s\n", w.opts.core, e.what());   // out of memory: the next pass is a second away
        }
        osal::System::feed_watchdog();
        const uint64_t loop_ms = osal::System::get_uptime_ms();
        const bool need_breath = (loop_ms - last_sleep_ms) >= 1000;
        osal::UniqueLock<osal::Mutex> lock(event_mutex_);
        wait = std::min(wait, event_delay_locked(w.index));
        if (!workers_stop_ && !w.kick && (wait > 0 || need_breath)) {
            event_cv_.wait_for(lock, std::max<uint32_t>(wait, 10));
            last_sleep_ms = osal::System::get_uptime_ms();
        }
        w.kick = false;
        if (workers_stop_) return;
    }
}

} // namespace kube32::runtime
