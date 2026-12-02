#include "weight.h"
#include "driver/gpio.h"
#include "pinout.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/semphr.h"
#include <stdint.h>
#include "esp_timer.h"
#include "esp_log.h"
#include "esp_system.h"
#include "esp_attr.h"
#include "nvs.h"
#include <math.h>
#include "event_bus.h"

// Calibration: offset (raw counts with nothing on the cell) and scale (raw counts per gram),
// per load cell. The scale comes from NVS, set once with the serial console
// ("lc <id> tare" then "lc <id> cal <grams>"). The offset is re-measured at every power-on
// boot (auto-tare) to follow drift, and reused across deep-sleep wakes.
#define WEIGHT_NVS_NAMESPACE    "calib"
#define DEFAULT_SCALE           1000.0f   // rough guess for a 1 kg cell; calibrate it
#define TARE_SAMPLES            20        // ~2 s at the HX711's 10 samples/s
#define MAX_BOOT_TARE_SHIFT_G   20.0f     // a bigger jump than this at boot = something on the scale
#define RTC_TARE_MAGIC          0x7A4E0C11u
#define TIMEOUT_MS 20000
#define MINIMUM_OBJECT_WEIGHT_GRAMS 1.0f
#define MINIMUM_REWARD_WEIGHT_GRAMS 1.0f
#define BUFFER_ARRAY_SIZE 10
#define VARIANCE_SETTLED_MAX 0.5f
#define WEIGHT_TASK_STACK_SIZE 4096

static void deposit_weight_read_task_function(void *arg);

#define WEIGHT_TAG "weight"

static int32_t s_offset[2];                 // raw counts with an empty cell
static float   s_scale[2] = { DEFAULT_SCALE, DEFAULT_SCALE };
static int32_t s_saved_offset[2];           // offset stored with the last calibration
static bool    s_scale_saved[2];            // scale came from NVS, not the default
// One reader at a time per HX711: the deposit task polls the pit cell continuously, and the
// state machine re-tares it after each trapdoor close. Interleaved clock pulses corrupt both.
static SemaphoreHandle_t s_hx_mutex[2];

// Boot tare survives deep sleep, so a crow visit (deep-sleep wake) doesn't re-tare with a
// crow, a deposit, or staged food on the scale. Reset at power-on.
RTC_DATA_ATTR static uint32_t s_rtc_magic;
RTC_DATA_ATTR static int32_t  s_rtc_offset[2];

static const char *sensor_name(weight_sensor_t s) {
    return s == WEIGHT_SENSOR_DEPOSIT ? "pit" : "reward";
}

static gpio_num_t dout_pin_of(weight_sensor_t s) {
    return s == WEIGHT_SENSOR_DEPOSIT ? PIN_HX711_1_DOUT : PIN_HX711_2_DOUT;
}

static void load_calibration(weight_sensor_t s) {
    s_scale[s] = DEFAULT_SCALE;
    s_scale_saved[s] = false;
    s_saved_offset[s] = 0;
    nvs_handle_t h;
    if (nvs_open(WEIGHT_NVS_NAMESPACE, NVS_READONLY, &h) != ESP_OK) return;
    char key[16];
    float scale;
    size_t len = sizeof scale;
    snprintf(key, sizeof key, "lc%d_scale", (int)s);
    if (nvs_get_blob(h, key, &scale, &len) == ESP_OK && len == sizeof scale && scale != 0.0f) {
        s_scale[s] = scale;
        s_scale_saved[s] = true;
    }
    snprintf(key, sizeof key, "lc%d_off", (int)s);
    nvs_get_i32(h, key, &s_saved_offset[s]);
    nvs_close(h);
}

void weight_hw_init(weight_sensor_t sensor) {
    gpio_num_t sck = sensor == WEIGHT_SENSOR_DEPOSIT ? PIN_HX711_1_SCK : PIN_HX711_2_SCK;
    gpio_num_t dout = dout_pin_of(sensor);
    gpio_reset_pin(sck);
    gpio_reset_pin(dout);
    gpio_config_t sck_conf  = { .pin_bit_mask = 1ULL << sck,  .mode = GPIO_MODE_OUTPUT };
    gpio_config_t dout_conf = { .pin_bit_mask = 1ULL << dout, .mode = GPIO_MODE_INPUT,
                                .pull_up_en = GPIO_PULLUP_ENABLE };
    gpio_config(&sck_conf);
    gpio_config(&dout_conf);
    gpio_set_level(sck, 0);                 // SCK held high > 60 us powers the HX711 down
    if (s_hx_mutex[sensor] == NULL) s_hx_mutex[sensor] = xSemaphoreCreateMutex();
    load_calibration(sensor);
    s_offset[sensor] = s_saved_offset[sensor];
}

bool weight_read_average(weight_sensor_t sensor, int samples, float *mean_raw, float *sd_raw) {
    gpio_num_t dout = dout_pin_of(sensor);
    double sum = 0, sumsq = 0;
    int got = 0;
    for (int i = 0; i < samples; i++) {
        int64_t t0 = esp_timer_get_time();
        while (gpio_get_level(dout) != 0) {             // wait for "data ready" (10 SPS)
            // 1 s: a sample comes every 100 ms, but right after power-up / waking from power-down
            // (SCK high) the HX711 takes ~400 ms to settle, and 400 ms here lost that race at boot.
            if (esp_timer_get_time() - t0 > 1000000) return false;
            vTaskDelay(1);
        }
        int32_t v = weight_read_raw(sensor);
        sum += v;
        sumsq += (double)v * v;
        got++;
    }
    if (got == 0) return false;
    double mean = sum / got;
    double var = sumsq / got - mean * mean;
    if (mean_raw) *mean_raw = (float)mean;
    if (sd_raw) *sd_raw = var > 0 ? (float)sqrt(var) : 0.0f;
    return true;
}

bool weight_tare(weight_sensor_t sensor) {
    float mean;
    if (!weight_read_average(sensor, TARE_SAMPLES, &mean, NULL)) return false;
    s_offset[sensor] = (int32_t)lroundf(mean);
    s_rtc_offset[sensor] = s_offset[sensor];    // later deep-sleep wakes keep this tare
    return true;
}

bool weight_calibrate(weight_sensor_t sensor, float grams, float *scale_out) {
    if (grams <= 0) return false;
    float mean;
    if (!weight_read_average(sensor, TARE_SAMPLES, &mean, NULL)) return false;
    float scale = (mean - (float)s_offset[sensor]) / grams;
    if (fabsf(scale) < 1.0f) return false;              // reading barely moved: wrong cell or no weight
    nvs_handle_t h;
    if (nvs_open(WEIGHT_NVS_NAMESPACE, NVS_READWRITE, &h) != ESP_OK) return false;
    char key[16];
    snprintf(key, sizeof key, "lc%d_scale", (int)sensor);
    bool ok = nvs_set_blob(h, key, &scale, sizeof scale) == ESP_OK;
    snprintf(key, sizeof key, "lc%d_off", (int)sensor);
    ok = ok && nvs_set_i32(h, key, s_offset[sensor]) == ESP_OK && nvs_commit(h) == ESP_OK;
    nvs_close(h);
    if (!ok) return false;
    s_scale[sensor] = scale;
    s_scale_saved[sensor] = true;
    s_saved_offset[sensor] = s_offset[sensor];
    if (scale_out) *scale_out = scale;
    return true;
}

void weight_get_calibration(weight_sensor_t sensor, int32_t *offset, float *scale, bool *saved) {
    if (offset) *offset = s_offset[sensor];
    if (scale) *scale = s_scale[sensor];
    if (saved) *saved = s_scale_saved[sensor];
}

// Power-on: tare from the empty cell, unless the reading jumped by more than
// MAX_BOOT_TARE_SHIFT_G from the calibrated offset (then something is probably sitting on
// it, so keep the calibrated offset). Deep-sleep wake: reuse the tare from power-on.
static void boot_tare(weight_sensor_t s) {
    bool woke = esp_reset_reason() == ESP_RST_DEEPSLEEP && s_rtc_magic == RTC_TARE_MAGIC;
    if (woke) {
        s_offset[s] = s_rtc_offset[s];
        ESP_LOGI(WEIGHT_TAG, "%s: deep-sleep wake, keeping the boot tare (offset %ld)",
                 sensor_name(s), (long)s_offset[s]);
        return;
    }
    float mean;
    if (!weight_read_average(s, TARE_SAMPLES, &mean, NULL)) {
        ESP_LOGE(WEIGHT_TAG, "%s: auto-tare failed (HX711 not responding), using saved offset %ld",
                 sensor_name(s), (long)s_offset[s]);
    } else {
        int32_t tare = (int32_t)lroundf(mean);
        float shift_g = s_scale_saved[s] ? fabsf((float)(tare - s_saved_offset[s]) / s_scale[s]) : 0.0f;
        if (s_scale_saved[s] && shift_g > MAX_BOOT_TARE_SHIFT_G) {
            ESP_LOGW(WEIGHT_TAG, "%s: boot reading is %.0f g off the calibrated zero; something on the "
                     "scale? Keeping the calibrated offset %ld", sensor_name(s), shift_g, (long)s_offset[s]);
        } else {
            s_offset[s] = tare;
            ESP_LOGI(WEIGHT_TAG, "%s: auto-tared, offset %ld", sensor_name(s), (long)tare);
        }
    }
    s_rtc_offset[s] = s_offset[s];
    s_rtc_magic = RTC_TARE_MAGIC;
}





// weight_init
// For the given sensor, configure:
//   SCK pin as GPIO_MODE_OUTPUT (gpio_set_direction)
//   DOUT pin as GPIO_MODE_INPUT with pull-up (gpio_set_direction + gpio_set_pull_mode)
// Use a helper or if/else to pick the right SCK/DOUT pair from pinout.h based on sensor.
void weight_init(weight_sensor_t sensor) {
    weight_hw_init(sensor);                 // pins + saved calibration
    if (!s_scale_saved[sensor]) {
        ESP_LOGW(WEIGHT_TAG, "%s: no saved calibration, using the default scale (%.0f counts/g): "
                 "grams are only a rough guess until calibrated", sensor_name(sensor), DEFAULT_SCALE);
    }
    boot_tare(sensor);                      // before the read task starts using the offset

    if (sensor == WEIGHT_SENSOR_DEPOSIT) {
    xTaskCreate(deposit_weight_read_task_function, "weight_deposit", WEIGHT_TASK_STACK_SIZE, NULL, 4, NULL);
    }
    /*
    if (sensor == WEIGHT_SENSOR_REWARD) {
    xTaskCreate()
    }
    
    
    */
    
    
}



// weight_read_raw
// Step 1: poll DOUT (gpio_get_level) until it goes LOW — HX711 signals ready.
//         Add a timeout loop so it doesn't hang forever if sensor is disconnected.
// Step 2: loop 24 times:
//           set SCK high (gpio_set_level)
//           read DOUT bit — shift into a uint32_t result MSB first: result = (result << 1) | bit
//           set SCK low
// Step 3: one more SCK pulse (high then low) to complete 25 pulses total (sets gain 128)
// Step 4: sign-extend 24-bit to int32_t:
//           if (result & 0x800000) result |= 0xFF000000;
//         This handles negative weights (load cell compressed rather than stretched).
int32_t weight_read_raw(weight_sensor_t sensor) {
    gpio_num_t dout_pin;
    gpio_num_t sck_pin;
    if (sensor == WEIGHT_SENSOR_DEPOSIT){sck_pin = PIN_HX711_1_SCK; dout_pin = PIN_HX711_1_DOUT;};
    if (sensor == WEIGHT_SENSOR_REWARD){sck_pin = PIN_HX711_2_SCK; dout_pin = PIN_HX711_2_DOUT;};
    SemaphoreHandle_t mtx = s_hx_mutex[sensor];
    if (mtx) xSemaphoreTake(mtx, portMAX_DELAY);
    uint32_t polling_start_time_ms = (esp_timer_get_time() / 1000);
    uint32_t current_time_ms;
    int32_t result_val = 0;
    bool exceeding_timeout = false;
    while (!exceeding_timeout){
        int dout_level = gpio_get_level(dout_pin);
        if (dout_level == 0) {
            // do logic shiz, break and end. 
            for (int i = 0; i < 24; i++) {
                gpio_set_level(sck_pin, 1);
                bool dout_val = gpio_get_level(dout_pin);
                result_val = (result_val << 1) | dout_val;
                gpio_set_level(sck_pin, 0);
            };
            //set gain 128 
            gpio_set_level(sck_pin, 1);
            gpio_set_level(sck_pin, 0);
            if (result_val & 0x800000) {result_val |= 0xFF000000;};
            break;
        }
        else if (dout_level != 0) {
            current_time_ms = (esp_timer_get_time() / 1000);
            if (current_time_ms - polling_start_time_ms > 200) {
                exceeding_timeout = true; 
            }
        };
    }
    if (mtx) xSemaphoreGive(mtx);
    return result_val;
};

// weight_read_grams
// Formula: (raw - offset) / scale, with this sensor's boot tare offset and calibrated scale
// (raw counts per gram, from NVS). raw = (grams * scale) + offset.
// Returns float grams. Negative = lighter than tare (normal variation, treat as 0).
float weight_read_grams(weight_sensor_t sensor) {
    int32_t raw = weight_read_raw(sensor);
    return (float)(raw - s_offset[sensor]) / s_scale[sensor];
};

typedef struct {
    float items[BUFFER_ARRAY_SIZE];
    int front;
    int rear;
    int count;
} Queue;

static void init_queue(Queue *q) {
    q->front = 0;
    q->rear = 0;
    q->count = 0;
}

static bool isFull(Queue *q){
    if (q->count == BUFFER_ARRAY_SIZE) {
        return true;
    }
    else {return false;}
}

static bool isEmpty(Queue *q){
    if (q->count == 0) {
        return true;
    }
    else {
        return false;
    }
}

static bool enqueue(Queue *q, float value){
    q->items[q->rear] = value;
    q->rear = (q->rear + 1) % BUFFER_ARRAY_SIZE;
    if (q->count < BUFFER_ARRAY_SIZE) {q->count++;}
    return true;
}

static bool dequeue(Queue *q, float *out_value){
    if (isEmpty(q)) {
        return false;
    }
    else {
        *out_value = q->items[q->front];
        q->front = (q->front + 1) % BUFFER_ARRAY_SIZE;
        q->count--;
        return true;
    }
}

static float buffer_avg(Queue *q) {
    float avg = 0.0f;

    for (int i = 0; i < BUFFER_ARRAY_SIZE; i++){
        avg += q->items[i];
    }
    avg = avg / BUFFER_ARRAY_SIZE;
    return avg;
}

static float variance_buffer(Queue *q) {
    float avg = buffer_avg(q);
    float sum = 0.0f;
    for (int i = 0; i < BUFFER_ARRAY_SIZE; i++) {
        sum += ((q->items[i] - avg)*(q->items[i] - avg)); 
    }
    return (sum/(BUFFER_ARRAY_SIZE-1));
}


static void deposit_weight_read_task_function(void *arg){
    float weight;
    Queue q;
    init_queue(&q);
    bool s_settled_posted = false;
    bool s_detected_posted = false;
    bool s_baseline_posted = false;
    //need to store last x number of weights to find if weight has settled.
    while(1){
    weight = weight_read_grams(WEIGHT_SENSOR_DEPOSIT);
        enqueue(&q, weight);
        if ((q.count == BUFFER_ARRAY_SIZE) && (variance_buffer(&q) <= VARIANCE_SETTLED_MAX) && (buffer_avg(&q) >= MINIMUM_OBJECT_WEIGHT_GRAMS))
        {
            float avg = buffer_avg(&q);
            crowbox_event_msg_t event_msg = {
                .type         = EVENT_DEPOSIT_WEIGHT_SETTLED,
                .value        = (int32_t)avg,   // truncates to whole grams — precision lost
                .timestamp_ms = (esp_timer_get_time() / 1000),
            };
            if (!s_settled_posted) {
            event_bus_post(event_msg);
            s_settled_posted = true;
            }
        }
        // deposit weight detected
        else if (weight >= MINIMUM_OBJECT_WEIGHT_GRAMS)
        {
            crowbox_event_msg_t event_msg = {
                .type         = EVENT_DEPOSIT_WEIGHT_DETECTED,
                .value        = (int32_t)weight,
                .timestamp_ms = (esp_timer_get_time() / 1000),
            };
            if (!s_detected_posted) {
            event_bus_post(event_msg);
            s_detected_posted = true;
            s_baseline_posted = false;
            }
            
        }
        else if ((q.count == BUFFER_ARRAY_SIZE) && (variance_buffer(&q) <= VARIANCE_SETTLED_MAX) && (buffer_avg(&q) < MINIMUM_OBJECT_WEIGHT_GRAMS)) {
            crowbox_event_msg_t event_msg = {
                .type         = EVENT_DEPOSIT_WEIGHT_BASELINE,
                .value        = 0,
                .timestamp_ms = (esp_timer_get_time() / 1000),
            };
            if (!s_baseline_posted) {
            event_bus_post(event_msg);
            s_baseline_posted = true;
            s_detected_posted = false;
            s_settled_posted = false;
            }
        }
        vTaskDelay(pdMS_TO_TICKS(100));
    }
}

bool weight_reward_tray_is_empty(void) {
    return weight_read_grams(WEIGHT_SENSOR_REWARD) < MINIMUM_REWARD_WEIGHT_GRAMS;
}





