// Firmware updates over Wi-Fi for the main ESP32, for when the junction box is closed up.
// See wifi_ota.c for the whole procedure; components/wifi_ota/ota_upload.ps1 is the laptop side.
// Same design as the vision board's vision/components/wifi_ota (native Wi-Fi here, no C6).
#pragma once

// Call first thing in app_main(), before anything that could crash.
//
// Deep-sleep wake (a crow visit): returns at once, Wi-Fi stays off.
// Any other boot (power-on, reset button, crash, after an update): opens the update access
// point in a background task for 5 minutes and returns at once; everything else runs alongside.
// Boot loop (3 crashes in a row, each within a minute of boot): never returns. The board stays
// in the update window instead of running into the same crash, so a fixed build can be uploaded.
void wifi_ota_start(void);
