#pragma once
#include <stdint.h>
#include <stdbool.h>



typedef enum {
    WEIGHT_SENSOR_DEPOSIT,   // HX711 #1 — GPIO32 (SCK), GPIO33 (DOUT)
    WEIGHT_SENSOR_REWARD     // HX711 #2 — GPIO25 (SCK), GPIO26 (DOUT)
} weight_sensor_t;

// weight_init
// Configure the HX711 pins, load the saved calibration from NVS (default scale if none),
// auto-tare at power-on (deep-sleep wakes reuse the power-on tare), and for the deposit
// cell start the read task that posts weight events. Call after nvs_flash_init().
void weight_init(weight_sensor_t sensor);

// weight_hw_init
// Pins + saved calibration only: no tare, no task. For the calibration console.
void weight_hw_init(weight_sensor_t sensor);

// weight_read_average
// Averages `samples` raw readings (~0.1 s each). False if the HX711 stops answering.
bool weight_read_average(weight_sensor_t sensor, int samples, float *mean_raw, float *sd_raw);

// weight_tare
// Sets the offset from the empty cell (~2 s). RAM + RTC memory, so deep-sleep wakes keep it;
// not NVS (weight_calibrate saves that). The state machine re-tares the pit after every
// trapdoor close, since the pit floor doesn't return to the same zero mechanically.
bool weight_tare(weight_sensor_t sensor);

// weight_calibrate
// With a known weight on the tared cell: scale = (raw - offset) / grams. Saves offset and
// scale to NVS. False if the reading barely moved or NVS failed.
bool weight_calibrate(weight_sensor_t sensor, float grams, float *scale_out);

// weight_get_calibration
// Current offset, scale (raw counts per gram), and whether the scale came from NVS.
void weight_get_calibration(weight_sensor_t sensor, int32_t *offset, float *scale, bool *saved);

// weight_read_raw
// Bit-bang the HX711 protocol:
//   1. Wait for DOUT to go LOW (signals data ready — poll with timeout)
//   2. Send 24 rising clock edges, reading DOUT after each rising edge (MSB first)
//   3. Send 1 final clock pulse (25 total = selects gain 128 for next reading)
//   4. Sign-extend the 24-bit two's complement result to int32_t
// Returns the raw ADC count.
int32_t weight_read_raw(weight_sensor_t sensor);

// weight_read_grams
// Convert raw ADC count to grams: (raw - offset) / scale, using the boot tare offset and the
// scale saved by the calibration console (or the default scale if never calibrated).
float weight_read_grams(weight_sensor_t sensor);

// Returns true if the reward tray has no food on it (weight below noise floor).
// Call on-demand from state machine — not a polling task.
bool weight_reward_tray_is_empty(void);
