/* wifi_manager.h
 *
 * WiFi station manager with SoftAP provisioning and mDNS.
 *
 * On first boot (no NVS credentials): starts SoftAP "OvenRelay-XXXX" on 192.168.4.1
 * with a captive web page for WiFi configuration.
 *
 * On subsequent boots: auto-connects to stored WiFi network.
 * HTTP server runs on both SoftAP and station interfaces.
 */

#pragma once

#include "esp_err.h"
#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/**
 * Initialize WiFi manager.
 *
 * - Initializes NVS, netif, event loop
 * - If credentials exist in NVS: connects as station
 * - If no credentials: starts SoftAP for provisioning
 * - Starts mDNS (oven-relay.local) once station connects
 * - Starts SNTP time sync once station connects
 *
 * @return ESP_OK on success
 */
esp_err_t wifi_manager_init(void);

/**
 * Check if WiFi station is connected.
 */
bool wifi_manager_is_connected(void);

/**
 * Get the station IP address as a string.
 *
 * @param buf    Output buffer (at least 16 bytes)
 * @param len    Buffer length
 * @return ESP_OK if connected and IP written, ESP_ERR_INVALID_STATE if not connected
 */
esp_err_t wifi_manager_get_ip(char *buf, size_t len);

/**
 * Get the station IP address as 4 octets (for Modbus transmission to HMI).
 *
 * @param octets  Output array of 4 uint8_t values
 * @return ESP_OK if connected
 */
esp_err_t wifi_manager_get_ip_octets(uint8_t octets[4]);

/**
 * Force re-provisioning: erase stored credentials and restart in SoftAP mode.
 */
esp_err_t wifi_manager_reset_credentials(void);

/**
 * Get the HTTP server handle (for other components to register endpoints).
 * Returns NULL if server is not running yet.
 */
void *wifi_manager_get_httpd_handle(void);

#ifdef __cplusplus
}
#endif
