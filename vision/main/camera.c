// Camera: open the OV5647 via esp-video, stream continuously while awake, keep the exposure
// right for the pit with a software auto-exposure loop, and hand frames to capture requests.
#include <stdlib.h>
#include <string.h>
#include <fcntl.h>
#include <unistd.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/semphr.h"
#include "esp_attr.h"
#include "esp_log.h"
#include "esp_video_init.h"
#include "esp_video_device.h"
#include "esp_video_ioctl.h"
#include "esp_cam_sensor_types.h"
#include "linux/videodev2.h"
#include "preprocess.h"     // CAMERA_RGB565_SWAP_BYTES
#include "pit_regions.h"    // metering window + the notch/screw rectangles it skips
#include "camera.h"

// SCCB = the camera's I2C control bus. Placeholder: GPIO7/8 is the board's
// internal I2C bus; confirm the camera connector uses it when the board arrives.
#define CAMERA_SCCB_I2C_PORT    0
#define CAMERA_SCCB_SDA_PIN     7
#define CAMERA_SCCB_SCL_PIN     8
#define CAMERA_SCCB_FREQ_HZ     100000
#define CAMERA_RESET_PIN        -1      // Pi-style module: no reset/powerdown lines wired
#define CAMERA_PWDN_PIN         -1

#define CAMERA_BUFFER_COUNT     2

// ---- Software auto-exposure, metered on the pit only ----
// The OV5647's own AEC/AGC averages the whole frame. ~40% of the frame is the dark box border
// around the white pit floor, so it brightened until the floor and coins clipped to 255, and
// neither the sensor driver nor esp_video can restrict it to a window. So the sensor runs on
// manual exposure and gain, and the camera task below steps them from the pit region alone.
#define CAMERA_METER_STEP       8       // sample every 8th pixel each way (~7k samples)
#define CAMERA_CLIP_LEVEL       250     // luma at or above this counts as clipped
#define CAMERA_AE_TARGET        185     // pit mean brightness to aim for (0-255)
#define CAMERA_AE_DEADBAND      10      // +/- around the target: no change, so it doesn't hunt
#define CAMERA_AE_CLIP_MAX_PCT  2.0f    // more clipped samples than this: step down regardless
#define CAMERA_AE_STEP          1.10f   // 10% per update. Smaller than the deadband (175-195 is
                                        // 11% wide), so one step can't jump across it.
#define CAMERA_AE_PERIOD        3       // frames between updates; a new exposure shows up within 2
#define CAMERA_EXPOSURE_DEFAULT 400     // lines (~8 ms), at power-on
#define CAMERA_EXPOSURE_MIN     4       // lines
#define CAMERA_GAIN_MIN         16      // sensor analog gain: 16 = 1.0x
#define CAMERA_GAIN_DEFAULT     CAMERA_GAIN_MIN
#define CAMERA_GAIN_MAX         1023    // the sensor's top (64x): reached only once exposure is maxed
#define CAMERA_VTS_DEFAULT      1093    // frame length in lines, 1280x960 @ 45 fps; read from the sensor
#define CAMERA_FPS              45      // of this sensor mode (for printing exposure in ms)
#define CAMERA_AWB_DEFAULT      true    // white balance from the pit floor; false: the sensor's own

#define CAMERA_START_FRAMES     4       // frames dropped after the stream starts
#define CAMERA_DELIVER_SETTLE   2       // frames after an exposure change before one is handed out
#define CAMERA_CAPTURE_TIMEOUT_MS 1000
#define CAMERA_STOP_TIMEOUT_MS  500
#define CAMERA_TASK_STACK       4096
#define CAMERA_TASK_PRIORITY    6       // above the vision worker (5), below the link (10)

// OV5647 registers (datasheet; exposure/gain layout as in the Linux ov5647 driver).
#define OV5647_REG_AEC_AGC      0x3503  // bit0 manual exposure, bit1 manual gain
#define OV5647_REG_EXPO_HI      0x3500  // exposure in 1/16 lines: [19:16]
#define OV5647_REG_EXPO_MID     0x3501  // [15:8]
#define OV5647_REG_EXPO_LO      0x3502  // [7:0]
#define OV5647_REG_GAIN_HI      0x350A  // gain [9:8]
#define OV5647_REG_GAIN_LO      0x350B  // gain [7:0]
#define OV5647_REG_VTS_HI       0x380E
#define OV5647_REG_VTS_LO       0x380F
#define OV5647_REG_AWB_R_HI     0x3400  // AWB gains, 12 bits each, 0x400 = 1.0x
#define OV5647_REG_AWB_G_HI     0x3402
#define OV5647_REG_AWB_B_HI     0x3404
#define OV5647_REG_AWB_MANUAL   0x3406  // bit0: use the gains above instead of the sensor's AWB
#define OV5647_AWB_UNITY        0x400
#define OV5647_AWB_MIN          0x200   // 0.5x
#define OV5647_AWB_MAX          0x1000  // 4.0x

static const char *TAG = "camera";

static int s_fd = -1;
static uint8_t *s_buf[CAMERA_BUFFER_COUNT];
static size_t s_buf_len[CAMERA_BUFFER_COUNT];

static uint32_t s_vts = CAMERA_VTS_DEFAULT;
static SemaphoreHandle_t s_lock;            // settings, status, capture request
static SemaphoreHandle_t s_capture_done;
static SemaphoreHandle_t s_stopped;
static TaskHandle_t s_task;
static volatile bool s_stop;
static bool s_hold;                         // exposure frozen (a deposit is being evaluated)

typedef struct {
    bool auto_exposure;
    uint32_t exposure;      // lines
    uint16_t gain;          // 16 = 1.0x
    bool awb;
    uint16_t awb_r, awb_b;  // 0x400 = 1.0x
} settings_t;

// Kept across deep sleep (each crow visit is a wake), so a visit starts from the last
// exposure instead of re-converging from the default.
#define CAMERA_SETTINGS_MAGIC   0xCA3E5E78u
RTC_DATA_ATTR static uint32_t s_settings_magic;
RTC_DATA_ATTR static settings_t s_set;

typedef struct {
    uint8_t mean;
    uint8_t max;
    float clipped_pct;
    float r, g, b;          // unclipped means, for white balance (0 if none)
} meter_t;

static meter_t s_last;                      // latest metering
static bool s_metered;
static uint32_t s_frames;

static struct {
    bool pending;
    uint8_t *out;
    size_t *len;
} s_req;

// ---------------------------------------------------------------- sensor registers

// Raw register access through esp_video's passthrough to the esp_cam_sensor driver.
static esp_err_t sensor_reg(bool write, uint16_t reg, uint8_t *val)
{
    esp_cam_sensor_reg_val_t rv = { .regaddr = reg, .value = write ? *val : 0 };
    struct v4l2_ext_control ctrl = {
        .id = write ? ESP_CAM_SENSOR_IOC_S_REG : ESP_CAM_SENSOR_IOC_G_REG,
        .size = sizeof(rv),
        .p_u8 = (uint8_t *)&rv,
    };
    struct v4l2_ext_controls ctrls = {
        .ctrl_class = V4L2_CTRL_CLASS_ESP_CAM_IOCTL,
        .count = 1,
        .controls = &ctrl,
    };
    if (ioctl(s_fd, write ? VIDIOC_S_EXT_CTRLS : VIDIOC_G_EXT_CTRLS, &ctrls) != 0) {
        ESP_LOGE(TAG, "sensor register 0x%04x %s failed", reg, write ? "write" : "read");
        return ESP_FAIL;
    }
    if (!write) {
        *val = (uint8_t)rv.value;
    }
    return ESP_OK;
}

static esp_err_t sensor_write(uint16_t reg, uint8_t val)
{
    return sensor_reg(true, reg, &val);
}

static uint32_t exposure_max(void)
{
    return s_vts - 4;       // longer than the frame minus 4 lines stretches the frame instead
}

static esp_err_t apply_exposure(void)
{
    uint32_t v = s_set.exposure << 4;   // the register counts 1/16 lines
    esp_err_t err = sensor_write(OV5647_REG_EXPO_HI, (v >> 16) & 0x0F);
    err |= sensor_write(OV5647_REG_EXPO_MID, (v >> 8) & 0xFF);
    err |= sensor_write(OV5647_REG_EXPO_LO, v & 0xFF);
    return err;
}

static esp_err_t apply_gain(void)
{
    esp_err_t err = sensor_write(OV5647_REG_GAIN_HI, (s_set.gain >> 8) & 0x03);
    err |= sensor_write(OV5647_REG_GAIN_LO, s_set.gain & 0xFF);
    return err;
}

static esp_err_t apply_awb(void)
{
    if (!s_set.awb) {
        return sensor_write(OV5647_REG_AWB_MANUAL, 0x00);     // back to the sensor's own AWB
    }
    const uint16_t gains[3] = { s_set.awb_r, OV5647_AWB_UNITY, s_set.awb_b };
    const uint16_t regs[3] = { OV5647_REG_AWB_R_HI, OV5647_REG_AWB_G_HI, OV5647_REG_AWB_B_HI };
    esp_err_t err = ESP_OK;
    for (int i = 0; i < 3; i++) {
        err |= sensor_write(regs[i], (gains[i] >> 8) & 0x0F);
        err |= sensor_write(regs[i] + 1, gains[i] & 0xFF);
    }
    err |= sensor_write(OV5647_REG_AWB_MANUAL, 0x01);
    return err;
}

static void clamp_settings(void)
{
    if (s_set.exposure < CAMERA_EXPOSURE_MIN) s_set.exposure = CAMERA_EXPOSURE_MIN;
    if (s_set.exposure > exposure_max()) s_set.exposure = exposure_max();
    if (s_set.gain < CAMERA_GAIN_MIN) s_set.gain = CAMERA_GAIN_MIN;
    if (s_set.gain > CAMERA_GAIN_MAX) s_set.gain = CAMERA_GAIN_MAX;
}

// ---------------------------------------------------------------- metering and control

static inline uint16_t pixel565(const uint8_t *frame, int i)
{
    uint8_t lo = frame[2 * i];
    uint8_t hi = frame[2 * i + 1];
#if CAMERA_RGB565_SWAP_BYTES
    return (uint16_t)((lo << 8) | hi);
#else
    return (uint16_t)((hi << 8) | lo);
#endif
}

static bool in_ignore_rect(int x, int y)
{
    for (size_t i = 0; i < PIT_IGNORE_COUNT; i++) {
        const pit_rect_t *r = &PIT_IGNORE[i];
        if (x >= r->x0 && x <= r->x1 && y >= r->y0 && y <= r->y1) {
            return true;
        }
    }
    return false;
}

// Luma (BT.601, as preprocess.c) over the pit, every 8th pixel, skipping the notch and screws.
static void meter_pit(const uint8_t *frame, meter_t *m)
{
    uint32_t sum = 0, n = 0, max = 0, clipped = 0;
    uint32_t rs = 0, gs = 0, bs = 0, nc = 0;
    for (int y = PIT_Y0; y <= PIT_Y1; y += CAMERA_METER_STEP) {
        for (int x = PIT_X0; x <= PIT_X1; x += CAMERA_METER_STEP) {
            if (in_ignore_rect(x, y)) {
                continue;
            }
            uint16_t p = pixel565(frame, y * CAMERA_WIDTH + x);
            uint32_t r = ((p >> 11) & 0x1F) * 255 / 31;
            uint32_t g = ((p >> 5) & 0x3F) * 255 / 63;
            uint32_t b = (p & 0x1F) * 255 / 31;
            uint32_t luma = (77 * r + 150 * g + 29 * b) >> 8;
            sum += luma;
            n++;
            if (luma > max) max = luma;
            if (luma >= CAMERA_CLIP_LEVEL) {
                clipped++;
            } else if (luma > 40 && r < CAMERA_CLIP_LEVEL && g < CAMERA_CLIP_LEVEL && b < CAMERA_CLIP_LEVEL) {
                rs += r;
                gs += g;
                bs += b;
                nc++;
            }
        }
    }
    m->mean = (uint8_t)(sum / n);
    m->max = (uint8_t)max;
    m->clipped_pct = 100.0f * clipped / n;
    m->r = nc ? (float)rs / nc : 0;
    m->g = nc ? (float)gs / nc : 0;
    m->b = nc ? (float)bs / nc : 0;
}

static uint32_t step_up(uint32_t v)
{
    uint32_t n = (uint32_t)(v * CAMERA_AE_STEP);
    return n > v ? n : v + 1;
}

static uint32_t step_down(uint32_t v)
{
    uint32_t n = (uint32_t)(v / CAMERA_AE_STEP);
    return n < v ? n : (v > 0 ? v - 1 : 0);
}

// One auto-exposure update. Brighter: exposure first, gain only once exposure is maxed.
// Darker: gain first, then exposure. True if anything changed.
static bool ae_step(const meter_t *m)
{
    int dir = 0;
    if (m->clipped_pct > CAMERA_AE_CLIP_MAX_PCT || m->mean > CAMERA_AE_TARGET + CAMERA_AE_DEADBAND) {
        dir = -1;
    } else if (m->mean < CAMERA_AE_TARGET - CAMERA_AE_DEADBAND) {
        dir = 1;
    }
    uint32_t e = s_set.exposure;
    uint32_t g = s_set.gain;
    if (dir > 0) {
        if (s_set.exposure < exposure_max()) {
            s_set.exposure = step_up(s_set.exposure);
        } else {
            s_set.gain = (uint16_t)step_up(s_set.gain);
        }
    } else if (dir < 0) {
        if (s_set.gain > CAMERA_GAIN_MIN) {
            s_set.gain = (uint16_t)step_down(s_set.gain);
        } else {
            s_set.exposure = step_down(s_set.exposure);
        }
    }
    clamp_settings();
    if (s_set.exposure != e) apply_exposure();
    if (s_set.gain != g) apply_gain();
    return s_set.exposure != e || s_set.gain != g;
}

// White balance from the white pit floor: scale R and B so their means match G.
static bool awb_step(const meter_t *m)
{
    if (!s_set.awb || m->r < 1 || m->g < 1 || m->b < 1) {
        return false;
    }
    float r = s_set.awb_r * (m->g / m->r);
    float b = s_set.awb_b * (m->g / m->b);
    uint16_t nr = (uint16_t)(r < OV5647_AWB_MIN ? OV5647_AWB_MIN : r > OV5647_AWB_MAX ? OV5647_AWB_MAX : r);
    uint16_t nb = (uint16_t)(b < OV5647_AWB_MIN ? OV5647_AWB_MIN : b > OV5647_AWB_MAX ? OV5647_AWB_MAX : b);
    if (abs(nr - s_set.awb_r) <= 8 && abs(nb - s_set.awb_b) <= 8) {   // ignore <1% wiggle
        return false;
    }
    s_set.awb_r = nr;
    s_set.awb_b = nb;
    apply_awb();
    return true;
}

// ---------------------------------------------------------------- camera task

static void camera_task(void *arg)
{
    int type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
    for (int i = 0; i < CAMERA_BUFFER_COUNT; i++) {
        struct v4l2_buffer buffer = {
            .type = V4L2_BUF_TYPE_VIDEO_CAPTURE,
            .memory = V4L2_MEMORY_MMAP,
            .index = i
        };
        if (ioctl(s_fd, VIDIOC_QBUF, &buffer) != 0) {
            ESP_LOGE(TAG, "VIDIOC_QBUF failed");
            goto out;
        }
    }
    if (ioctl(s_fd, VIDIOC_STREAMON, &type) != 0) {
        ESP_LOGE(TAG, "VIDIOC_STREAMON failed");
        goto out;
    }

    int since_change = CAMERA_DELIVER_SETTLE;
    int since_meter = 0;
    while (!s_stop) {
        struct v4l2_buffer b = {
            .type = V4L2_BUF_TYPE_VIDEO_CAPTURE,
            .memory = V4L2_MEMORY_MMAP,
        };
        if (ioctl(s_fd, VIDIOC_DQBUF, &b) != 0) {
            ESP_LOGE(TAG, "VIDIOC_DQBUF failed");
            vTaskDelay(pdMS_TO_TICKS(50));
            continue;
        }
        bool good = (b.flags & V4L2_BUF_FLAG_DONE) && !(b.flags & V4L2_BUF_FLAG_ERROR);
        since_change++;
        since_meter++;

        xSemaphoreTake(s_lock, portMAX_DELAY);
        s_frames++;
        if (good && s_frames > CAMERA_START_FRAMES) {
            if (since_meter >= CAMERA_AE_PERIOD && since_change >= CAMERA_AE_PERIOD) {
                meter_pit(s_buf[b.index], &s_last);
                s_metered = true;
                since_meter = 0;
                if (!s_hold) {
                    bool changed = awb_step(&s_last);
                    if (s_set.auto_exposure && ae_step(&s_last)) {
                        changed = true;
                    }
                    if (changed) {
                        since_change = 0;
                    }
                }
            }
            if (s_req.pending && since_change >= CAMERA_DELIVER_SETTLE) {
                memcpy(s_req.out, s_buf[b.index], b.bytesused);
                if (s_req.len) {
                    *s_req.len = b.bytesused;
                }
                s_req.pending = false;
                ESP_LOGI(TAG, "frame captured: pit mean %u, %.1f%% clipped | exposure %lu lines "
                         "(%.1f ms), gain %u/16 | AE %s", s_last.mean, s_last.clipped_pct,
                         (unsigned long)s_set.exposure, s_set.exposure * camera_line_us() / 1000.0f,
                         s_set.gain, s_hold ? "held" : s_set.auto_exposure ? "auto" : "manual");
                xSemaphoreGive(s_capture_done);
            }
        }
        xSemaphoreGive(s_lock);

        if (ioctl(s_fd, VIDIOC_QBUF, &b) != 0) {
            ESP_LOGE(TAG, "VIDIOC_QBUF failed");
        }
    }
    ioctl(s_fd, VIDIOC_STREAMOFF, &type);   // sensor to standby

out:
    s_task = NULL;
    xSemaphoreGive(s_stopped);
    vTaskDelete(NULL);
}

// Called at the end of camera_init(): manual exposure and gain, then start streaming.
static esp_err_t camera_controls_init(void)
{
    s_lock = xSemaphoreCreateMutex();
    s_capture_done = xSemaphoreCreateBinary();
    s_stopped = xSemaphoreCreateBinary();
    if (s_lock == NULL || s_capture_done == NULL || s_stopped == NULL) {
        return ESP_ERR_NO_MEM;
    }
    uint8_t hi;
    uint8_t lo;
    if (sensor_reg(false, OV5647_REG_VTS_HI, &hi) == ESP_OK &&
        sensor_reg(false, OV5647_REG_VTS_LO, &lo) == ESP_OK && ((hi << 8) | lo) > 16) {
        s_vts = (hi << 8) | lo;
    }
    if (s_settings_magic != CAMERA_SETTINGS_MAGIC) {     // power-on: defaults
        s_set = (settings_t){
            .auto_exposure = true,
            .exposure = CAMERA_EXPOSURE_DEFAULT,
            .gain = CAMERA_GAIN_DEFAULT,
            .awb = CAMERA_AWB_DEFAULT,
            .awb_r = OV5647_AWB_UNITY,
            .awb_b = OV5647_AWB_UNITY,
        };
        s_settings_magic = CAMERA_SETTINGS_MAGIC;
    }
    clamp_settings();
    esp_err_t err = sensor_write(OV5647_REG_AEC_AGC, 0x03);    // sensor's own AEC/AGC off
    err |= apply_gain();
    err |= apply_exposure();
    err |= apply_awb();
    ESP_LOGI(TAG, "software AE on the pit (target %u +/- %u): exposure %lu lines (%.1f ms, max %.1f), "
             "gain %u/16, %s", CAMERA_AE_TARGET, CAMERA_AE_DEADBAND, (unsigned long)s_set.exposure,
             s_set.exposure * camera_line_us() / 1000.0f, exposure_max() * camera_line_us() / 1000.0f,
             s_set.gain, s_set.auto_exposure ? "auto" : "manual");

    s_stop = false;
    if (xTaskCreate(camera_task, "camera", CAMERA_TASK_STACK, NULL, CAMERA_TASK_PRIORITY, &s_task) != pdPASS) {
        s_task = NULL;
        return ESP_ERR_NO_MEM;
    }
    return err;
}

// ---------------------------------------------------------------- init

esp_err_t camera_init(void) {
    esp_video_init_csi_config_t csi = {
        .sccb_config = {
            .init_sccb = true,
            .i2c_config = {
                .port = CAMERA_SCCB_I2C_PORT,
                .scl_pin = CAMERA_SCCB_SCL_PIN,
                .sda_pin = CAMERA_SCCB_SDA_PIN
            },
            .freq = CAMERA_SCCB_FREQ_HZ,
        },
        .reset_pin = CAMERA_RESET_PIN,
        .pwdn_pin = CAMERA_PWDN_PIN,
    };
    esp_video_init_config_t cfg = {.csi = &csi};
    esp_err_t init_check = esp_video_init(&cfg);
    if (init_check != ESP_OK) {
        ESP_LOGE(TAG, "esp_video_init failed: %s", esp_err_to_name(init_check));
        return init_check;
    }
    s_fd = open(ESP_VIDEO_MIPI_CSI_DEVICE_NAME, O_RDONLY);
    if (s_fd < 0) {
        ESP_LOGE(TAG, "failed to open %s", ESP_VIDEO_MIPI_CSI_DEVICE_NAME);
        return ESP_FAIL;
    }
    struct v4l2_format fmt = {
        .type = V4L2_BUF_TYPE_VIDEO_CAPTURE,
        .fmt.pix.width = CAMERA_WIDTH,
        .fmt.pix.height = CAMERA_HEIGHT,
        .fmt.pix.pixelformat = V4L2_PIX_FMT_RGB565,
    };
    int ioctl_check = ioctl(s_fd, VIDIOC_S_FMT, &fmt);
    if (ioctl_check != 0) {
        ESP_LOGE(TAG, "VIDIOC_S_FMT failed");
        return ESP_FAIL;
    }
    struct v4l2_requestbuffers reqbufs = {
        .count = CAMERA_BUFFER_COUNT,
	    .type = V4L2_BUF_TYPE_VIDEO_CAPTURE,		/* enum v4l2_buf_type */
		.memory = V4L2_MEMORY_MMAP		/* enum v4l2_memory */
            /*  .capabilities;
            __u8			flags;
            __u8			reserved[3];
            */
    };



    int reqbufs_check = ioctl(s_fd, VIDIOC_REQBUFS, &reqbufs);
    if (reqbufs_check != 0) {
        ESP_LOGE(TAG, "VIDIOC_REQBUFS failed");
        return ESP_FAIL;
    }
    if (reqbufs.count != CAMERA_BUFFER_COUNT) {
        ESP_LOGE(TAG, "VIDIOC_REQBUFS returned less (or more?) than CAMERA_BUFFER_COUNT buffers");
        return ESP_FAIL;
    }
    for (int i = 0; i < CAMERA_BUFFER_COUNT; i++) {
        struct v4l2_buffer querybuf = {
        .type = V4L2_BUF_TYPE_VIDEO_CAPTURE,
        .memory = V4L2_MEMORY_MMAP,
        .index = i
        };
        int querybuf_check = ioctl(s_fd, VIDIOC_QUERYBUF, &querybuf);
        if (querybuf_check != 0) {
        ESP_LOGE(TAG, "VIDIOC_QUERYBUF failed");
        return ESP_FAIL;
        }
        void* bufptr;
        bufptr = mmap(NULL, querybuf.length, PROT_READ | PROT_WRITE, MAP_SHARED, s_fd, querybuf.m.offset);
        if (bufptr == MAP_FAILED) {
            ESP_LOGE(TAG, "mmap of buffer %d failed", i);
            return ESP_FAIL;
        }
        s_buf[i] = bufptr;
        s_buf_len[i] = querybuf.length;

    }

    return camera_controls_init();
}

// ---------------------------------------------------------------- public API

esp_err_t camera_capture(uint8_t *out, size_t out_size, size_t *len) {
    if (out_size < CAMERA_FRAME_BYTES || s_task == NULL) {return ESP_FAIL;}

    xSemaphoreTake(s_lock, portMAX_DELAY);
    xSemaphoreTake(s_capture_done, 0);      // clear a late "done" from a timed-out request
    s_req.out = out;
    s_req.len = len;
    s_req.pending = true;
    xSemaphoreGive(s_lock);

    if (xSemaphoreTake(s_capture_done, pdMS_TO_TICKS(CAMERA_CAPTURE_TIMEOUT_MS)) == pdTRUE) {
        return ESP_OK;
    }
    xSemaphoreTake(s_lock, portMAX_DELAY);
    s_req.pending = false;                  // the task won't touch out after this
    xSemaphoreGive(s_lock);
    ESP_LOGE(TAG, "no frame within %d ms", CAMERA_CAPTURE_TIMEOUT_MS);
    return ESP_FAIL;
}

void camera_ae_hold(bool hold)
{
    if (s_lock == NULL) return;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    s_hold = hold;
    xSemaphoreGive(s_lock);
}

void camera_get_status(camera_status_t *st)
{
    if (s_lock) xSemaphoreTake(s_lock, portMAX_DELAY);
    *st = (camera_status_t){
        .running = s_task != NULL,
        .auto_exposure = s_set.auto_exposure,
        .hold = s_hold,
        .exposure = s_set.exposure,
        .exposure_max = exposure_max(),
        .gain = s_set.gain,
        .awb = s_set.awb,
        .awb_r = s_set.awb_r,
        .awb_b = s_set.awb_b,
        .metered = s_metered,
        .mean = s_last.mean,
        .max = s_last.max,
        .clipped_pct = s_last.clipped_pct,
        .target = CAMERA_AE_TARGET,
        .deadband = CAMERA_AE_DEADBAND,
        .frames = s_frames,
    };
    if (s_lock) xSemaphoreGive(s_lock);
}

static esp_err_t change(bool *auto_exposure, uint32_t *exposure, uint16_t *gain, bool *awb)
{
    if (s_fd < 0 || s_lock == NULL) return ESP_FAIL;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    if (auto_exposure) s_set.auto_exposure = *auto_exposure;
    if (exposure) s_set.exposure = *exposure;
    if (gain) s_set.gain = *gain;
    if (awb && *awb != s_set.awb) {
        s_set.awb = *awb;
        s_set.awb_r = OV5647_AWB_UNITY;     // restart from neutral
        s_set.awb_b = OV5647_AWB_UNITY;
    }
    clamp_settings();
    esp_err_t err = apply_exposure();
    err |= apply_gain();
    err |= apply_awb();
    xSemaphoreGive(s_lock);
    return err;
}

esp_err_t camera_set_auto(bool on)
{
    return change(&on, NULL, NULL, NULL);
}

esp_err_t camera_set_exposure(uint32_t lines)
{
    bool manual = false;
    return change(&manual, &lines, NULL, NULL);
}

esp_err_t camera_set_gain(uint16_t gain)
{
    bool manual = false;
    return change(&manual, NULL, &gain, NULL);
}

esp_err_t camera_set_awb(bool on)
{
    return change(NULL, NULL, NULL, &on);
}

void camera_stop(void)
{
    if (s_task == NULL) return;
    s_stop = true;
    if (xSemaphoreTake(s_stopped, pdMS_TO_TICKS(CAMERA_STOP_TIMEOUT_MS)) != pdTRUE) {
        ESP_LOGW(TAG, "camera task didn't stop in time");
    }
}

float camera_line_us(void)
{
    return 1000000.0f / (CAMERA_FPS * (float)s_vts);
}
