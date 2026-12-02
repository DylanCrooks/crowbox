// Serial commands for tuning the camera exposure live (see cam_console.c).
#pragma once

// Starts a low-priority task reading commands from the console UART. Call after vision_init().
void cam_console_start(void);
