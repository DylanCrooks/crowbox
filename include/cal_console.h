#pragma once

// Serial calibration console on the USB serial port (115200, PlatformIO monitor).
//
// cal_console_check: on any boot except a deep-sleep wake, waits a few seconds for "cal" +
// Enter. If typed, runs the console until "exit" (then normal startup continues) or "reboot".
// Otherwise returns and boot carries on. Values saved here go to NVS ("calib" namespace) and
// are loaded by servo_init() and weight_init() at every boot.
//
//   servo <id> <us>          move servo id to a raw pulse width (500-2500 us)
//   servo <id> off           stop that servo's PWM (it goes limp)
//   save servo <id> <name>   save its current pulse as FILL/DUMP (hoppers 0-3) or CLOSED/OPEN (trapdoor 4)
//   sol on|off               solenoid (auto-off after 10 s)
//   lc <pit|reward> raw      averaged raw readings, continuously (any key stops)
//   lc <id> tare             zero from the empty cell
//   lc <id> cal <grams>      with a known weight on: compute the scale, save offset + scale
//   lc <id> read             grams, continuously (any key stops)
//   show / help / exit / reboot
void cal_console_check(void);
