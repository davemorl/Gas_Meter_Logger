/* mqtt_publisher.c
 *
 * MQTT telemetry publisher for gas meter logger.
 * Publishes JSON to gas/{meter_id}/telemetry every N seconds.
 *
 * UK tariff cost model:
 *   energy_kwh    = volume_m3 × calorific_value
 *   cost_today    = energy_kwh_today × unit_rate_kwh + standing_charge_day
 *   cost_total    = energy_kwh_total × unit_rate_kwh
 *
 * Payload example:
 * {
 *   "meter_id":           "gas1",
 *   "timestamp":          1709410000,
 *   "pulse_count":        12345,
 *   "volume_m3":          1234.5,
 *   "volume_today_m3":    12.3,
 *   "flow_rate_m3h":      0.8,
 *   "energy_kwh_today":   136.5,
 *   "energy_kwh_total":   13703.5,
 *   "cost_today":         10.59,
 *   "cost_total":         1023.4,
 *   "unit_rate_kwh":      0.0747,
 *   "standing_charge":    0.417,
 *   "calorific_value":    11.1,
 *   "pulse_weight_m3":    0.1,
 *   "wifi_rssi":          -65
 * }
 */

#include <string.h>
#include <time.h>

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#include "esp_log.h"
#include "esp_event.h"
#include "esp_wifi.h"
#include "mqtt_client.h"
#include "cJSON.h"
#include "nvs_flash.h"
#include "nvs.h"

#include "mqtt_publisher.h"
#include "wifi_manager.h"
#include "pulse_counter.h"

static const char *TAG = "MQTT_PUB";

/* ── NVS ── */
#define NVS_NAMESPACE       "mqtt_cfg"
#define NVS_KEY_BROKER_URL  "broker_url"
#define NVS_KEY_METER_ID    "meter_id"
#define NVS_KEY_INTERVAL    "interval_s"
#define NVS_KEY_UNIT_RATE   "unit_rate"     /* stored as uint32 × 100000 */
#define NVS_KEY_STANDING    "standing"      /* stored as uint32 × 100000 */
#define NVS_KEY_CAL_VAL     "cal_val"       /* stored as uint32 × 100 */

/* ── Defaults ── */
#define DEFAULT_BROKER_URL      "mqtt://192.168.44.34:1883"
#define DEFAULT_METER_ID        "gas1"
#define DEFAULT_INTERVAL_S      60
#define DEFAULT_UNIT_RATE_KWH   0.0747f     /* £0.0747/kWh = 7.47p/kWh */
#define DEFAULT_STANDING        0.4170f     /* £0.417/day = 41.70p/day  */
#define DEFAULT_CAL_VAL         11.1f       /* kWh per m³ (UK standard) */

/* ── State ── */
static esp_mqtt_client_handle_t s_client       = NULL;
static bool     s_mqtt_connected               = false;
static char     s_broker_url[128]              = DEFAULT_BROKER_URL;
static char     s_meter_id[32]                 = DEFAULT_METER_ID;
static uint16_t s_interval_s                   = DEFAULT_INTERVAL_S;
static float    s_unit_rate_kwh                = DEFAULT_UNIT_RATE_KWH;
static float    s_standing_charge              = DEFAULT_STANDING;
static float    s_calorific_value              = DEFAULT_CAL_VAL;

/* ── NVS helpers ── */

static void load_config_from_nvs(void)
{
    nvs_handle_t h;
    if (nvs_open(NVS_NAMESPACE, NVS_READONLY, &h) != ESP_OK) return;

    size_t len = sizeof(s_broker_url);
    nvs_get_str(h, NVS_KEY_BROKER_URL, s_broker_url, &len);

    len = sizeof(s_meter_id);
    nvs_get_str(h, NVS_KEY_METER_ID, s_meter_id, &len);

    uint16_t interval;
    if (nvs_get_u16(h, NVS_KEY_INTERVAL, &interval) == ESP_OK && interval > 0) {
        s_interval_s = interval;
    }

    uint32_t val;
    if (nvs_get_u32(h, NVS_KEY_UNIT_RATE, &val) == ESP_OK && val > 0) {
        s_unit_rate_kwh = val / 100000.0f;
    }
    if (nvs_get_u32(h, NVS_KEY_STANDING, &val) == ESP_OK && val > 0) {
        s_standing_charge = val / 100000.0f;
    }
    if (nvs_get_u32(h, NVS_KEY_CAL_VAL, &val) == ESP_OK && val > 0) {
        s_calorific_value = val / 100.0f;
    }

    nvs_close(h);
}

static void save_config_to_nvs(void)
{
    nvs_handle_t h;
    if (nvs_open(NVS_NAMESPACE, NVS_READWRITE, &h) != ESP_OK) return;

    nvs_set_str(h, NVS_KEY_BROKER_URL, s_broker_url);
    nvs_set_str(h, NVS_KEY_METER_ID,   s_meter_id);
    nvs_set_u16(h, NVS_KEY_INTERVAL,   s_interval_s);
    nvs_set_u32(h, NVS_KEY_UNIT_RATE,  (uint32_t)(s_unit_rate_kwh  * 100000.0f));
    nvs_set_u32(h, NVS_KEY_STANDING,   (uint32_t)(s_standing_charge * 100000.0f));
    nvs_set_u32(h, NVS_KEY_CAL_VAL,   (uint32_t)(s_calorific_value * 100.0f));
    nvs_commit(h);
    nvs_close(h);
}

/* ── MQTT event handler ── */

static void mqtt_event_handler(void *handler_args, esp_event_base_t base,
                                int32_t event_id, void *event_data)
{
    esp_mqtt_event_handle_t event = event_data;

    switch ((esp_mqtt_event_id_t)event_id) {
        case MQTT_EVENT_CONNECTED:
            s_mqtt_connected = true;
            ESP_LOGI(TAG, "MQTT connected to %s", s_broker_url);
            {
                char topic[64];
                snprintf(topic, sizeof(topic), "gas/%s/status", s_meter_id);
                esp_mqtt_client_publish(s_client, topic, "online", 0, 1, 1);
            }
            break;

        case MQTT_EVENT_DISCONNECTED:
            s_mqtt_connected = false;
            ESP_LOGW(TAG, "MQTT disconnected, will retry");
            break;

        case MQTT_EVENT_ERROR:
            ESP_LOGW(TAG, "MQTT error");
            break;

        default:
            break;
    }
}

/* ── Publish telemetry ── */

static void publish_telemetry(void)
{
    if (!s_mqtt_connected) return;

    time_t now;
    time(&now);

    int8_t rssi = 0;
    wifi_ap_record_t ap;
    if (esp_wifi_sta_get_ap_info(&ap) == ESP_OK) rssi = ap.rssi;

    float    volume_m3       = pulse_counter_get_volume_m3();
    float    volume_today_m3 = pulse_counter_get_volume_today_m3();
    float    flow_rate       = pulse_counter_get_flow_rate_m3h();
    uint64_t count           = pulse_counter_get_count();
    float    pw              = pulse_counter_get_pulse_weight();

    /* Energy (kWh) from volume */
    float energy_kwh_today = volume_today_m3 * s_calorific_value;
    float energy_kwh_total = volume_m3       * s_calorific_value;

    /* Cost: gas usage cost + daily standing charge */
    float cost_today = energy_kwh_today * s_unit_rate_kwh + s_standing_charge;
    float cost_total = energy_kwh_total * s_unit_rate_kwh;

    cJSON *root = cJSON_CreateObject();
    if (!root) return;

    cJSON_AddStringToObject(root, "meter_id",           s_meter_id);
    cJSON_AddNumberToObject(root, "timestamp",           (double)now);
    cJSON_AddNumberToObject(root, "pulse_count",         (double)count);
    cJSON_AddNumberToObject(root, "volume_m3",           (double)volume_m3);
    cJSON_AddNumberToObject(root, "volume_today_m3",     (double)volume_today_m3);
    cJSON_AddNumberToObject(root, "flow_rate_m3h",       (double)flow_rate);
    cJSON_AddNumberToObject(root, "energy_kwh_today",    (double)energy_kwh_today);
    cJSON_AddNumberToObject(root, "energy_kwh_total",    (double)energy_kwh_total);
    cJSON_AddNumberToObject(root, "cost_today",          (double)cost_today);
    cJSON_AddNumberToObject(root, "cost_total",          (double)cost_total);
    cJSON_AddNumberToObject(root, "unit_rate_kwh",       (double)s_unit_rate_kwh);
    cJSON_AddNumberToObject(root, "standing_charge",     (double)s_standing_charge);
    cJSON_AddNumberToObject(root, "calorific_value",     (double)s_calorific_value);
    cJSON_AddNumberToObject(root, "pulse_weight_m3",     (double)pw);
    cJSON_AddNumberToObject(root, "wifi_rssi",           (double)rssi);

    char *json_str = cJSON_PrintUnformatted(root);
    cJSON_Delete(root);

    if (json_str) {
        char topic[64];
        snprintf(topic, sizeof(topic), "gas/%s/telemetry", s_meter_id);
        esp_mqtt_client_publish(s_client, topic, json_str, 0, 0, 0);
        ESP_LOGD(TAG, "Published: %s", json_str);
        free(json_str);
    }
}

/* ── Publisher task ── */

static void mqtt_publisher_task(void *arg)
{
    ESP_LOGI(TAG, "Publisher task started (interval: %ds)", s_interval_s);

    while (1) {
        vTaskDelay(pdMS_TO_TICKS(s_interval_s * 1000));

        if (!wifi_manager_is_connected() || !s_mqtt_connected) continue;

        pulse_counter_tick();
        publish_telemetry();
    }
}

/* ── MQTT client init / reinit ── */

static esp_err_t start_mqtt_client(void)
{
    if (s_client) {
        esp_mqtt_client_stop(s_client);
        esp_mqtt_client_destroy(s_client);
        s_client = NULL;
    }

    char lwt_topic[64];
    snprintf(lwt_topic, sizeof(lwt_topic), "gas/%s/status", s_meter_id);

    esp_mqtt_client_config_t cfg = {
        .broker.address.uri         = s_broker_url,
        .session.last_will = {
            .topic   = lwt_topic,
            .msg     = "offline",
            .msg_len = 7,
            .qos     = 1,
            .retain  = 1,
        },
        .network.reconnect_timeout_ms = 5000,
        .buffer.size                  = 2048,
    };

    s_client = esp_mqtt_client_init(&cfg);
    if (!s_client) return ESP_FAIL;

    esp_mqtt_client_register_event(s_client, ESP_EVENT_ANY_ID, mqtt_event_handler, NULL);
    return esp_mqtt_client_start(s_client);
}

/* ── Public API ── */

esp_err_t mqtt_publisher_init(void)
{
    load_config_from_nvs();
    ESP_LOGI(TAG, "Config: broker=%s meter=%s interval=%ds rate=%.5f/kWh standing=%.5f/day cal=%.2f",
             s_broker_url, s_meter_id, s_interval_s,
             s_unit_rate_kwh, s_standing_charge, s_calorific_value);

    esp_err_t ret = start_mqtt_client();
    if (ret != ESP_OK) return ret;

    xTaskCreate(mqtt_publisher_task, "mqtt_pub", 4096, NULL, 3, NULL);
    return ESP_OK;
}

bool mqtt_publisher_is_connected(void)
{
    return s_mqtt_connected;
}

void mqtt_publisher_get_broker_url(char *buf, size_t len)
{
    strlcpy(buf, s_broker_url, len);
}

esp_err_t mqtt_publisher_set_config(const char *broker_url,
                                    const char *meter_id,
                                    uint16_t    interval_s,
                                    float       unit_rate_kwh,
                                    float       standing_charge,
                                    float       calorific_value)
{
    if (broker_url)       strlcpy(s_broker_url, broker_url, sizeof(s_broker_url));
    if (meter_id)         strlcpy(s_meter_id, meter_id, sizeof(s_meter_id));
    if (interval_s > 0)   s_interval_s = interval_s;
    if (unit_rate_kwh > 0)    s_unit_rate_kwh   = unit_rate_kwh;
    if (standing_charge > 0)  s_standing_charge = standing_charge;
    if (calorific_value > 0)  s_calorific_value = calorific_value;

    save_config_to_nvs();
    return start_mqtt_client();
}
