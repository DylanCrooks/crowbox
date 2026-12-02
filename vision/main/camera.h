// Camera: public interface.
#pragma once

#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>
#include "esp_err.h"

#define CAMERA_WIDTH        1280
#define CAMERA_HEIGHT       960
#define CAMERA_FRAME_BYTES  (CAMERA_WIDTH * CAMERA_HEIGHT * 2)  // RGB565: 2 bytes per pixel

// Starts the video stack, opens the OV5647, sets 1280x960 RGB565, maps the driver's buffers,
// then streams in a background task that keeps the exposure right for the pit (software
// auto-exposure, camera.c) until camera_stop().
esp_err_t camera_init(void);

// Captures one frame (taken after the last exposure change settled) and copies it into out
// (allocate CAMERA_FRAME_BYTES in PSRAM). *len is set to the bytes written.
esp_err_t camera_capture(uint8_t *out, size_t out_size, size_t *len);

// Freezes the auto-exposure (true) while a deposit is being evaluated, so the brightness
// change from an object landing doesn't move the exposure under the detection.
void camera_ae_hold(bool hold);

// Stops streaming (sensor to standby). Call before deep sleep.
void camera_stop(void);

// ---- Status and manual control (serial console) ----

typedef struct {
    bool running;
    bool auto_exposure;     // false: manual, exposure/gain stay where they're set
    bool hold;              // auto-exposure frozen for a deposit
    uint32_t exposure;      // sensor lines, camera_line_us() each
    uint32_t exposure_max;
    uint16_t gain;          // 16 = 1.0x
    bool awb;               // white balance from the pit floor (false: the sensor's own)
    uint16_t awb_r, awb_b;  // 0x400 = 1.0x
    bool metered;           // false until the first pit metering
    uint8_t mean;           // latest pit metering
    uint8_t max;
    float clipped_pct;      // samples at >= 250
    uint8_t target;
    uint8_t deadband;
    uint32_t frames;        // frames streamed since boot
} camera_status_t;

void camera_get_status(camera_status_t *st);
esp_err_t camera_set_auto(bool on);
esp_err_t camera_set_exposure(uint32_t lines);  // switches to manual
esp_err_t camera_set_gain(uint16_t gain);       // switches to manual
esp_err_t camera_set_awb(bool on);
float camera_line_us(void);
