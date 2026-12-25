#include "hal/atoms3r_cam_qr.hpp"

#if defined(KUBE32_TARGET_ESP32)
#include "sdkconfig.h"
#endif

#if defined(KUBE32_TARGET_ESP32) && defined(CONFIG_KUBE32_BOARD_ATOMS3R_CAM)

#include "driver/gpio.h"
#include "esp_camera.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "img_converters.h"

extern "C" {
#include "quirc.h"
}

#include <cstring>

namespace kube32::hal {

namespace {

static const char* kTag = "k32_atoms3r_cam";

// M5Stack ATOMS3R-CAM (GC0308) exact GPIO pinout
constexpr gpio_num_t kPinPowerEn = GPIO_NUM_18;  // Active low camera rail enable
constexpr gpio_num_t kPinIrLed   = GPIO_NUM_47;  // Onboard IR fill LED

constexpr int kPinXclk  = 21;
constexpr int kPinPclk  = 40;
constexpr int kPinVsync = 10;
constexpr int kPinHref  = 14;
constexpr int kPinSiod  = 12;
constexpr int kPinSioc  = 9;
constexpr int kPinD0    = 3;
constexpr int kPinD1    = 42;
constexpr int kPinD2    = 46;
constexpr int kPinD3    = 48;
constexpr int kPinD4    = 4;
constexpr int kPinD5    = 17;
constexpr int kPinD6    = 11;
constexpr int kPinD7    = 13;

constexpr uint32_t kMaxQrPayloadBytes = 512;
constexpr size_t   kQrQueueDepth      = 4;
constexpr int64_t  kDuplicateHoldUs   = 1500LL * 1000LL;  // 1.5s repeat suppression

struct QrEvent {
    uint16_t len;
    char data[kMaxQrPayloadBytes];
};

static QueueHandle_t s_qr_queue = nullptr;
static TaskHandle_t  s_decode_task = nullptr;
static std::atomic<bool>* s_stop_flag = nullptr;
static SemaphoreHandle_t s_frame_mutex = nullptr;
static uint8_t* s_latest_frame = nullptr;
static bool s_has_frame = false;
constexpr size_t kFrameWidth  = 320;
constexpr size_t kFrameHeight = 240;
constexpr size_t kFrameBytes  = kFrameWidth * kFrameHeight;

static void qr_decode_task(void* /*arg*/) {
    struct quirc* q = quirc_new();
    if (!q) {
        ESP_LOGE(kTag, "quirc_new failed (out of memory)");
        s_decode_task = nullptr;
        vTaskDelete(nullptr);
        return;
    }
    if (quirc_resize(q, 320, 240) < 0) {
        ESP_LOGE(kTag, "quirc_resize(320, 240) failed");
        quirc_destroy(q);
        s_decode_task = nullptr;
        vTaskDelete(nullptr);
        return;
    }

    // Allocate quirc working structs and scratch buffers in PSRAM to keep task stack clean
    auto* code = static_cast<struct quirc_code*>(heap_caps_malloc(sizeof(struct quirc_code), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
    auto* data = static_cast<struct quirc_data*>(heap_caps_malloc(sizeof(struct quirc_data), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
    auto* last_payload = static_cast<char*>(heap_caps_calloc(1, kMaxQrPayloadBytes, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
    auto* ev = static_cast<QrEvent*>(heap_caps_calloc(1, sizeof(QrEvent), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
    if (!code || !data || !last_payload || !ev) {
        ESP_LOGE(kTag, "PSRAM alloc for quirc buffers failed");
        if (code) heap_caps_free(code);
        if (data) heap_caps_free(data);
        if (last_payload) heap_caps_free(last_payload);
        if (ev) heap_caps_free(ev);
        quirc_destroy(q);
        s_decode_task = nullptr;
        vTaskDelete(nullptr);
        return;
    }

    uint16_t last_len = 0;
    int64_t last_emit_us = 0;

    ESP_LOGI(kTag, "GC0308 + quirc QR decode task started (320x240 grayscale)");

    while (s_stop_flag && !s_stop_flag->load(std::memory_order_acquire)) {
        camera_fb_t* fb = esp_camera_fb_get();
        if (!fb) {
            vTaskDelay(pdMS_TO_TICKS(50));
            continue;
        }

        int w = 0, h = 0;
        uint8_t* img = quirc_begin(q, &w, &h);
        const size_t expected = static_cast<size_t>(w) * static_cast<size_t>(h);
        if (img && fb->len >= expected) {
            std::memcpy(img, fb->buf, expected);
            if (s_latest_frame && expected == kFrameBytes && s_frame_mutex &&
                xSemaphoreTake(s_frame_mutex, 0) == pdTRUE) {
                std::memcpy(s_latest_frame, fb->buf, kFrameBytes);
                s_has_frame = true;
                xSemaphoreGive(s_frame_mutex);
            }
            esp_camera_fb_return(fb);
            quirc_end(q);

            const int count = quirc_count(q);
            const int64_t now_us = esp_timer_get_time();
            for (int i = 0; i < count; ++i) {
                quirc_extract(q, i, code);
                if (quirc_decode(code, data) == QUIRC_SUCCESS && data->payload_len > 0) {
                    const uint16_t plen = static_cast<uint16_t>(
                        data->payload_len > static_cast<int>(kMaxQrPayloadBytes)
                            ? kMaxQrPayloadBytes
                            : data->payload_len);
                    const bool same = (plen == last_len) && (std::memcmp(last_payload, data->payload, plen) == 0);
                    if (same && (now_us - last_emit_us) < kDuplicateHoldUs) {
                        continue;
                    }
                    std::memcpy(last_payload, data->payload, plen);
                    last_len = plen;
                    last_emit_us = now_us;

                    ev->len = plen;
                    std::memcpy(ev->data, data->payload, plen);
                    if (s_qr_queue) {
                        if (xQueueSend(s_qr_queue, ev, 0) != pdTRUE) {
                            QrEvent drop{};
                            (void)xQueueReceive(s_qr_queue, &drop, 0);
                            (void)xQueueSend(s_qr_queue, ev, 0);
                        }
                    }
                }
            }
        } else {
            esp_camera_fb_return(fb);
            quirc_end(q);
        }

        // Yield briefly (~25-30 fps decode cadence without starving Core 1)
        vTaskDelay(pdMS_TO_TICKS(10));
    }

    heap_caps_free(code);
    heap_caps_free(data);
    heap_caps_free(last_payload);
    heap_caps_free(ev);
    quirc_destroy(q);
    s_decode_task = nullptr;
    vTaskDelete(nullptr);
}

}  // namespace

bool AtomS3RCamQr::init() {
    if (ready_.load(std::memory_order_acquire)) return true;

    // 1. Enable GC0308 camera power rail (GPIO18 active low) and wait 500 ms
    gpio_config_t pwr_cfg = {};
    pwr_cfg.pin_bit_mask = (1ULL << kPinPowerEn) | (1ULL << kPinIrLed);
    pwr_cfg.mode = GPIO_MODE_OUTPUT;
    pwr_cfg.pull_up_en = GPIO_PULLUP_DISABLE;
    pwr_cfg.pull_down_en = GPIO_PULLDOWN_DISABLE;
    pwr_cfg.intr_type = GPIO_INTR_DISABLE;
    gpio_config(&pwr_cfg);
    gpio_set_level(kPinIrLed, 0);
    gpio_set_level(kPinPowerEn, 0);
    vTaskDelay(pdMS_TO_TICKS(500));

    // 2. Initialize GC0308 in QVGA grayscale mode with framebuffers in Octal PSRAM
    camera_config_t cfg = {};
    cfg.pin_pwdn     = -1;
    cfg.pin_reset    = -1;
    cfg.pin_xclk     = kPinXclk;
    cfg.pin_sccb_sda = kPinSiod;
    cfg.pin_sccb_scl = kPinSioc;
    cfg.pin_d7       = kPinD7;
    cfg.pin_d6       = kPinD6;
    cfg.pin_d5       = kPinD5;
    cfg.pin_d4       = kPinD4;
    cfg.pin_d3       = kPinD3;
    cfg.pin_d2       = kPinD2;
    cfg.pin_d1       = kPinD1;
    cfg.pin_d0       = kPinD0;
    cfg.pin_vsync    = kPinVsync;
    cfg.pin_href     = kPinHref;
    cfg.pin_pclk     = kPinPclk;
    cfg.xclk_freq_hz = 20000000;
    cfg.ledc_timer   = LEDC_TIMER_0;
    cfg.ledc_channel = LEDC_CHANNEL_0;
    cfg.pixel_format = PIXFORMAT_GRAYSCALE;
    cfg.frame_size   = FRAMESIZE_QVGA;
    cfg.jpeg_quality = 12;
    cfg.fb_count     = 2;
    cfg.fb_location  = CAMERA_FB_IN_PSRAM;
    cfg.grab_mode    = CAMERA_GRAB_LATEST;

    esp_err_t err = esp_camera_init(&cfg);
    if (err != ESP_OK) {
        ESP_LOGE(kTag, "esp_camera_init failed: 0x%x", static_cast<unsigned>(err));
        return false;
    }

    sensor_t* s = esp_camera_sensor_get();
    if (s) {
        s->set_exposure_ctrl(s, 1);
        s->set_gain_ctrl(s, 1);
        s->set_contrast(s, 1);
    }

    if (!s_qr_queue) {
        s_qr_queue = xQueueCreate(kQrQueueDepth, sizeof(QrEvent));
        if (!s_qr_queue) {
            ESP_LOGE(kTag, "Failed to create QR event queue");
            esp_camera_deinit();
            return false;
        }
    }
    if (!s_frame_mutex) {
        s_frame_mutex = xSemaphoreCreateMutex();
    }
    if (!s_latest_frame) {
        s_latest_frame = static_cast<uint8_t*>(heap_caps_malloc(kFrameBytes, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
    }
    s_has_frame = false;

    stop_requested_.store(false, std::memory_order_release);
    s_stop_flag = &stop_requested_;

    // Use a 32 KiB PSRAM-backed stack for quirc flood-fill & decode without consuming internal SRAM
    BaseType_t ok = xTaskCreatePinnedToCoreWithCaps(
        qr_decode_task,
        "k32_qr_decode",
        32768,
        nullptr,
        4,
        &s_decode_task,
        portNUM_PROCESSORS > 1 ? 1 : 0,
        MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (ok != pdPASS) {
        ESP_LOGE(kTag, "Failed to spawn k32_qr_decode task");
        esp_camera_deinit();
        return false;
    }

    ready_.store(true, std::memory_order_release);
    return true;
}

void AtomS3RCamQr::shutdown() {
    if (!ready_.exchange(false, std::memory_order_acq_rel)) return;
    stop_requested_.store(true, std::memory_order_release);
    for (int i = 0; i < 40 && s_decode_task != nullptr; ++i) {
        vTaskDelay(pdMS_TO_TICKS(25));
    }
    esp_camera_deinit();
    gpio_set_level(kPinIrLed, 0);
    gpio_set_level(kPinPowerEn, 1);
}

int32_t AtomS3RCamQr::scan(char* out, uint32_t out_cap, uint32_t timeout_ms) {
    if (!ready_.load(std::memory_order_acquire) || !s_qr_queue) return HAL_ERR_NODEV;
    if (!out || out_cap == 0) return HAL_ERR_INVAL;

    QrEvent ev{};
    const TickType_t ticks = timeout_ms == 0 ? 0 : pdMS_TO_TICKS(timeout_ms);
    if (xQueueReceive(s_qr_queue, &ev, ticks) != pdTRUE) {
        return HAL_ERR_AGAIN;
    }
    if (ev.len > out_cap) {
        return HAL_ERR_TOOBIG;
    }
    std::memcpy(out, ev.data, ev.len);
    return static_cast<int32_t>(ev.len);
}

void AtomS3RCamQr::set_ir_led(bool on) {
    if (!ready_.load(std::memory_order_acquire)) return;
    gpio_set_level(kPinIrLed, on ? 1 : 0);
}

int32_t AtomS3RCamQr::snapshot_jpeg(std::vector<uint8_t>& out, uint8_t quality) {
    if (!ready_.load(std::memory_order_acquire) || !s_latest_frame || !s_frame_mutex) {
        return HAL_ERR_NODEV;
    }
    auto* copy = static_cast<uint8_t*>(heap_caps_malloc(kFrameBytes, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
    if (!copy) return HAL_ERR_NOMEM;

    bool ok_copy = false;
    if (xSemaphoreTake(s_frame_mutex, pdMS_TO_TICKS(500)) == pdTRUE) {
        if (s_has_frame) {
            std::memcpy(copy, s_latest_frame, kFrameBytes);
            ok_copy = true;
        }
        xSemaphoreGive(s_frame_mutex);
    }
    if (!ok_copy) {
        heap_caps_free(copy);
        return HAL_ERR_AGAIN;
    }

    uint8_t* jpg_buf = nullptr;
    size_t jpg_len = 0;
    const bool encoded = fmt2jpg(copy, kFrameBytes, kFrameWidth, kFrameHeight, PIXFORMAT_GRAYSCALE, quality, &jpg_buf, &jpg_len);
    heap_caps_free(copy);
    if (!encoded || !jpg_buf || jpg_len == 0) {
        if (jpg_buf) free(jpg_buf);
        return HAL_ERR_IO;
    }
    out.assign(jpg_buf, jpg_buf + jpg_len);
    free(jpg_buf);
    return HAL_OK;
}

}  // namespace kube32::hal

#else

namespace kube32::hal {

bool AtomS3RCamQr::init() { return false; }
void AtomS3RCamQr::shutdown() {}
int32_t AtomS3RCamQr::scan(char*, uint32_t, uint32_t) { return HAL_ERR_NODEV; }
void AtomS3RCamQr::set_ir_led(bool) {}
int32_t AtomS3RCamQr::snapshot_jpeg(std::vector<uint8_t>&, uint8_t) { return HAL_ERR_NODEV; }

}  // namespace kube32::hal

#endif
