/* ota_server.h
 *
 * HTTP OTA firmware update server + MQTT/gas config pages.
 * Registers endpoints on the wifi_manager's HTTP server:
 *
 *   GET  /         - Live status dashboard
 *   GET  /update   - OTA firmware upload page
 *   POST /update   - OTA self-flash handler (write to inactive slot, reboot)
 *   GET  /mqtt     - MQTT + gas meter config form
 *   POST /mqtt     - Save MQTT + gas meter config to NVS
 */

#pragma once

#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

/**
 * Register OTA and config endpoints on the existing HTTP server.
 * Must be called after wifi_manager_init() so the server is running.
 *
 * @return ESP_OK on success
 */
esp_err_t ota_server_init(void);

#ifdef __cplusplus
}
#endif
