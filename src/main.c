#include <stdio.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "esp_log.h"
#include "logging.h"
#include "i2c_bus.h"
#include "mcp23017.h"
#include "gate.h"
#include "weight.h"
#include "pir.h"
#include "servo.h"
#include "solenoid.h"
#include "buzzer.h"
#include "event_bus.h"
#include "state_machine.h"
#include "tests.h"
#include "selftest.h"
#include "wifi_ota.h"
#include "cal_console.h"
#include "esp_sleep.h"
#include "esp_random.h"
#include "nvs_flash.h"
#include "config.h"
#include "vision_link.h"


static const char *TAG = "crowbox";

void app_main(void) {
    wifi_ota_start();          // Wi-Fi update window, 5 min after power-up (not on deep-sleep wakes). Keep first.
    cal_console_check();       // type "cal" within 5 s of boot for the calibration console (not on deep-sleep wakes)

    // Power-on self-test. It sets up I2C, the MCP and the vision UART on its own, so it can't
    // run in the same boot as the normal startup below: swap it in for the block below instead.
    // selftest_run();            // -> serial + Notehub (selftest.qo)
    // return;

    // ---- Normal startup ----
    bool woke = esp_sleep_get_wakeup_cause() == ESP_SLEEP_WAKEUP_EXT0;   // PIR woke us from deep sleep

    nvs_flash_init();          // usually already done by wifi_ota_start; harmless if so
    config_init();
    // VIDEO DEMO: let the vision board's verdict decide deposits (3 = CV_STRICTNESS_LEVEL in cv.c).
    // With no model.espdl on the SD card, the P4 uses the blob detector. RAM only, not saved to
    // NVS. Delete this line to go back to weight-only (0).
    g_config.stage1_validation_strictness = 3;
    event_bus_init();          // before anything that posts events (weight task, PIR ISR)
    i2c_bus_init();
    mcp23017_init();
    if (!woke) gate_home();    // 12 s. Skipped on wakes: every visit closes the gate before sleeping
    servo_init();
    buzzer_init();
    vision_link_init();
    weight_init(WEIGHT_SENSOR_DEPOSIT);
    weight_init(WEIGHT_SENSOR_REWARD);
    pir_init();
    srand(esp_random());
    state_machine_start();

    log_boot(g_config.stage, g_config.successful_deposit_count);
    ESP_LOGI(TAG, "ready (%s)", woke ? "PIR wake" : "power-on");

    if (woke) {
        pir_post_arrival_event();  // the PIR edge that woke us happened before the ISR existed
    }
}
