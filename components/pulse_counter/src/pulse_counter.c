/* pulse_counter.c
 *
 * Reed contact pulse counter for Kromschroeder BK-G40 gas meter.
 *
 * Pulse spec (BK-G40):
 *   - Type:     Reed contact (dry contact, passive)
 *   - Weight:   0.1 m³/pulse (default, configurable)
 *   - Min duration: 125 ms
 *   - Max rate: 4 Hz
 *
 * Wiring:
 *   Reed terminal A → GPIO5 (D5 on Adafruit ESP32-S3 Feather)
 *   Reed terminal B → GND
 *   Internal pull-up enabled; add 100 nF cap to GND for noise filtering.
 *
 * Debounce: any pulse within 50 ms of the previous is discarded in the ISR.
 */

#include <string.h>

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "driver/gpio.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "nvs_flash.h"
#include "nvs.h"

#include "pulse_counter.h"

static const char *TAG = "PULSE_CTR";

/* ── NVS ── */
#define NVS_NAMESPACE       "gas_cfg"
#define NVS_KEY_COUNT_HI    "count_hi"      /* upper 32 bits of uint64 */
#define NVS_KEY_COUNT_LO    "count_lo"      /* lower 32 bits of uint64 */
#define NVS_KEY_PULSE_W     "pulse_w"       /* pulse weight * 10000 (fixed point) */
#define NVS_KEY_TODAY_HI    "today_hi"
#define NVS_KEY_TODAY_LO    "today_lo"

/* ── Defaults ── */
#define DEFAULT_PULSE_WEIGHT_M3     0.1f    /* BK-G40: 0.1 m³/pulse */
#define DEBOUNCE_US                 50000   /* 50 ms */
#define NVS_SAVE_INTERVAL_PULSES    10      /* save every 10 pulses */

/* ── Flow rate sliding window ── */
#define FLOW_WINDOW_SLOTS   16              /* store last 16 pulse timestamps */

/* ── State ── */
static volatile uint64_t s_count       = 0;  /* cumulative since factory reset */
static volatile uint64_t s_count_today = 0;  /* resets at midnight */
static float    s_pulse_weight         = DEFAULT_PULSE_WEIGHT_M3;

static volatile int64_t  s_last_pulse_us = 0;   /* for debounce */
static volatile uint32_t s_save_counter  = 0;

/* Flow rate ring buffer */
static volatile int64_t s_pulse_times[FLOW_WINDOW_SLOTS];
static volatile int      s_pulse_head = 0;

static portMUX_TYPE s_mux = portMUX_INITIALIZER_UNLOCKED;

/* ── ISR ── */
static void IRAM_ATTR pulse_isr_handler(void *arg)
{
    int64_t now = esp_timer_get_time();

    portENTER_CRITICAL_ISR(&s_mux);

    /* Debounce: ignore if too soon after last pulse */
    if ((now - s_last_pulse_us) < DEBOUNCE_US) {
        portEXIT_CRITICAL_ISR(&s_mux);
        return;
    }
    s_last_pulse_us = now;

    s_count++;
    s_count_today++;
    s_save_counter++;

    /* Record timestamp in ring buffer for flow rate */
    s_pulse_times[s_pulse_head] = now;
    s_pulse_head = (s_pulse_head + 1) % FLOW_WINDOW_SLOTS;

    portEXIT_CRITICAL_ISR(&s_mux);

    /* Trigger NVS save periodically (done in main task via save_counter) */
}

/* ── NVS helpers ── */
static void load_from_nvs(void)
{
    nvs_handle_t h;
    if (nvs_open(NVS_NAMESPACE, NVS_READONLY, &h) != ESP_OK) return;

    uint32_t hi = 0, lo = 0;
    nvs_get_u32(h, NVS_KEY_COUNT_HI, &hi);
    nvs_get_u32(h, NVS_KEY_COUNT_LO, &lo);
    s_count = ((uint64_t)hi << 32) | lo;

    nvs_get_u32(h, NVS_KEY_TODAY_HI, &hi);
    nvs_get_u32(h, NVS_KEY_TODAY_LO, &lo);
    s_count_today = ((uint64_t)hi << 32) | lo;

    uint32_t pw_fixed = 0;
    if (nvs_get_u32(h, NVS_KEY_PULSE_W, &pw_fixed) == ESP_OK && pw_fixed > 0) {
        s_pulse_weight = pw_fixed / 10000.0f;
    }

    nvs_close(h);
    ESP_LOGI(TAG, "Loaded: count=%llu, today=%llu, pulse_weight=%.4f m3",
             (unsigned long long)s_count, (unsigned long long)s_count_today, s_pulse_weight);
}

void pulse_counter_save_nvs(void)
{
    nvs_handle_t h;
    if (nvs_open(NVS_NAMESPACE, NVS_READWRITE, &h) != ESP_OK) return;

    portENTER_CRITICAL(&s_mux);
    uint64_t count       = s_count;
    uint64_t count_today = s_count_today;
    portEXIT_CRITICAL(&s_mux);

    nvs_set_u32(h, NVS_KEY_COUNT_HI, (uint32_t)(count >> 32));
    nvs_set_u32(h, NVS_KEY_COUNT_LO, (uint32_t)(count & 0xFFFFFFFF));
    nvs_set_u32(h, NVS_KEY_TODAY_HI, (uint32_t)(count_today >> 32));
    nvs_set_u32(h, NVS_KEY_TODAY_LO, (uint32_t)(count_today & 0xFFFFFFFF));
    nvs_set_u32(h, NVS_KEY_PULSE_W,  (uint32_t)(s_pulse_weight * 10000.0f));
    nvs_commit(h);
    nvs_close(h);
}

/* ── Public API ── */

esp_err_t pulse_counter_init(int gpio_num)
{
    memset((void *)s_pulse_times, 0, sizeof(s_pulse_times));
    load_from_nvs();

    gpio_config_t cfg = {
        .pin_bit_mask = (1ULL << gpio_num),
        .mode         = GPIO_MODE_INPUT,
        .pull_up_en   = GPIO_PULLUP_ENABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type    = GPIO_INTR_NEGEDGE,   /* falling = contact closes */
    };
    esp_err_t ret = gpio_config(&cfg);
    if (ret != ESP_OK) return ret;

    ret = gpio_install_isr_service(0);
    if (ret != ESP_OK && ret != ESP_ERR_INVALID_STATE) return ret;

    ret = gpio_isr_handler_add(gpio_num, pulse_isr_handler, NULL);
    if (ret != ESP_OK) return ret;

    ESP_LOGI(TAG, "Pulse counter ready on GPIO%d (weight=%.3f m3/pulse)",
             gpio_num, s_pulse_weight);
    return ESP_OK;
}

uint64_t pulse_counter_get_count(void)
{
    portENTER_CRITICAL(&s_mux);
    uint64_t c = s_count;
    portEXIT_CRITICAL(&s_mux);
    return c;
}

float pulse_counter_get_volume_m3(void)
{
    return (float)pulse_counter_get_count() * s_pulse_weight;
}

float pulse_counter_get_volume_today_m3(void)
{
    portENTER_CRITICAL(&s_mux);
    uint64_t t = s_count_today;
    portEXIT_CRITICAL(&s_mux);
    return (float)t * s_pulse_weight;
}

float pulse_counter_get_flow_rate_m3h(void)
{
    int64_t now = esp_timer_get_time();

    portENTER_CRITICAL(&s_mux);
    /* Count pulses within the last 60 seconds */
    int count = 0;
    int64_t oldest = now;
    for (int i = 0; i < FLOW_WINDOW_SLOTS; i++) {
        int64_t t = s_pulse_times[i];
        if (t > 0 && (now - t) <= 60000000LL) {
            count++;
            if (t < oldest) oldest = t;
        }
    }
    portEXIT_CRITICAL(&s_mux);

    if (count < 2) return 0.0f;

    float window_s = (float)(now - oldest) / 1e6f;
    if (window_s < 1.0f) return 0.0f;

    float pulses_per_s = (float)(count - 1) / window_s;
    return pulses_per_s * s_pulse_weight * 3600.0f;
}

void pulse_counter_daily_reset(void)
{
    portENTER_CRITICAL(&s_mux);
    s_count_today = 0;
    portEXIT_CRITICAL(&s_mux);
    pulse_counter_save_nvs();
    ESP_LOGI(TAG, "Daily counter reset");
}

float pulse_counter_get_pulse_weight(void)
{
    return s_pulse_weight;
}

void pulse_counter_set_pulse_weight(float weight_m3)
{
    if (weight_m3 <= 0.0f) return;
    s_pulse_weight = weight_m3;
    pulse_counter_save_nvs();
}

/**
 * @brief Call from main task periodically to check if NVS save is needed.
 *        Resets the save counter. Call every ~10 seconds is fine.
 */
void pulse_counter_tick(void)
{
    portENTER_CRITICAL(&s_mux);
    uint32_t saves = s_save_counter;
    if (saves >= NVS_SAVE_INTERVAL_PULSES) {
        s_save_counter = 0;
    }
    portEXIT_CRITICAL(&s_mux);

    if (saves >= NVS_SAVE_INTERVAL_PULSES) {
        pulse_counter_save_nvs();
        ESP_LOGD(TAG, "NVS saved (count=%llu)", (unsigned long long)s_count);
    }
}
