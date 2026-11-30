#include <string.h>
#include <strings.h>
#include <stdio.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "driver/ledc.h"
#include "esp_log.h"
#include "nvs.h"
#include "pinout.h"
#include "servo.h"

#define TAG "servo"

#define DISPENSE_TICKS      pdMS_TO_TICKS(1000)    // time at DUMP before returning to FILL
#define PULSE_MIN_US        500                    // clamp for raw pulses (MG996R travel limits)
#define PULSE_MAX_US        2500
#define NVS_NAMESPACE       "calib"

// Defaults until calibrated with the serial console. Hoppers keep the old angle-based values
// (0 deg = 1000 us, the 1 deg DISPENSE_ANGLE placeholder = 1005 us). The trapdoor opens toward
// SHORTER pulses on this build: the old 1500 us drove the arm up into the pit rails, so the
// default OPEN is mirrored to 500 us (the same 90 deg, the other way).
#define DEFAULT_FILL_US     1000
#define DEFAULT_DUMP_US     1005
#define DEFAULT_CLOSED_US   1000
#define DEFAULT_OPEN_US     500

static const char *const s_pos_names[SERVO_POS_COUNT] = { "FILL", "DUMP", "CLOSED", "OPEN" };
static const char *const s_servo_names[SERVO_COUNT] = {
    "hopper1", "hopper2", "hopper3", "hopper4", "trapdoor"
};

static uint16_t s_pos_us[SERVO_COUNT][SERVO_POS_COUNT];
static bool     s_pos_saved[SERVO_COUNT][SERVO_POS_COUNT];
static uint16_t s_current_us[SERVO_COUNT];             // 0 = PWM off

static uint32_t us_to_duty(uint32_t us) {
    return (us * 8191) / 20000;                        // 13-bit duty over a 20 ms period
}

static void nvs_key(char *out, size_t cap, uint8_t id, servo_pos_t pos) {
    snprintf(out, cap, "srv%u_%s", (unsigned)id, s_pos_names[pos]);   // e.g. "srv4_CLOSED"
}

static void load_positions(void) {
    for (uint8_t id = 0; id < SERVO_COUNT; id++) {
        s_pos_us[id][SERVO_POS_FILL]   = DEFAULT_FILL_US;
        s_pos_us[id][SERVO_POS_DUMP]   = DEFAULT_DUMP_US;
        s_pos_us[id][SERVO_POS_CLOSED] = DEFAULT_CLOSED_US;
        s_pos_us[id][SERVO_POS_OPEN]   = DEFAULT_OPEN_US;
        memset(s_pos_saved[id], 0, sizeof s_pos_saved[id]);
    }
    nvs_handle_t h;
    bool have_nvs = nvs_open(NVS_NAMESPACE, NVS_READONLY, &h) == ESP_OK;
    for (uint8_t id = 0; id < SERVO_COUNT; id++) {
        char line[96];
        int n = snprintf(line, sizeof line, "%-8s", s_servo_names[id]);
        for (servo_pos_t pos = 0; pos < SERVO_POS_COUNT; pos++) {
            if (!servo_position_valid_for(id, pos)) continue;
            uint16_t v;
            char key[16];
            nvs_key(key, sizeof key, id, pos);
            if (have_nvs && nvs_get_u16(h, key, &v) == ESP_OK) {
                s_pos_us[id][pos] = v;
                s_pos_saved[id][pos] = true;
            }
            n += snprintf(line + n, sizeof line - n, " %s=%u%s", s_pos_names[pos],
                          s_pos_us[id][pos], s_pos_saved[id][pos] ? "" : " (default)");
        }
        ESP_LOGI(TAG, "%s", line);
    }
    if (have_nvs) nvs_close(h);
}

bool servo_position_valid_for(uint8_t servo_id, servo_pos_t pos) {
    if (servo_id >= SERVO_COUNT || pos >= SERVO_POS_COUNT) return false;
    if (servo_id == SERVO_ID_TRAPDOOR) return pos == SERVO_POS_CLOSED || pos == SERVO_POS_OPEN;
    return pos == SERVO_POS_FILL || pos == SERVO_POS_DUMP;
}

uint16_t servo_position_us(uint8_t servo_id, servo_pos_t pos) {
    if (servo_id >= SERVO_COUNT || pos >= SERVO_POS_COUNT) return DEFAULT_FILL_US;
    return s_pos_us[servo_id][pos];
}

bool servo_position_is_saved(uint8_t servo_id, servo_pos_t pos) {
    if (servo_id >= SERVO_COUNT || pos >= SERVO_POS_COUNT) return false;
    return s_pos_saved[servo_id][pos];
}

bool servo_save_position(uint8_t servo_id, servo_pos_t pos, uint16_t us) {
    if (!servo_position_valid_for(servo_id, pos)) return false;
    nvs_handle_t h;
    if (nvs_open(NVS_NAMESPACE, NVS_READWRITE, &h) != ESP_OK) return false;
    char key[16];
    nvs_key(key, sizeof key, servo_id, pos);
    bool ok = nvs_set_u16(h, key, us) == ESP_OK && nvs_commit(h) == ESP_OK;
    nvs_close(h);
    if (ok) {
        s_pos_us[servo_id][pos] = us;
        s_pos_saved[servo_id][pos] = true;
    }
    return ok;
}

const char *servo_pos_name(servo_pos_t pos) {
    return pos < SERVO_POS_COUNT ? s_pos_names[pos] : "?";
}

bool servo_pos_from_name(const char *name, servo_pos_t *out) {
    for (servo_pos_t pos = 0; pos < SERVO_POS_COUNT; pos++) {
        if (strcasecmp(name, s_pos_names[pos]) == 0) {
            *out = pos;
            return true;
        }
    }
    return false;
}

void servo_set_pulse_us(uint8_t servo_id, uint16_t us) {
    if (servo_id >= SERVO_COUNT) return;
    if (us < PULSE_MIN_US) us = PULSE_MIN_US;
    if (us > PULSE_MAX_US) us = PULSE_MAX_US;
    ledc_set_duty(LEDC_LOW_SPEED_MODE, servo_id, us_to_duty(us));
    ledc_update_duty(LEDC_LOW_SPEED_MODE, servo_id);
    s_current_us[servo_id] = us;
}

void servo_off(uint8_t servo_id) {
    if (servo_id >= SERVO_COUNT) return;
    ledc_set_duty(LEDC_LOW_SPEED_MODE, servo_id, 0);
    ledc_update_duty(LEDC_LOW_SPEED_MODE, servo_id);
    s_current_us[servo_id] = 0;
}

uint16_t servo_get_pulse_us(uint8_t servo_id) {
    return servo_id < SERVO_COUNT ? s_current_us[servo_id] : 0;
}

void servo_doser_dispense(uint8_t hopper_id) {
    if (hopper_id >= SERVO_ID_TRAPDOOR) return;
    servo_set_pulse_us(hopper_id, s_pos_us[hopper_id][SERVO_POS_DUMP]);
    vTaskDelay(DISPENSE_TICKS);
    servo_set_pulse_us(hopper_id, s_pos_us[hopper_id][SERVO_POS_FILL]);
}

void servo_trapdoor_open(void) {
    servo_set_pulse_us(SERVO_ID_TRAPDOOR, s_pos_us[SERVO_ID_TRAPDOOR][SERVO_POS_OPEN]);
}

void servo_trapdoor_close(void) {
    servo_set_pulse_us(SERVO_ID_TRAPDOOR, s_pos_us[SERVO_ID_TRAPDOOR][SERVO_POS_CLOSED]);
}

// 0-180 deg onto SERVO_PULSE_MIN_US..SERVO_PULSE_MAX_US (1000-2000 us), as before.
void servo_set_angle(uint8_t servo_id, int angle) {
    servo_set_pulse_us(servo_id, SERVO_PULSE_MIN_US + (angle * (SERVO_PULSE_MAX_US - SERVO_PULSE_MIN_US) / 180));
}

void servo_trapdoor_set_angle(int angle) {
    servo_set_angle(SERVO_ID_TRAPDOOR, angle);
}

void servo_init(void) {
    load_positions();

    ledc_timer_config_t timer = {
        .speed_mode = LEDC_LOW_SPEED_MODE,
        .duty_resolution = LEDC_TIMER_13_BIT,
        .timer_num = LEDC_TIMER_0,
        .freq_hz = 50,
        .clk_cfg = LEDC_AUTO_CLK
    };
    ledc_timer_config(&timer);      // one timer for all 5 servos

    const int pins[SERVO_COUNT] = { PIN_SERVO_HOPPER1, PIN_SERVO_HOPPER2, PIN_SERVO_HOPPER3,
                                    PIN_SERVO_HOPPER4, PIN_SERVO_TRAPDOOR };
    for (uint8_t id = 0; id < SERVO_COUNT; id++) {
        uint16_t rest = (id == SERVO_ID_TRAPDOOR) ? s_pos_us[id][SERVO_POS_CLOSED]
                                                  : s_pos_us[id][SERVO_POS_FILL];
        ledc_channel_config_t ch = {
            .gpio_num = pins[id],
            .speed_mode = LEDC_LOW_SPEED_MODE,
            .channel = id,                  // LEDC_CHAN_SERVO_HOPPER1..TRAPDOOR = 0..4
            .timer_sel = LEDC_TIMER_0,
            .duty = us_to_duty(rest),
            .hpoint = 0
        };
        ledc_channel_config(&ch);
        s_current_us[id] = rest;
    }
    // The trapdoor starts limp: the solenoid bolt holds the door shut, and a servo parked at
    // CLOSED would fight either gravity or the latch. It's driven only during the trapdoor
    // sequence (open, close, lock, then released again).
    servo_off(SERVO_ID_TRAPDOOR);
}
