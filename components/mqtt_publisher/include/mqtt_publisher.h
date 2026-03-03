/* mqtt_publisher.h
 *
 * MQTT telemetry publisher for gas meter logger.
 * Publishes to gas/{meter_id}/telemetry every N seconds.
 *
 * Cost model (UK tariff):
 *   energy_kwh = volume_m3 × calorific_value (kWh/m³, default 11.1)
 *   cost        = energy_kwh × unit_rate_kwh + standing_charge_day (daily)
 */

#pragma once
#include "esp_err.h"
#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief Initialise MQTT publisher: load config from NVS, connect to broker,
 *        start background publish task.
 */
esp_err_t mqtt_publisher_init(void);

/** @brief True if currently connected to MQTT broker. */
bool mqtt_publisher_is_connected(void);

/** @brief Copy current broker URL into buf. */
void mqtt_publisher_get_broker_url(char *buf, size_t len);

/**
 * @brief Update tariff/MQTT config, save to NVS, reconnect if broker changed.
 *
 * @param broker_url         e.g. "mqtt://192.168.44.34:1883"  (NULL = keep)
 * @param meter_id           e.g. "gas1"                       (NULL = keep)
 * @param interval_s         publish interval 5-3600 s         (0 = keep)
 * @param unit_rate_kwh      unit rate in £/kWh e.g. 0.0747   (<= 0 = keep)
 * @param standing_charge    daily standing charge in £/day    (<= 0 = keep)
 * @param calorific_value    kWh per m³, e.g. 11.1             (<= 0 = keep)
 */
esp_err_t mqtt_publisher_set_config(const char *broker_url,
                                    const char *meter_id,
                                    uint16_t    interval_s,
                                    float       unit_rate_kwh,
                                    float       standing_charge,
                                    float       calorific_value);

#ifdef __cplusplus
}
#endif
