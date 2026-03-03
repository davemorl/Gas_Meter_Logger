/* main.c - Gas Meter Logger
 *
 * Adafruit ESP32-S3 Feather 8MB w.FL
 * Connects a Kromschroeder BK-G40 gas meter (reed contact pulse output)
 * to an MQTT/InfluxDB/Grafana monitoring stack.
 *
 * Boot sequence:
 *  1. Init NVS flash
 *  2. Init WiFi (SoftAP provisioning if no credentials)
 *  3. Init pulse counter (GPIO5, interrupt-driven)
 *  4. Init MQTT publisher
 *  5. Init OTA server (HTTP update endpoint)
 *  6. Main loop: midnight daily reset, periodic NVS save
 */

#include <string.h>
#include <time.h>

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#include "esp_log.h"
#include "esp_app_desc.h"
#include "nvs_flash.h"
#include "esp_timer.h"

#include "wifi_manager.h"
#include "mqtt_publisher.h"
#include "pulse_counter.h"
#include "ota_server.h"

static const char *TAG = "MAIN";

/* Reed contact GPIO — Terminal A. Terminal B to GND.
 * Adafruit ESP32-S3 Feather: D5 = GPIO5 */
#define PULSE_GPIO  5

/* ── Midnight reset helper ── */

static int s_last_day = -1;

static void check_daily_reset(void)
{
    time_t now;
    time(&now);
    struct tm tm_info;
    localtime_r(&now, &tm_info);

    if (s_last_day < 0) {
        s_last_day = tm_info.tm_mday;
        return;
    }

    if (tm_info.tm_mday != s_last_day) {
        ESP_LOGI(TAG, "New day — resetting daily counters");
        pulse_counter_daily_reset();
        s_last_day = tm_info.tm_mday;
    }
}

/* ── App main ── */

void app_main(void)
{
    const esp_app_desc_t *app = esp_app_get_description();
    ESP_LOGI(TAG, "Gas Meter Logger %s (built %s %s)",
             app->version, app->date, app->time);

    /* NVS must be initialised before any component that uses it */
    esp_err_t ret = nvs_flash_init();
    if (ret == ESP_ERR_NVS_NO_FREE_PAGES || ret == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        ESP_LOGW(TAG, "NVS partition erased (no free pages or version mismatch)");
        nvs_flash_erase();
        nvs_flash_init();
    }

    /* WiFi: SoftAP "GasMeter-XXXX" on first boot, then station mode */
    wifi_manager_init();

    /* Pulse counter: load cumulative count from NVS, arm GPIO interrupt */
    ret = pulse_counter_init(PULSE_GPIO);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "Pulse counter init failed: %s", esp_err_to_name(ret));
    }

    /* Wait for WiFi before starting MQTT (allow up to 30 s) */
    for (int i = 0; i < 30 && !wifi_manager_is_connected(); i++) {
        vTaskDelay(pdMS_TO_TICKS(1000));
    }

    /* MQTT telemetry publisher */
    mqtt_publisher_init();

    /* HTTP OTA + config pages (registers on wifi_manager's HTTP server) */
    ota_server_init();

    ESP_LOGI(TAG, "Startup complete — pulse GPIO=%d", PULSE_GPIO);

    /* Main loop: check for midnight rollover, periodic NVS save */
    while (1) {
        vTaskDelay(pdMS_TO_TICKS(10000));   /* 10 s tick */

        check_daily_reset();
        pulse_counter_tick();               /* save NVS if threshold reached */
    }
}
