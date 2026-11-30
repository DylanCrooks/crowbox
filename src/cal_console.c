// Serial calibration console. See include/cal_console.h for the commands.
//
// Reads the USB serial port (UART0) through the UART driver, installed only while the
// console (or its boot prompt) is active and removed again afterwards, so normal startup
// sees the console exactly as before. PlatformIO's monitor sends keystrokes without echo,
// so this echoes them itself.

#include "cal_console.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <ctype.h>

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "esp_log.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "nvs_flash.h"
#include "driver/uart.h"
#include "driver/uart_vfs.h"

#include "pinout.h"
#include "i2c_bus.h"
#include "mcp23017.h"
#include "servo.h"
#include "weight.h"

#define CAL_UART            UART_NUM_0          // the USB serial port (console)
#define CAL_WAIT_S          15                   // how long the boot prompt waits for "cal"
#define CAL_SOL_MAX_ON_S    10                  // solenoid auto-off: these coils aren't rated for continuous duty
#define CAL_LC_AVG          10                  // samples per printed reading (~1 s)

static bool s_uart_ours;
static bool s_sol_on;
static esp_timer_handle_t s_sol_timer;
static bool s_tared[2];

// ---------------------------------------------------------------------------
// Console I/O
// ---------------------------------------------------------------------------
static void uart_open(void) {
    if (!uart_is_driver_installed(CAL_UART)) {
        uart_driver_install(CAL_UART, 256, 0, 0, NULL, 0);
        s_uart_ours = true;
    }
    uart_vfs_dev_use_driver(CAL_UART);          // blocking stdin/stdout through the driver
}

static void uart_close(void) {
    fflush(stdout);
    uart_vfs_dev_use_nonblocking(CAL_UART);
    if (s_uart_ours) {
        uart_driver_delete(CAL_UART);
        s_uart_ours = false;
    }
}

// Reads one line with echo and backspace. timeout_ms < 0 waits forever.
// Returns the length, or -1 on timeout.
static int read_line(char *buf, size_t cap, int timeout_ms) {
    size_t len = 0;
    int64_t deadline = timeout_ms < 0 ? INT64_MAX : esp_timer_get_time() + (int64_t)timeout_ms * 1000;
    while (true) {
        int64_t left_us = deadline - esp_timer_get_time();
        if (left_us <= 0) return -1;
        TickType_t wait = timeout_ms < 0 ? portMAX_DELAY : pdMS_TO_TICKS(left_us / 1000 + 1);
        uint8_t c;
        if (uart_read_bytes(CAL_UART, &c, 1, wait) != 1) continue;
        if (c == '\r' || c == '\n') {
            if (len == 0) continue;             // the \n of a \r\n, or an empty line
            buf[len] = 0;
            printf("\n");
            fflush(stdout);
            return (int)len;
        }
        if (c == 0x08 || c == 0x7F) {           // backspace / delete
            if (len) {
                len--;
                printf("\b \b");
                fflush(stdout);
            }
            continue;
        }
        if (isprint(c) && len < cap - 1) {
            buf[len++] = (char)c;
            putchar(c);
            fflush(stdout);
        }
    }
}

// True (and swallows the input) if anything was typed: stops the continuous readouts.
static bool key_pressed(void) {
    size_t n = 0;
    uart_get_buffered_data_len(CAL_UART, &n);
    if (n == 0) return false;
    uart_flush_input(CAL_UART);
    return true;
}

// ---------------------------------------------------------------------------
// Hardware
// ---------------------------------------------------------------------------
static void hardware_init(void) {
    esp_err_t err = nvs_flash_init();
    if (err != ESP_OK) printf("WARNING: nvs_flash_init: %s (saving won't work)\n", esp_err_to_name(err));
    if (i2c_bus_get_handle() == NULL) i2c_bus_init();
    mcp23017_init();                            // for the solenoid
    mcp23017_set_pin(1, MCP_BIT_SOLENOID, false);
    servo_init();                               // loads saved positions; parks hoppers at FILL, trapdoor at CLOSED
    weight_hw_init(WEIGHT_SENSOR_DEPOSIT);
    weight_hw_init(WEIGHT_SENSOR_REWARD);
}

static void sol_set(bool on) {
    mcp23017_set_pin(1, MCP_BIT_SOLENOID, on);
    s_sol_on = on;
    if (on) {
        esp_timer_stop(s_sol_timer);
        esp_timer_start_once(s_sol_timer, CAL_SOL_MAX_ON_S * 1000000LL);
    } else {
        esp_timer_stop(s_sol_timer);
    }
}

static void sol_timeout_cb(void *arg) {
    mcp23017_set_pin(1, MCP_BIT_SOLENOID, false);
    s_sol_on = false;
    printf("\n[solenoid auto-off after %d s]\n> ", CAL_SOL_MAX_ON_S);
    fflush(stdout);
}

// ---------------------------------------------------------------------------
// Argument parsing
// ---------------------------------------------------------------------------
static const char *const s_servo_label[SERVO_COUNT] = {
    "hopper 1 (GPIO13)", "hopper 2 (GPIO19)", "hopper 3 (GPIO18)", "hopper 4 (GPIO14)", "trapdoor (GPIO23)"
};

static int parse_servo(const char *t) {
    if (!t) return -1;
    if (!strcasecmp(t, "trap") || !strcasecmp(t, "trapdoor")) return SERVO_ID_TRAPDOOR;
    char *end;
    long v = strtol(t, &end, 10);
    return (*end || v < 0 || v >= SERVO_COUNT) ? -1 : (int)v;
}

static int parse_lc(const char *t) {
    if (!t) return -1;
    if (!strcasecmp(t, "pit") || !strcasecmp(t, "deposit") || !strcmp(t, "0")) return WEIGHT_SENSOR_DEPOSIT;
    if (!strcasecmp(t, "reward") || !strcmp(t, "1")) return WEIGHT_SENSOR_REWARD;
    return -1;
}

static const char *lc_name(int id) { return id == WEIGHT_SENSOR_DEPOSIT ? "pit" : "reward"; }

// ---------------------------------------------------------------------------
// Commands
// ---------------------------------------------------------------------------
static void cmd_help(void) {
    printf(
        "Commands:\n"
        "  servo <id> <us>          move servo to a raw pulse width (500-2500 us)\n"
        "  servo <id> <name>        move to a saved position: FILL, DUMP, CLOSED, OPEN\n"
        "  servo <id> off           stop its PWM (limp)\n"
        "  save servo <id> <name>   save its current pulse as a named position\n"
        "                             hoppers 0-3: FILL, DUMP   trapdoor 4 (or 'trap'): CLOSED, OPEN\n"
        "  sol on|off               solenoid (auto-off after %d s)\n"
        "  lc <pit|reward> raw      averaged raw readings, continuously (any key stops)\n"
        "  lc <id> tare             zero from the empty cell\n"
        "  lc <id> cal <grams>      known weight on the tared cell: compute + save offset and scale\n"
        "  lc <id> read             grams, continuously (any key stops)\n"
        "  show                     saved values and current state\n"
        "  exit                     leave the console, continue normal startup\n"
        "  reboot                   restart the board\n"
        "Servo ids: 0 hopper 1, 1 hopper 2, 2 hopper 3, 3 hopper 4, 4 trapdoor\n"
        "Chain commands with ';', e.g.  sol on; servo trap OPEN\n",
        CAL_SOL_MAX_ON_S);
}

static void cmd_show(void) {
    printf("Servos (pulse widths in us; * = saved, otherwise default):\n");
    for (uint8_t id = 0; id < SERVO_COUNT; id++) {
        printf("  %d %-18s", id, s_servo_label[id]);
        for (servo_pos_t pos = 0; pos < SERVO_POS_COUNT; pos++) {
            if (!servo_position_valid_for(id, pos)) continue;
            printf("  %s=%u%s", servo_pos_name(pos), servo_position_us(id, pos),
                   servo_position_is_saved(id, pos) ? "*" : "");
        }
        uint16_t cur = servo_get_pulse_us(id);
        if (cur) printf("   now %u", cur);
        else printf("   now off");
        printf("\n");
    }
    printf("Load cells:\n");
    for (int id = 0; id < 2; id++) {
        int32_t off;
        float scale;
        bool saved;
        weight_get_calibration((weight_sensor_t)id, &off, &scale, &saved);
        printf("  %-6s offset %ld, scale %.2f counts/g%s%s\n", lc_name(id), (long)off, scale,
               saved ? " (saved)" : " (default, not calibrated)", s_tared[id] ? ", tared this session" : "");
    }
    printf("Solenoid: %s\n", s_sol_on ? "ON" : "off");
}

static void cmd_servo(char *a1, char *a2) {
    int id = parse_servo(a1);
    if (id < 0 || !a2) { printf("usage: servo <0-4|trap> <us|FILL|DUMP|CLOSED|OPEN|off>\n"); return; }
    if (!strcasecmp(a2, "off")) {
        servo_off(id);
        printf("%s: PWM off\n", s_servo_label[id]);
        return;
    }
    // A position name moves to that position's current value (saved, or the default).
    servo_pos_t pos;
    if (servo_pos_from_name(a2, &pos)) {
        if (!servo_position_valid_for(id, pos)) {
            printf("%s doesn't have a %s position (hoppers: FILL/DUMP, trapdoor: CLOSED/OPEN)\n",
                   s_servo_label[id], servo_pos_name(pos));
            return;
        }
        uint16_t us = servo_position_us(id, pos);
        servo_set_pulse_us(id, us);
        printf("%s -> %s (%u us%s)\n", s_servo_label[id], servo_pos_name(pos), us,
               servo_position_is_saved(id, pos) ? "" : ", default");
        return;
    }
    char *end;
    long us = strtol(a2, &end, 10);
    if (*end || us < 500 || us > 2500) { printf("pulse must be 500-2500 us, or a position name\n"); return; }
    servo_set_pulse_us(id, (uint16_t)us);       // move one at a time: MG996R stall current
    printf("%s -> %ld us\n", s_servo_label[id], us);
}

static void cmd_save(char *what, char *a1, char *a2) {
    if (!what || strcasecmp(what, "servo") != 0) { printf("usage: save servo <id> <FILL|DUMP|CLOSED|OPEN>\n"); return; }
    int id = parse_servo(a1);
    servo_pos_t pos;
    if (id < 0 || !a2 || !servo_pos_from_name(a2, &pos)) {
        printf("usage: save servo <id> <FILL|DUMP|CLOSED|OPEN>\n");
        return;
    }
    if (!servo_position_valid_for(id, pos)) {
        printf("%s doesn't have a %s position (hoppers: FILL/DUMP, trapdoor: CLOSED/OPEN)\n",
               s_servo_label[id], servo_pos_name(pos));
        return;
    }
    uint16_t cur = servo_get_pulse_us(id);
    if (cur == 0) { printf("%s is off: move it with 'servo %d <us>' first\n", s_servo_label[id], id); return; }
    if (servo_save_position(id, pos, cur)) printf("saved %s %s = %u us\n", s_servo_label[id], servo_pos_name(pos), cur);
    else printf("save FAILED (NVS)\n");
}

static void cmd_sol(char *a1) {
    if (a1 && !strcasecmp(a1, "on"))       { sol_set(true);  printf("solenoid ON (bolt retracted), auto-off in %d s\n", CAL_SOL_MAX_ON_S); }
    else if (a1 && !strcasecmp(a1, "off")) { sol_set(false); printf("solenoid off (bolt out)\n"); }
    else printf("usage: sol on|off\n");
}

static void cmd_lc(char *a1, char *a2, char *a3) {
    int id = parse_lc(a1);
    if (id < 0 || !a2) { printf("usage: lc <pit|reward> raw|tare|cal <grams>|read\n"); return; }
    weight_sensor_t s = (weight_sensor_t)id;

    if (!strcasecmp(a2, "raw") || !strcasecmp(a2, "read")) {
        bool grams = !strcasecmp(a2, "read");
        printf("%s %s, averaged over %d samples. Press any key to stop.\n", lc_name(id),
               grams ? "grams" : "raw counts", CAL_LC_AVG);
        // Enter arrives as \r\n: read_line returned on the \r, so the \n is still waiting
        // and would stop the readout at once. Let it arrive, then drop it.
        vTaskDelay(pdMS_TO_TICKS(50));
        uart_flush_input(CAL_UART);
        while (!key_pressed()) {
            float mean, sd;
            if (!weight_read_average(s, CAL_LC_AVG, &mean, &sd)) {
                printf("  no data: HX711 not responding (power? SCK/DOUT wiring?)\n");
                return;
            }
            if (grams) {
                int32_t off;
                float scale;
                bool saved;
                weight_get_calibration(s, &off, &scale, &saved);
                printf("  %9.2f g   (noise +/- %.2f g)%s\n", (mean - off) / scale, sd / (scale < 0 ? -scale : scale),
                       saved ? "" : "   [not calibrated: default scale]");
            } else {
                printf("  %10.0f   (noise +/- %.0f)\n", mean, sd);
            }
        }
        printf("stopped\n");
    } else if (!strcasecmp(a2, "tare")) {
        printf("taring %s: keep it empty and still...\n", lc_name(id));
        if (!weight_tare(s)) { printf("tare FAILED: HX711 not responding\n"); return; }
        int32_t off;
        weight_get_calibration(s, &off, NULL, NULL);
        s_tared[id] = true;
        printf("tared: offset %ld. Now put a known weight on it and type: lc %s cal <grams>\n",
               (long)off, lc_name(id));
    } else if (!strcasecmp(a2, "cal")) {
        float g = a3 ? strtof(a3, NULL) : 0;
        if (g <= 0) { printf("usage: lc %s cal <grams>  (e.g. lc %s cal 5.67 for a quarter)\n", lc_name(id), lc_name(id)); return; }
        if (!s_tared[id]) { printf("tare it first: lc %s tare (empty), then put the weight on\n", lc_name(id)); return; }
        printf("measuring %s with %.2f g on it...\n", lc_name(id), g);
        float scale;
        if (!weight_calibrate(s, g, &scale)) {
            printf("cal FAILED: no data, NVS error, or the reading barely moved (weight on the right cell?)\n");
            return;
        }
        printf("saved: %s scale %.2f counts/g (offset saved too). Check it with: lc %s read\n",
               lc_name(id), scale, lc_name(id));
    } else {
        printf("usage: lc <pit|reward> raw|tare|cal <grams>|read\n");
    }
}

// Runs one command. Returns false for "exit".
static bool run_command(char *text) {
    char *save;
    char *cmd = strtok_r(text, " \t", &save);
    char *a1 = strtok_r(NULL, " \t", &save);
    char *a2 = strtok_r(NULL, " \t", &save);
    char *a3 = strtok_r(NULL, " \t", &save);
    if (!cmd) return true;
    if (!strcasecmp(cmd, "help") || !strcmp(cmd, "?")) cmd_help();
    else if (!strcasecmp(cmd, "show"))   cmd_show();
    else if (!strcasecmp(cmd, "servo"))  cmd_servo(a1, a2);
    else if (!strcasecmp(cmd, "save"))   cmd_save(a1, a2, a3);
    else if (!strcasecmp(cmd, "sol"))    cmd_sol(a1);
    else if (!strcasecmp(cmd, "lc"))     cmd_lc(a1, a2, a3);
    else if (!strcasecmp(cmd, "reboot")) { sol_set(false); printf("rebooting\n"); fflush(stdout); esp_restart(); }
    else if (!strcasecmp(cmd, "exit"))   return false;
    else printf("unknown command '%s' (type 'help')\n", cmd);
    return true;
}

// Returns when the user types "exit".
static void run_console(void) {
    const esp_timer_create_args_t ta = { .callback = sol_timeout_cb, .name = "cal_sol" };
    esp_timer_create(&ta, &s_sol_timer);
    esp_log_level_set("*", ESP_LOG_WARN);       // keep other tasks' info logs out of the way
    hardware_init();

    printf("\n=== CrowBox calibration console === (type 'help')\n");
    char line[160];
    bool running = true;
    while (running) {
        printf("> ");
        fflush(stdout);
        if (read_line(line, sizeof line, -1) < 0) continue;
        // "sol on; servo trap OPEN" runs each part in turn, a few ms apart.
        char *save_cmds;
        for (char *part = strtok_r(line, ";", &save_cmds); part && running;
             part = strtok_r(NULL, ";", &save_cmds)) {
            running = run_command(part);
        }
    }

    sol_set(false);
    esp_timer_delete(s_sol_timer);
    esp_log_level_set("*", ESP_LOG_INFO);
    printf("leaving the console, continuing startup\n");
}

void cal_console_check(void) {
    if (esp_reset_reason() == ESP_RST_DEEPSLEEP) return;    // crow visit: no delay, no console

    uart_open();
    printf("\n>>> Type 'cal' + Enter within %d s for the calibration console <<<\n", CAL_WAIT_S);
    fflush(stdout);

    bool enter = false;
    char line[32];
    int64_t deadline = esp_timer_get_time() + CAL_WAIT_S * 1000000LL;
    while (!enter) {
        int left_ms = (int)((deadline - esp_timer_get_time()) / 1000);
        if (left_ms <= 0 || read_line(line, sizeof line, left_ms) < 0) break;
        enter = !strcasecmp(line, "cal");
    }
    if (enter) run_console();
    uart_close();
}
