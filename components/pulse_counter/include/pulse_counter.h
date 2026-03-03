/* pulse_counter.h
 *
 * Reed contact pulse counter for Kromschroeder BK-G40 gas meter.
 * Each pulse = 0.1 m³ (configurable via NVS).
 *
 * Wiring: Reed contact terminal A → GPIO (pulled high internally)
 *         Reed contact terminal B → GND
 * On contact close: GPIO goes LOW → FALLING edge interrupt
 */

#pragma once
#include "esp_err.h"
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief Initialise pulse counter: configure GPIO interrupt, load cumulative
 *        count from NVS, start flow-rate tracking.
 *
 * @param gpio_num  GPIO connected to reed contact (pulled up internally)
 * @return ESP_OK on success
 */
esp_err_t pulse_counter_init(int gpio_num);

/** @brief Cumulative pulse count since factory reset (survives power loss). */
uint64_t pulse_counter_get_count(void);

/** @brief Total gas volume consumed (m³) = count * pulse_weight. */
float pulse_counter_get_volume_m3(void);

/**
 * @brief Instantaneous flow rate based on last 60 s sliding window.
 * @return Flow rate in m³/hr, or 0.0 if no recent pulses.
 */
float pulse_counter_get_flow_rate_m3h(void);

/** @brief Volume consumed today (m³), reset at midnight by pulse_counter_daily_reset(). */
float pulse_counter_get_volume_today_m3(void);

/** @brief Call at midnight (detected via SNTP) to reset today's counter. */
void pulse_counter_daily_reset(void);

/** @brief Force write of cumulative count to NVS immediately. */
void pulse_counter_save_nvs(void);

/** @brief Get configured pulse weight in m³/pulse (default 0.1 for BK-G40). */
float pulse_counter_get_pulse_weight(void);

/** @brief Set pulse weight in m³/pulse and save to NVS. */
void pulse_counter_set_pulse_weight(float weight_m3);

#ifdef __cplusplus
}
#endif
