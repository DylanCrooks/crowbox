// Serial commands for the camera exposure, on the P4's console UART (the port its logs come
// out on, 115200). Type a command and Enter:
//
//   cam              exposure, gain, pit mean, clipped %, and the auto-exposure state
//   auto             software auto-exposure on
//   manual           auto-exposure off: exposure and gain stay where they are
//   exp <lines>      set the exposure by hand (switches to manual). 1 line ~ 20 us, max ~1089
//   gain <16-1023>   set the gain by hand (switches to manual). 16 = 1.0x
//   awb on|off       white balance from the pit floor / the sensor's own
//
// Settings last until power-off (deep-sleep wakes keep them).
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "driver/uart.h"
#include "esp_log.h"
#include "sdkconfig.h"
#include "camera.h"
#include "cam_console.h"

#define CAM_CONSOLE_UART        CONFIG_ESP_CONSOLE_UART_NUM
#define CAM_CONSOLE_STACK       4096
#define CAM_CONSOLE_PRIORITY    2       // below the camera (6), vision worker (5) and link (10)
#define CAM_CONSOLE_LINE_MAX    64
#define CAM_CONSOLE_SETTLE_MS   300     // after a change, before printing the new metering

static const char *TAG = "cam_console";

static void print_status(void)
{
    camera_status_t st;
    camera_get_status(&st);
    if (!st.running) {
        printf("camera not running\n");
        return;
    }
    float line_us = camera_line_us();
    printf("exposure %lu lines = %.1f ms (max %lu = %.1f ms) | gain %u/16 = %.2fx | AE %s\n",
           (unsigned long)st.exposure, st.exposure * line_us / 1000.0f,
           (unsigned long)st.exposure_max, st.exposure_max * line_us / 1000.0f,
           st.gain, st.gain / 16.0f,
           st.hold ? "HELD (deposit)" : st.auto_exposure ? "auto" : "MANUAL");
    if (st.metered) {
        bool in_band = st.mean >= st.target - st.deadband && st.mean <= st.target + st.deadband;
        printf("pit mean %u (target %u +/- %u%s), max %u, clipped %.1f%%%s\n",
               st.mean, st.target, st.deadband, in_band ? ", in band" : "",
               st.max, st.clipped_pct, st.clipped_pct > 2.0f ? " (over 2%)" : "");
    } else {
        printf("pit not metered yet\n");
    }
    printf("white balance %s (R %.2fx, B %.2fx)\n",
           st.awb ? "from the pit" : "sensor's own", st.awb_r / 1024.0f, st.awb_b / 1024.0f);
}

static void help(void)
{
    printf("commands: cam | auto | manual | exp <lines> | gain <16-1023> | awb on|off\n");
}

static void run_command(char *line)
{
    char *cmd = strtok(line, " \t");
    char *arg = strtok(NULL, " \t");
    if (cmd == NULL) {
        return;
    }
    esp_err_t err;
    if (strcasecmp(cmd, "cam") == 0) {
        print_status();
        return;
    } else if (strcasecmp(cmd, "auto") == 0) {
        err = camera_set_auto(true);
    } else if (strcasecmp(cmd, "manual") == 0) {
        err = camera_set_auto(false);
    } else if (strcasecmp(cmd, "exp") == 0 && arg) {
        long v = strtol(arg, NULL, 10);
        if (v <= 0) {
            help();
            return;
        }
        err = camera_set_exposure((uint32_t)v);
    } else if (strcasecmp(cmd, "gain") == 0 && arg) {
        long v = strtol(arg, NULL, 10);
        if (v <= 0) {
            help();
            return;
        }
        err = camera_set_gain((uint16_t)(v > 65535 ? 65535 : v));
    } else if (strcasecmp(cmd, "awb") == 0 && arg) {
        err = camera_set_awb(strcasecmp(arg, "on") == 0);
    } else {
        help();
        return;
    }
    if (err != ESP_OK) {
        printf("couldn't apply that (camera not running?)\n");
        return;
    }
    vTaskDelay(pdMS_TO_TICKS(CAM_CONSOLE_SETTLE_MS));     // let a few frames be metered
    print_status();
}

static void cam_console_task(void *arg)
{
    char line[CAM_CONSOLE_LINE_MAX];
    size_t n = 0;
    while (true) {
        uint8_t c;
        if (uart_read_bytes(CAM_CONSOLE_UART, &c, 1, portMAX_DELAY) != 1) {
            continue;
        }
        if (c == '\r' || c == '\n') {
            if (n > 0) {
                line[n] = '\0';
                printf("\n");
                run_command(line);
                n = 0;
            }
        } else if ((c == '\b' || c == 0x7F) && n > 0) {
            n--;
        } else if (c >= ' ' && n + 1 < sizeof(line)) {
            line[n++] = (char)c;
        }
    }
}

void cam_console_start(void)
{
    // Receive side only: logging keeps writing to this UART as before.
    esp_err_t err = uart_driver_install(CAM_CONSOLE_UART, 256, 0, 0, NULL, 0);
    if (err != ESP_OK && err != ESP_ERR_INVALID_STATE) {    // INVALID_STATE: already installed
        ESP_LOGE(TAG, "uart_driver_install: %s; camera commands unavailable", esp_err_to_name(err));
        return;
    }
    if (xTaskCreate(cam_console_task, "cam_console", CAM_CONSOLE_STACK, NULL,
                    CAM_CONSOLE_PRIORITY, NULL) != pdPASS) {
        ESP_LOGE(TAG, "couldn't create the console task");
        return;
    }
    ESP_LOGI(TAG, "camera commands on the console: type \"cam\" or \"help\"");
}
