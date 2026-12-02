// Pit geometry in 1280x960 camera-frame pixels (inclusive), measured from bench photos.
// Shared by the exposure metering (camera.c) and the blob classifier's ignore mask
// (classify_blob.c), so both skip the same fixed features. Plain C: the laptop tests use it too.
#pragma once

#define PIT_FRAME_WIDTH     1280    // the frame these coordinates are measured in

// The pit floor: what auto-exposure meters on.
#define PIT_X0              400
#define PIT_X1              1080
#define PIT_Y0              100
#define PIT_Y1              760

typedef struct {
    int x0, y0, x1, y1;
} pit_rect_t;

// Fixed features that differ from the floor: never metered, never part of a detected blob.
static const pit_rect_t PIT_IGNORE[] = {
    { 810, 140, 900, 230 },     // notch at the top-right of the back wall
    { 730, 540, 770, 610 },     // the two screw heads
};
#define PIT_IGNORE_COUNT    (sizeof(PIT_IGNORE) / sizeof(PIT_IGNORE[0]))
