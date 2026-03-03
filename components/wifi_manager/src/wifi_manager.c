/* wifi_manager.c
 *
 * WiFi station manager with SoftAP provisioning web page,
 * and SNTP time sync.
 */

#include <string.h>
#include <time.h>
#include <sys/time.h>

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/event_groups.h"

#include "esp_wifi.h"
#include "esp_event.h"
#include "esp_log.h"
#include "esp_netif.h"
#include "esp_mac.h"
#include "esp_http_server.h"
#include "esp_sntp.h"
#include "esp_timer.h"

#include "nvs_flash.h"
#include "nvs.h"
#include "lwip/inet.h"

#include "wifi_manager.h"

static const char *TAG = "WIFI_MGR";

/* ── NVS keys ── */
#define NVS_NAMESPACE       "wifi_cfg"
#define NVS_KEY_SSID        "ssid"
#define NVS_KEY_PASSWORD    "password"

/* ── SoftAP defaults ── */
#define SOFTAP_PASSWORD     "gas12345"
#define SOFTAP_MAX_CONN     2
#define SOFTAP_CHANNEL      6

/* ── Event group bits ── */
#define WIFI_CONNECTED_BIT  BIT0
#define WIFI_FAIL_BIT       BIT1

/* ── State ── */
static EventGroupHandle_t s_wifi_event_group;
static esp_netif_t *s_sta_netif = NULL;
static esp_netif_t *s_ap_netif  = NULL;
static httpd_handle_t s_httpd   = NULL;
static bool s_is_connected      = false;
static bool s_is_provisioning   = false;
static esp_ip4_addr_t s_ip_addr = {0};
static int s_retry_count        = 0;
#define MAX_RETRY               5

/* Forward declarations */
static void wifi_event_handler(void *arg, esp_event_base_t event_base,
                               int32_t event_id, void *event_data);
static esp_err_t start_httpd(void);
static void stop_httpd(void);
static esp_err_t start_provisioning(void);
static esp_err_t start_station(const char *ssid, const char *password);
static void start_sntp(void);

/* ── NVS helpers ── */

static esp_err_t nvs_load_credentials(char *ssid, size_t ssid_len,
                                       char *password, size_t pass_len)
{
    nvs_handle_t handle;
    esp_err_t ret = nvs_open(NVS_NAMESPACE, NVS_READONLY, &handle);
    if (ret != ESP_OK) return ret;

    ret = nvs_get_str(handle, NVS_KEY_SSID, ssid, &ssid_len);
    if (ret == ESP_OK) {
        ret = nvs_get_str(handle, NVS_KEY_PASSWORD, password, &pass_len);
    }
    nvs_close(handle);
    return ret;
}

static esp_err_t nvs_save_credentials(const char *ssid, const char *password)
{
    nvs_handle_t handle;
    esp_err_t ret = nvs_open(NVS_NAMESPACE, NVS_READWRITE, &handle);
    if (ret != ESP_OK) return ret;

    ret = nvs_set_str(handle, NVS_KEY_SSID, ssid);
    if (ret == ESP_OK) {
        ret = nvs_set_str(handle, NVS_KEY_PASSWORD, password);
    }
    if (ret == ESP_OK) {
        ret = nvs_commit(handle);
    }
    nvs_close(handle);
    return ret;
}

static esp_err_t nvs_erase_credentials(void)
{
    nvs_handle_t handle;
    esp_err_t ret = nvs_open(NVS_NAMESPACE, NVS_READWRITE, &handle);
    if (ret != ESP_OK) return ret;

    nvs_erase_all(handle);
    nvs_commit(handle);
    nvs_close(handle);
    return ESP_OK;
}

/* ── WiFi event handler ── */

static void wifi_event_handler(void *arg, esp_event_base_t event_base,
                               int32_t event_id, void *event_data)
{
    if (event_base == WIFI_EVENT) {
        switch (event_id) {
            case WIFI_EVENT_STA_START:
                esp_wifi_connect();
                break;

            case WIFI_EVENT_STA_DISCONNECTED:
                s_is_connected = false;
                if (s_retry_count < MAX_RETRY) {
                    s_retry_count++;
                    ESP_LOGI(TAG, "Retrying WiFi connection (%d/%d)", s_retry_count, MAX_RETRY);
                    esp_wifi_connect();
                } else {
                    ESP_LOGW(TAG, "WiFi connection failed after %d retries, starting provisioning", MAX_RETRY);
                    xEventGroupSetBits(s_wifi_event_group, WIFI_FAIL_BIT);
                }
                break;

            case WIFI_EVENT_AP_STACONNECTED: {
                wifi_event_ap_staconnected_t *event = (wifi_event_ap_staconnected_t *)event_data;
                ESP_LOGI(TAG, "SoftAP: station connected (MAC: " MACSTR ")", MAC2STR(event->mac));
                break;
            }

            case WIFI_EVENT_AP_STADISCONNECTED: {
                wifi_event_ap_stadisconnected_t *event = (wifi_event_ap_stadisconnected_t *)event_data;
                ESP_LOGI(TAG, "SoftAP: station disconnected (MAC: " MACSTR ")", MAC2STR(event->mac));
                break;
            }

            default:
                break;
        }
    } else if (event_base == IP_EVENT && event_id == IP_EVENT_STA_GOT_IP) {
        ip_event_got_ip_t *event = (ip_event_got_ip_t *)event_data;
        s_ip_addr = event->ip_info.ip;
        s_is_connected = true;
        s_retry_count = 0;
        ESP_LOGI(TAG, "Connected! IP: " IPSTR, IP2STR(&s_ip_addr));
        xEventGroupSetBits(s_wifi_event_group, WIFI_CONNECTED_BIT);
    }
}

/* ── HTTP handlers for provisioning web page ── */

/* WiFi scan results page (main provisioning page) */
static esp_err_t http_get_root_handler(httpd_req_t *req)
{
    /* If connected as station, show status page */
    if (s_is_connected && !s_is_provisioning) {
        char ip_str[16];
        wifi_manager_get_ip(ip_str, sizeof(ip_str));

        const char *page_fmt =
            "<!DOCTYPE html><html><head>"
            "<meta name='viewport' content='width=device-width,initial-scale=1'>"
            "<title>Oven Relay</title>"
            "<style>"
            "body{font-family:sans-serif;max-width:600px;margin:40px auto;padding:0 20px;background:#1a1a2e;color:#eee}"
            "h1{color:#e94560}h2{color:#0f3460}"
            ".card{background:#16213e;padding:20px;border-radius:8px;margin:15px 0}"
            ".status{color:#0f0;font-weight:bold}"
            "a{color:#e94560}"
            "button{background:#e94560;color:#fff;border:none;padding:12px 24px;"
            "border-radius:6px;cursor:pointer;font-size:16px;margin:5px}"
            "button:hover{background:#c73651}"
            "</style></head><body>"
            "<h1>Oven Relay Controller</h1>"
            "<div class='card'>"
            "<h2>WiFi Status</h2>"
            "<p>Connected: <span class='status'>YES</span></p>"
            "<p>IP Address: <b>%s</b></p>"
            "</div>"
            "<div class='card'>"
            "<h2>Quick Links</h2>"
            "<p><a href='/update'>Firmware Update</a></p>"
            "<p><a href='/mqtt'>MQTT Settings</a></p>"
            "<p><a href='/config'>System Config</a></p>"
            "</div>"
            "<div class='card'>"
            "<h2>WiFi</h2>"
            "<form action='/wifi/reset' method='POST'>"
            "<button type='submit' onclick=\"return confirm('Reset WiFi credentials?')\">Change WiFi Network</button>"
            "</form></div>"
            "</body></html>";

        char *page = malloc(2048);
        if (!page) return ESP_ERR_NO_MEM;
        int len = snprintf(page, 2048, page_fmt, ip_str);
        httpd_resp_set_type(req, "text/html");
        httpd_resp_send(req, page, len);
        free(page);
        return ESP_OK;
    }

    /* Provisioning mode: scan and show networks */
    uint16_t ap_count = 0;
    wifi_ap_record_t *ap_list = NULL;

    /* Start a scan (only if in AP or AP+STA mode) */
    wifi_mode_t mode;
    esp_wifi_get_mode(&mode);
    if (mode == WIFI_MODE_APSTA || mode == WIFI_MODE_STA) {
        wifi_scan_config_t scan_config = {
            .show_hidden = false,
            .scan_type = WIFI_SCAN_TYPE_ACTIVE,
            .scan_time.active.min = 100,
            .scan_time.active.max = 300,
        };
        esp_wifi_scan_start(&scan_config, true);
        esp_wifi_scan_get_ap_num(&ap_count);
        if (ap_count > 20) ap_count = 20;
        ap_list = malloc(sizeof(wifi_ap_record_t) * ap_count);
        if (ap_list) {
            esp_wifi_scan_get_ap_records(&ap_count, ap_list);
        }
    }

    /* Build HTML page */
    char *page = malloc(4096);
    if (!page) {
        free(ap_list);
        return ESP_ERR_NO_MEM;
    }

    int offset = snprintf(page, 4096,
        "<!DOCTYPE html><html><head>"
        "<meta name='viewport' content='width=device-width,initial-scale=1'>"
        "<title>Oven Relay - WiFi Setup</title>"
        "<style>"
        "body{font-family:sans-serif;max-width:400px;margin:40px auto;padding:0 20px;background:#1a1a2e;color:#eee}"
        "h1{color:#e94560;text-align:center}"
        "input,select{width:100%%;padding:10px;margin:8px 0;box-sizing:border-box;"
        "border-radius:4px;border:1px solid #0f3460;background:#16213e;color:#eee;font-size:16px}"
        "button{width:100%%;background:#e94560;color:#fff;border:none;padding:14px;"
        "border-radius:6px;cursor:pointer;font-size:18px;margin-top:15px}"
        "button:hover{background:#c73651}"
        ".card{background:#16213e;padding:20px;border-radius:8px;margin:15px 0}"
        "label{font-weight:bold;color:#aaa}"
        "</style></head><body>"
        "<h1>WiFi Setup</h1>"
        "<div class='card'>"
        "<form action='/wifi/connect' method='POST'>"
        "<label>Network:</label>"
        "<select name='ssid'>");

    for (uint16_t i = 0; i < ap_count && offset < 3500; i++) {
        offset += snprintf(page + offset, 4096 - offset,
            "<option value='%s'>%s (RSSI: %d)</option>",
            (char *)ap_list[i].ssid, (char *)ap_list[i].ssid, ap_list[i].rssi);
    }

    offset += snprintf(page + offset, 4096 - offset,
        "</select>"
        "<label>Or enter SSID:</label>"
        "<input type='text' name='ssid_manual' placeholder='Manual SSID'>"
        "<label>Password:</label>"
        "<input type='password' name='password' placeholder='WiFi Password'>"
        "<button type='submit'>Connect</button>"
        "</form></div></body></html>");

    httpd_resp_set_type(req, "text/html");
    httpd_resp_send(req, page, offset);
    free(page);
    free(ap_list);
    return ESP_OK;
}

/* Handle WiFi credentials submission */
static esp_err_t http_post_wifi_connect_handler(httpd_req_t *req)
{
    char buf[256];
    int ret = httpd_req_recv(req, buf, sizeof(buf) - 1);
    if (ret <= 0) return ESP_FAIL;
    buf[ret] = '\0';

    /* Parse form data: ssid=xxx&ssid_manual=xxx&password=xxx */
    char ssid[33] = {0};
    char ssid_manual[33] = {0};
    char password[65] = {0};

    /* Simple URL-decode and parse */
    char *p;
    p = strstr(buf, "ssid=");
    if (p) {
        p += 5;
        char *end = strchr(p, '&');
        size_t len = end ? (size_t)(end - p) : strlen(p);
        if (len >= sizeof(ssid)) len = sizeof(ssid) - 1;
        memcpy(ssid, p, len);
        ssid[len] = '\0';
    }
    p = strstr(buf, "ssid_manual=");
    if (p) {
        p += 12;
        char *end = strchr(p, '&');
        size_t len = end ? (size_t)(end - p) : strlen(p);
        if (len >= sizeof(ssid_manual)) len = sizeof(ssid_manual) - 1;
        memcpy(ssid_manual, p, len);
        ssid_manual[len] = '\0';
    }
    p = strstr(buf, "password=");
    if (p) {
        p += 9;
        char *end = strchr(p, '&');
        size_t len = end ? (size_t)(end - p) : strlen(p);
        if (len >= sizeof(password)) len = sizeof(password) - 1;
        memcpy(password, p, len);
        password[len] = '\0';
    }

    /* URL-decode spaces (+ → space, %XX → char) */
    for (char *c = ssid; *c; c++) if (*c == '+') *c = ' ';
    for (char *c = ssid_manual; *c; c++) if (*c == '+') *c = ' ';
    for (char *c = password; *c; c++) if (*c == '+') *c = ' ';

    /* Prefer manual SSID if provided */
    const char *chosen_ssid = (ssid_manual[0] != '\0') ? ssid_manual : ssid;

    if (strlen(chosen_ssid) == 0) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "SSID is required");
        return ESP_FAIL;
    }

    ESP_LOGI(TAG, "Saving WiFi credentials for '%s'", chosen_ssid);

    /* Save to NVS */
    nvs_save_credentials(chosen_ssid, password);

    /* Send response before restarting */
    const char *resp =
        "<!DOCTYPE html><html><head>"
        "<meta name='viewport' content='width=device-width,initial-scale=1'>"
        "<title>Connecting...</title>"
        "<style>body{font-family:sans-serif;max-width:400px;margin:80px auto;text-align:center;"
        "background:#1a1a2e;color:#eee}"
        "h1{color:#e94560}.info{color:#aaa;margin-top:20px}</style></head><body>"
        "<h1>Connecting...</h1>"
        "<p>Relay board is connecting to your WiFi network.</p>"
        "<p class='info'>The SoftAP will shut down in a few seconds.</p>"
        "<p class='info'>Find the relay at its IP address on your network.</p>"
        "</body></html>";
    httpd_resp_set_type(req, "text/html");
    httpd_resp_send(req, resp, strlen(resp));

    /* Restart to apply new credentials */
    vTaskDelay(pdMS_TO_TICKS(2000));
    esp_restart();

    return ESP_OK;  /* unreachable */
}

/* Handle WiFi reset (erase credentials) */
static esp_err_t http_post_wifi_reset_handler(httpd_req_t *req)
{
    const char *resp =
        "<!DOCTYPE html><html><head>"
        "<meta name='viewport' content='width=device-width,initial-scale=1'>"
        "<style>body{font-family:sans-serif;max-width:400px;margin:80px auto;text-align:center;"
        "background:#1a1a2e;color:#eee}h1{color:#e94560}</style></head><body>"
        "<h1>WiFi Reset</h1>"
        "<p>Credentials erased. Relay will restart in SoftAP provisioning mode.</p>"
        "</body></html>";
    httpd_resp_set_type(req, "text/html");
    httpd_resp_send(req, resp, strlen(resp));

    ESP_LOGI(TAG, "WiFi credentials erased, restarting in provisioning mode");
    nvs_erase_credentials();
    vTaskDelay(pdMS_TO_TICKS(2000));
    esp_restart();

    return ESP_OK;
}

/* JSON status API */
static esp_err_t http_get_api_status_handler(httpd_req_t *req)
{
    char ip_str[16] = "0.0.0.0";
    if (s_is_connected) {
        wifi_manager_get_ip(ip_str, sizeof(ip_str));
    }

    /* Get current time */
    time_t now;
    time(&now);

    char json[256];
    int len = snprintf(json, sizeof(json),
        "{\"wifi_connected\":%s,\"ip\":\"%s\",\"provisioning\":%s,\"uptime_s\":%lld}",
        s_is_connected ? "true" : "false",
        ip_str,
        s_is_provisioning ? "true" : "false",
        (long long)(esp_timer_get_time() / 1000000));

    httpd_resp_set_type(req, "application/json");
    httpd_resp_send(req, json, len);
    return ESP_OK;
}

/* ── HTTP server ── */

static esp_err_t start_httpd(void)
{
    if (s_httpd) return ESP_OK;

    httpd_config_t config = HTTPD_DEFAULT_CONFIG();
    config.max_uri_handlers = 16;
    config.max_resp_headers = 8;
    config.stack_size = 8192;
    config.lru_purge_enable = true;

    esp_err_t ret = httpd_start(&s_httpd, &config);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "Failed to start HTTP server: %s", esp_err_to_name(ret));
        return ret;
    }

    /* Register WiFi provisioning/status handlers */
    const httpd_uri_t uri_root = {
        .uri = "/", .method = HTTP_GET,
        .handler = http_get_root_handler
    };
    const httpd_uri_t uri_wifi_connect = {
        .uri = "/wifi/connect", .method = HTTP_POST,
        .handler = http_post_wifi_connect_handler
    };
    const httpd_uri_t uri_wifi_reset = {
        .uri = "/wifi/reset", .method = HTTP_POST,
        .handler = http_post_wifi_reset_handler
    };
    const httpd_uri_t uri_api_status = {
        .uri = "/api/status", .method = HTTP_GET,
        .handler = http_get_api_status_handler
    };

    httpd_register_uri_handler(s_httpd, &uri_root);
    httpd_register_uri_handler(s_httpd, &uri_wifi_connect);
    httpd_register_uri_handler(s_httpd, &uri_wifi_reset);
    httpd_register_uri_handler(s_httpd, &uri_api_status);

    ESP_LOGI(TAG, "HTTP server started");
    return ESP_OK;
}

static void stop_httpd(void)
{
    if (s_httpd) {
        httpd_stop(s_httpd);
        s_httpd = NULL;
    }
}

/* mDNS: requires espressif/mdns from component registry.
 * For now, use IP address directly. mDNS can be added later
 * by installing: idf.py add-dependency "espressif/mdns" */

/* ── SNTP ── */

static void start_sntp(void)
{
    ESP_LOGI(TAG, "Starting SNTP time sync");
    esp_sntp_setoperatingmode(SNTP_OPMODE_POLL);
    esp_sntp_setservername(0, "pool.ntp.org");
    esp_sntp_init();
}

/* ── SoftAP provisioning mode ── */

static esp_err_t start_provisioning(void)
{
    ESP_LOGI(TAG, "Starting SoftAP provisioning mode");
    s_is_provisioning = true;

    /* Generate SSID from MAC */
    uint8_t mac[6];
    esp_read_mac(mac, ESP_MAC_WIFI_SOFTAP);
    char ap_ssid[32];
    snprintf(ap_ssid, sizeof(ap_ssid), "GasMeter-%02X%02X", mac[4], mac[5]);

    /* Start in APSTA mode so we can scan for networks while running AP */
    esp_wifi_set_mode(WIFI_MODE_APSTA);

    wifi_config_t ap_config = {0};
    strlcpy((char *)ap_config.ap.ssid, ap_ssid, sizeof(ap_config.ap.ssid));
    strlcpy((char *)ap_config.ap.password, SOFTAP_PASSWORD, sizeof(ap_config.ap.password));
    ap_config.ap.ssid_len = strlen(ap_ssid);
    ap_config.ap.channel = SOFTAP_CHANNEL;
    ap_config.ap.max_connection = SOFTAP_MAX_CONN;
    ap_config.ap.authmode = WIFI_AUTH_WPA2_PSK;

    ESP_ERROR_CHECK(esp_wifi_set_config(WIFI_IF_AP, &ap_config));
    ESP_ERROR_CHECK(esp_wifi_start());

    ESP_LOGI(TAG, "SoftAP '%s' started (password: %s)", ap_ssid, SOFTAP_PASSWORD);
    ESP_LOGI(TAG, "Connect to WiFi '%s' and open http://192.168.4.1", ap_ssid);

    /* Start HTTP server on SoftAP interface */
    start_httpd();

    return ESP_OK;
}

/* ── Station connection ── */

static esp_err_t start_station(const char *ssid, const char *password)
{
    ESP_LOGI(TAG, "Connecting to WiFi '%s'", ssid);

    esp_wifi_set_mode(WIFI_MODE_STA);

    wifi_config_t sta_config = {0};
    strlcpy((char *)sta_config.sta.ssid, ssid, sizeof(sta_config.sta.ssid));
    strlcpy((char *)sta_config.sta.password, password, sizeof(sta_config.sta.password));
    sta_config.sta.threshold.authmode = WIFI_AUTH_WPA2_PSK;

    ESP_ERROR_CHECK(esp_wifi_set_config(WIFI_IF_STA, &sta_config));
    ESP_ERROR_CHECK(esp_wifi_start());

    /* Wait for connection or failure */
    EventBits_t bits = xEventGroupWaitBits(s_wifi_event_group,
        WIFI_CONNECTED_BIT | WIFI_FAIL_BIT,
        pdFALSE, pdFALSE, pdMS_TO_TICKS(30000));

    if (bits & WIFI_CONNECTED_BIT) {
        ESP_LOGI(TAG, "WiFi connected successfully");

        /* Start services */
        start_sntp();
        start_httpd();

        return ESP_OK;
    }

    /* Connection failed — fall back to provisioning */
    ESP_LOGW(TAG, "WiFi connection failed, falling back to provisioning");
    esp_wifi_stop();
    return start_provisioning();
}

/* ── Background task to monitor DI8 for provisioning reset ── */

/* (DI8 monitoring is handled in main.c to avoid cross-component dependency) */

/* ── Public API ── */

esp_err_t wifi_manager_init(void)
{
    /* Initialize NVS */
    esp_err_t ret = nvs_flash_init();
    if (ret == ESP_ERR_NVS_NO_FREE_PAGES || ret == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        ESP_ERROR_CHECK(nvs_flash_erase());
        ret = nvs_flash_init();
    }
    ESP_ERROR_CHECK(ret);

    /* Initialize networking */
    ESP_ERROR_CHECK(esp_netif_init());
    ESP_ERROR_CHECK(esp_event_loop_create_default());

    s_sta_netif = esp_netif_create_default_wifi_sta();
    s_ap_netif  = esp_netif_create_default_wifi_ap();

    wifi_init_config_t cfg = WIFI_INIT_CONFIG_DEFAULT();
    ESP_ERROR_CHECK(esp_wifi_init(&cfg));

    s_wifi_event_group = xEventGroupCreate();

    /* Register event handlers */
    ESP_ERROR_CHECK(esp_event_handler_instance_register(WIFI_EVENT, ESP_EVENT_ANY_ID,
        &wifi_event_handler, NULL, NULL));
    ESP_ERROR_CHECK(esp_event_handler_instance_register(IP_EVENT, IP_EVENT_STA_GOT_IP,
        &wifi_event_handler, NULL, NULL));

    /* Try to load saved credentials */
    char ssid[33] = {0};
    char password[65] = {0};
    ret = nvs_load_credentials(ssid, sizeof(ssid), password, sizeof(password));

    if (ret == ESP_OK && strlen(ssid) > 0) {
        ESP_LOGI(TAG, "Found saved credentials for '%s'", ssid);
        return start_station(ssid, password);
    }

    /* No credentials — start provisioning */
    ESP_LOGI(TAG, "No saved WiFi credentials, starting provisioning");
    return start_provisioning();
}

bool wifi_manager_is_connected(void)
{
    return s_is_connected;
}

esp_err_t wifi_manager_get_ip(char *buf, size_t len)
{
    if (!s_is_connected) return ESP_ERR_INVALID_STATE;
    snprintf(buf, len, IPSTR, IP2STR(&s_ip_addr));
    return ESP_OK;
}

esp_err_t wifi_manager_get_ip_octets(uint8_t octets[4])
{
    if (!s_is_connected) return ESP_ERR_INVALID_STATE;
    octets[0] = (s_ip_addr.addr >> 0) & 0xFF;
    octets[1] = (s_ip_addr.addr >> 8) & 0xFF;
    octets[2] = (s_ip_addr.addr >> 16) & 0xFF;
    octets[3] = (s_ip_addr.addr >> 24) & 0xFF;
    return ESP_OK;
}

esp_err_t wifi_manager_reset_credentials(void)
{
    nvs_erase_credentials();
    ESP_LOGI(TAG, "WiFi credentials erased, restarting");
    vTaskDelay(pdMS_TO_TICKS(500));
    esp_restart();
    return ESP_OK;  /* unreachable */
}

void *wifi_manager_get_httpd_handle(void)
{
    return (void *)s_httpd;
}
