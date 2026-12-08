#pragma once

// Native GC0308 DVP camera + quirc QR scanner driver for the M5Stack ATOMS3R-CAM
// (ESP32-S3-PICO-1-N8R8, 8 MB QIO Flash + 8 MB Octal PSRAM).
//
// Captures QVGA grayscale frames in PSRAM on a dedicated FreeRTOS task and
// exposes decoded ASCII/UTF-8 payloads to pods via Board::qr_scan / k32_qr_scan.

#include "hal/hal_types.hpp"

#include <atomic>
#include <cstdint>
#include <vector>

namespace kube32::hal {

class AtomS3RCamQr {
public:
    AtomS3RCamQr() = default;
    ~AtomS3RCamQr() { shutdown(); }

    AtomS3RCamQr(const AtomS3RCamQr&) = delete;
    AtomS3RCamQr& operator=(const AtomS3RCamQr&) = delete;

    // Powers up the GC0308 rail (GPIO18 active-low), initializes esp32-camera
    // in QVGA grayscale PSRAM mode, and starts the Core 1 quirc decode task.
    bool init();

    // Stops the decode task and deinitializes the camera cleanly before reboot.
    void shutdown();

    bool is_ready() const { return ready_.load(std::memory_order_acquire); }

    // Pops the next decoded QR payload into out[0..out_cap), waiting up to
    // timeout_ms (0 for non-blocking poll). Returns payload byte length (>0),
    // HAL_ERR_AGAIN when empty, HAL_ERR_TOOBIG if payload > out_cap, or
    // HAL_ERR_NODEV when camera init failed.
    int32_t scan(char* out, uint32_t out_cap, uint32_t timeout_ms);

    // Optional IR fill LED on GPIO47 (active high on ATOMS3R-CAM).
    void set_ir_led(bool on);

    // Encodes the latest captured QVGA grayscale frame as JPEG into `out`.
    int32_t snapshot_jpeg(std::vector<uint8_t>& out, uint8_t quality = 75);

private:
    std::atomic<bool> ready_{false};
    std::atomic<bool> stop_requested_{false};
};

}  // namespace kube32::hal
