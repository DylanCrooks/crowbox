#pragma once
#include <stdint.h>
#include <stdbool.h>

// Servo IDs = LEDC channels (pinout.h): 0-3 hopper dosers 1-4, 4 trapdoor lifter.
#define SERVO_COUNT         5
#define SERVO_ID_TRAPDOOR   4

// Named positions, calibrated per servo with the serial console (cal_console.c) and kept in NVS.
// Hopper dosers use FILL (notch under the bottle, filling) and DUMP (notch over the chute).
// The trapdoor lifter uses CLOSED and OPEN.
typedef enum {
    SERVO_POS_FILL,
    SERVO_POS_DUMP,
    SERVO_POS_CLOSED,
    SERVO_POS_OPEN,
    SERVO_POS_COUNT
} servo_pos_t;

// servo_init — load the saved positions from NVS (defaults where none are saved), configure
// LEDC_TIMER_0 (50Hz, 13-bit) and all 5 channels, and park each hopper at FILL. The trapdoor
// starts limp (PWM off): the solenoid bolt holds the door. Call after nvs_flash_init().
void servo_init(void);

// servo_set_pulse_us — drive one servo to a raw pulse width (clamped to 500-2500 us).
void servo_set_pulse_us(uint8_t servo_id, uint16_t us);
// servo_off — stop the PWM to one servo: it goes limp and draws almost nothing.
void servo_off(uint8_t servo_id);
// servo_get_pulse_us — last pulse sent to this servo, 0 if it's off.
uint16_t servo_get_pulse_us(uint8_t servo_id);

// servo_position_us — the pulse width for a named position (saved value, or the default).
uint16_t servo_position_us(uint8_t servo_id, servo_pos_t pos);
// servo_position_is_saved — true if that position came from NVS rather than the default.
bool servo_position_is_saved(uint8_t servo_id, servo_pos_t pos);
// servo_position_valid_for — FILL/DUMP for hoppers 0-3, CLOSED/OPEN for the trapdoor.
bool servo_position_valid_for(uint8_t servo_id, servo_pos_t pos);
// servo_save_position — store a pulse width as a named position, in RAM and NVS.
bool servo_save_position(uint8_t servo_id, servo_pos_t pos, uint16_t us);
// servo_pos_name / servo_pos_from_name — "FILL", "DUMP", "CLOSED", "OPEN" (case-insensitive).
const char *servo_pos_name(servo_pos_t pos);
bool servo_pos_from_name(const char *name, servo_pos_t *out);

// servo_doser_dispense — hopper servo (0-3) to DUMP, wait, back to FILL.
void servo_doser_dispense(uint8_t hopper_id);
// servo_trapdoor_open / servo_trapdoor_close — trapdoor lifter to its OPEN / CLOSED position.
void servo_trapdoor_open(void);
void servo_trapdoor_close(void);

// Angle-based helpers kept for the bench tests (tests.c): 0-180 deg mapped onto 1000-2000 us.
void servo_set_angle(uint8_t servo_id, int angle);
void servo_trapdoor_set_angle(int angle);
