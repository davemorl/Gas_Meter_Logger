/* ota_server.c
 *
 * HTTP OTA firmware update server + MQTT/gas config pages.
 * Registers endpoints on the wifi_manager's existing HTTP server.
 *
 * Endpoints:
 *   GET  /         - Live status dashboard
 *   GET  /update   - OTA firmware upload page
 *   POST /update   - OTA self-flash handler
 *   GET  /mqtt     - MQTT + gas meter config page
 *   POST /mqtt     - Save MQTT + gas meter config
 */

#include <string.h>

#include "esp_log.h"
#include "esp_ota_ops.h"
#include "esp_app_desc.h"
#include "esp_timer.h"
#include "esp_http_server.h"
#include "cJSON.h"

#include "ota_server.h"
#include "wifi_manager.h"
#include "mqtt_publisher.h"
#include "pulse_counter.h"

static const char *TAG = "OTA_SRV";

#define OTA_BUF_SIZE  4096

/* ── Common CSS ── */

#define COMMON_CSS \
    "body{font-family:sans-serif;max-width:600px;margin:40px auto;padding:0 20px;" \
    "background:#1a1a2e;color:#eee}" \
    "h1{color:#4fc3f7}h2{color:#81d4fa}" \
    ".card{background:#16213e;padding:20px;border-radius:8px;margin:15px 0}" \
    ".row{display:flex;justify-content:space-between;padding:6px 0;" \
    "border-bottom:1px solid #0f3460}" \
    ".label{color:#aaa}.value{color:#fff;font-weight:bold}" \
    ".ok{color:#4caf50}.warn{color:#ff9800}.err{color:#f44336}" \
    "input{width:100%%;padding:10px;margin:8px 0;box-sizing:border-box;" \
    "border-radius:4px;border:1px solid #0f3460;background:#16213e;color:#eee;font-size:16px}" \
    "input[type=file]{color:#eee}" \
    "button{background:#4fc3f7;color:#000;border:none;padding:12px 24px;" \
    "border-radius:6px;cursor:pointer;font-size:16px;margin:5px}" \
    "button:hover{background:#81d4fa}" \
    "label{color:#aaa;font-weight:bold}" \
    "a{color:#4fc3f7}" \
    "progress{width:100%%;height:20px;margin:10px 0}" \
    "nav{margin:10px 0;padding:10px 0;border-bottom:1px solid #0f3460}" \
    "nav a{margin-right:15px}"

/* ── Status page ── */

static esp_err_t http_get_root_handler(httpd_req_t *req)
{
    const esp_app_desc_t *app = esp_app_get_description();

    uint64_t uptime_s = (uint64_t)(esp_timer_get_time() / 1000000ULL);
    uint64_t count    = pulse_counter_get_count();
    float    vol_m3   = pulse_counter_get_volume_m3();
    float    today_m3 = pulse_counter_get_volume_today_m3();
    float    flow     = pulse_counter_get_flow_rate_m3h();
    float    pw       = pulse_counter_get_pulse_weight();
    /* Note: detailed cost shown in Grafana; status page shows raw meter values */

    char broker[128];
    mqtt_publisher_get_broker_url(broker, sizeof(broker));

    bool mqtt_ok  = mqtt_publisher_is_connected();
    bool wifi_ok  = wifi_manager_is_connected();

    char ip_str[24] = "Not connected";
    wifi_manager_get_ip(ip_str, sizeof(ip_str));

    char *page = malloc(4096);
    if (!page) return ESP_ERR_NO_MEM;

    int len = snprintf(page, 4096,
        "<!DOCTYPE html><html><head>"
        "<meta name='viewport' content='width=device-width,initial-scale=1'>"
        "<meta http-equiv='refresh' content='30'>"
        "<title>Gas Meter</title>"
        "<style>" COMMON_CSS "</style></head><body>"
        "<h1>Gas Meter Logger</h1>"
        "<nav><a href='/'>Status</a><a href='/mqtt'>MQTT Config</a>"
        "<a href='/update'>OTA Update</a></nav>"
        "<div class='card'>"
        "<div class='row'><span class='label'>Firmware</span>"
        "<span class='value'>%s v%s (%s)</span></div>"
        "<div class='row'><span class='label'>IP Address</span>"
        "<span class='value'>%s</span></div>"
        "<div class='row'><span class='label'>WiFi</span>"
        "<span class='value %s'>%s</span></div>"
        "<div class='row'><span class='label'>MQTT Broker</span>"
        "<span class='value'>%s</span></div>"
        "<div class='row'><span class='label'>MQTT Status</span>"
        "<span class='value %s'>%s</span></div>"
        "<div class='row'><span class='label'>Uptime</span>"
        "<span class='value'>%llud %lluh %llum</span></div>"
        "</div>"
        "<div class='card'>"
        "<h2>Gas Meter Readings</h2>"
        "<div class='row'><span class='label'>Total Volume</span>"
        "<span class='value'>%.3f m³</span></div>"
        "<div class='row'><span class='label'>Today</span>"
        "<span class='value'>%.3f m³</span></div>"
        "<div class='row'><span class='label'>Flow Rate</span>"
        "<span class='value'>%.3f m³/h</span></div>"
        "<div class='row'><span class='label'>Pulse Count</span>"
        "<span class='value'>%llu</span></div>"
        "<div class='row'><span class='label'>Pulse Weight</span>"
        "<span class='value'>%.4f m³/pulse</span></div>"
        "</div>"
        "</body></html>",
        app->project_name, app->version, app->date,
        ip_str,
        wifi_ok ? "ok" : "err", wifi_ok ? "Connected" : "Disconnected",
        broker,
        mqtt_ok ? "ok" : "warn", mqtt_ok ? "Connected" : "Disconnected",
        uptime_s / 86400, (uptime_s % 86400) / 3600, (uptime_s % 3600) / 60,
        (double)vol_m3, (double)today_m3, (double)flow,
        (unsigned long long)count, (double)pw);

    httpd_resp_set_type(req, "text/html");
    httpd_resp_send(req, page, len);
    free(page);
    return ESP_OK;
}

/* ── OTA update page ── */

static esp_err_t http_get_update_handler(httpd_req_t *req)
{
    const esp_app_desc_t *app = esp_app_get_description();

    char *page = malloc(2048);
    if (!page) return ESP_ERR_NO_MEM;

    int len = snprintf(page, 2048,
        "<!DOCTYPE html><html><head>"
        "<meta name='viewport' content='width=device-width,initial-scale=1'>"
        "<title>Firmware Update</title>"
        "<style>" COMMON_CSS "</style></head><body>"
        "<h1>Firmware Update</h1>"
        "<nav><a href='/'>Status</a><a href='/mqtt'>MQTT Config</a>"
        "<a href='/update'>OTA Update</a></nav>"
        "<div class='card'>"
        "<p>Current: <b>%s v%s</b> (built %s)</p>"
        "<input type='file' id='fw-file' accept='.bin'>"
        "<br><button type='button' onclick='upload()'>Upload &amp; Flash</button>"
        "<progress id='prog' value='0' max='100' style='display:none'></progress>"
        "<p id='status'></p>"
        "</div>"
        "<script>"
        "function upload(){"
        "  var f=document.getElementById('fw-file').files[0];"
        "  if(!f){alert('Select a .bin file first');return;}"
        "  var xhr=new XMLHttpRequest();"
        "  var prog=document.getElementById('prog');"
        "  var stat=document.getElementById('status');"
        "  prog.style.display='block';"
        "  xhr.upload.onprogress=function(e){"
        "    if(e.lengthComputable)prog.value=Math.round(100*e.loaded/e.total);};"
        "  xhr.onload=function(){"
        "    stat.textContent=xhr.status==200?'Success! Device rebooting...':'Error: '+xhr.responseText;};"
        "  xhr.onerror=function(){stat.textContent='Upload failed';};"
        "  xhr.open('POST','/update',true);"
        "  xhr.setRequestHeader('Content-Type','application/octet-stream');"
        "  xhr.send(f);}"
        "</script></body></html>",
        app->project_name, app->version, app->date);

    httpd_resp_set_type(req, "text/html");
    httpd_resp_send(req, page, len);
    free(page);
    return ESP_OK;
}

/* ── OTA POST handler ── */

static esp_err_t http_post_update_handler(httpd_req_t *req)
{
    ESP_LOGI(TAG, "OTA: receiving firmware (%d bytes)", req->content_len);

    const esp_partition_t *update_partition = esp_ota_get_next_update_partition(NULL);
    if (!update_partition) {
        httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR,
                            "No OTA partition available");
        return ESP_FAIL;
    }

    esp_ota_handle_t ota_handle;
    esp_err_t ret = esp_ota_begin(update_partition, OTA_WITH_SEQUENTIAL_WRITES, &ota_handle);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "esp_ota_begin failed: %s", esp_err_to_name(ret));
        httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "OTA begin failed");
        return ESP_FAIL;
    }

    char *buf = malloc(OTA_BUF_SIZE);
    if (!buf) {
        esp_ota_abort(ota_handle);
        httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "Out of memory");
        return ESP_FAIL;
    }

    int remaining = req->content_len;
    int total = 0;

    while (remaining > 0) {
        int recv_len = httpd_req_recv(req, buf,
                                      remaining < OTA_BUF_SIZE ? remaining : OTA_BUF_SIZE);
        if (recv_len <= 0) {
            if (recv_len == HTTPD_SOCK_ERR_TIMEOUT) continue;
            free(buf);
            esp_ota_abort(ota_handle);
            httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "Receive error");
            return ESP_FAIL;
        }

        ret = esp_ota_write(ota_handle, buf, recv_len);
        if (ret != ESP_OK) {
            free(buf);
            esp_ota_abort(ota_handle);
            httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "OTA write failed");
            return ESP_FAIL;
        }

        remaining -= recv_len;
        total += recv_len;
    }
    free(buf);

    ret = esp_ota_end(ota_handle);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "esp_ota_end failed: %s", esp_err_to_name(ret));
        httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "OTA validation failed");
        return ESP_FAIL;
    }

    ret = esp_ota_set_boot_partition(update_partition);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "esp_ota_set_boot_partition failed: %s", esp_err_to_name(ret));
        httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "Set boot partition failed");
        return ESP_FAIL;
    }

    ESP_LOGI(TAG, "OTA: %d bytes flashed, rebooting", total);
    httpd_resp_sendstr(req, "OK");

    vTaskDelay(pdMS_TO_TICKS(2000));
    esp_restart();

    return ESP_OK;
}

/* ── MQTT + gas tariff config page ── */

static esp_err_t http_get_mqtt_handler(httpd_req_t *req)
{
    char broker[128];
    mqtt_publisher_get_broker_url(broker, sizeof(broker));
    bool connected = mqtt_publisher_is_connected();

    char *page = malloc(4096);
    if (!page) return ESP_ERR_NO_MEM;

    int len = snprintf(page, 4096,
        "<!DOCTYPE html><html><head>"
        "<meta name='viewport' content='width=device-width,initial-scale=1'>"
        "<title>MQTT &amp; Tariff Config</title>"
        "<style>" COMMON_CSS
        ".info{color:#aaa;font-size:13px;margin:4px 0 12px}"
        "</style></head><body>"
        "<h1>MQTT &amp; Tariff Config</h1>"
        "<nav><a href='/'>Status</a><a href='/mqtt'>MQTT Config</a>"
        "<a href='/update'>OTA Update</a></nav>"
        "<div class='card'>"
        "<p>MQTT Status: <b class='%s'>%s</b></p>"
        "<form action='/mqtt' method='POST'>"
        "<h2>MQTT Settings</h2>"
        "<label>Broker URL:</label>"
        "<input name='broker_url' value='%s' placeholder='mqtt://192.168.44.34:1883'>"
        "<label>Meter ID:</label>"
        "<input name='meter_id' placeholder='gas1 (leave blank to keep current)'>"
        "<label>Publish Interval (seconds):</label>"
        "<input name='interval' type='number' value='60' min='5' max='3600'>"
        "<h2>Gas Tariff</h2>"
        "<label>Unit Rate (p/kWh):</label>"
        "<input name='unit_rate_p' type='number' step='0.01' value='7.47' "
        "placeholder='7.47'>"
        "<p class='info'>e.g. 7.47 for 7.47p/kWh — check your energy bill</p>"
        "<label>Standing Charge (p/day):</label>"
        "<input name='standing_p' type='number' step='0.01' value='41.70' "
        "placeholder='41.70'>"
        "<p class='info'>e.g. 41.70 for 41.70p/day</p>"
        "<label>Calorific Value (kWh/m&#179;):</label>"
        "<input name='cal_val' type='number' step='0.1' value='11.1' "
        "placeholder='11.1'>"
        "<p class='info'>UK standard ~11.1 kWh/m&#179; (see your gas bill)</p>"
        "<h2>Meter Settings</h2>"
        "<label>Pulse Weight (m&#179;/pulse):</label>"
        "<input name='pulse_weight' type='number' step='0.0001' value='0.1' "
        "placeholder='0.1'>"
        "<p class='info'>BK-G40 default: 0.1 m&#179;/pulse</p>"
        "<br><button type='submit'>Save &amp; Reconnect</button>"
        "</form></div></body></html>",
        connected ? "ok" : "warn",
        connected ? "Connected" : "Disconnected",
        broker);

    httpd_resp_set_type(req, "text/html");
    httpd_resp_send(req, page, len);
    free(page);
    return ESP_OK;
}

/* ── URL-decode helper (in-place) ── */

static void url_decode(char *s)
{
    char *w = s;
    for (; *s; s++, w++) {
        if (*s == '+') {
            *w = ' ';
        } else if (*s == '%' && s[1] && s[2]) {
            char hex[3] = {s[1], s[2], 0};
            *w = (char)strtol(hex, NULL, 16);
            s += 2;
        } else {
            *w = *s;
        }
    }
    *w = '\0';
}

/* ── Extract form field value into buf (NULL-terminated) ── */

static void form_field(const char *body, const char *key, char *buf, size_t buf_len)
{
    buf[0] = '\0';
    char search[64];
    snprintf(search, sizeof(search), "%s=", key);
    const char *p = strstr(body, search);
    if (!p) return;
    p += strlen(search);
    const char *end = strchr(p, '&');
    size_t len = end ? (size_t)(end - p) : strlen(p);
    if (len >= buf_len) len = buf_len - 1;
    memcpy(buf, p, len);
    buf[len] = '\0';
    url_decode(buf);
}

static esp_err_t http_post_mqtt_handler(httpd_req_t *req)
{
    char buf[512];
    int ret = httpd_req_recv(req, buf, sizeof(buf) - 1);
    if (ret <= 0) return ESP_FAIL;
    buf[ret] = '\0';

    char broker[128]      = {0};
    char meter_id[32]     = {0};
    char interval_str[8]  = {0};
    char unit_rate_str[12]= {0};
    char standing_str[12] = {0};
    char cal_val_str[12]  = {0};
    char pulse_w_str[12]  = {0};

    form_field(buf, "broker_url",   broker,         sizeof(broker));
    form_field(buf, "meter_id",     meter_id,       sizeof(meter_id));
    form_field(buf, "interval",     interval_str,   sizeof(interval_str));
    form_field(buf, "unit_rate_p",  unit_rate_str,  sizeof(unit_rate_str));
    form_field(buf, "standing_p",   standing_str,   sizeof(standing_str));
    form_field(buf, "cal_val",      cal_val_str,    sizeof(cal_val_str));
    form_field(buf, "pulse_weight", pulse_w_str,    sizeof(pulse_w_str));

    uint16_t interval    = interval_str[0]   ? (uint16_t)atoi(interval_str)  : 0;
    /* Form sends pence, firmware stores pounds */
    float unit_rate      = unit_rate_str[0]  ? (float)atof(unit_rate_str) / 100.0f : 0.0f;
    float standing       = standing_str[0]   ? (float)atof(standing_str)  / 100.0f : 0.0f;
    float cal_val        = cal_val_str[0]    ? (float)atof(cal_val_str)            : 0.0f;
    float pulse_w        = pulse_w_str[0]    ? (float)atof(pulse_w_str)            : 0.0f;

    if (pulse_w > 0.0f) {
        pulse_counter_set_pulse_weight(pulse_w);
    }

    mqtt_publisher_set_config(
        broker[0]   ? broker   : NULL,
        meter_id[0] ? meter_id : NULL,
        interval,
        unit_rate,
        standing,
        cal_val);

    const char *resp =
        "<!DOCTYPE html><html><head>"
        "<meta http-equiv='refresh' content='3;url=/mqtt'>"
        "<style>body{font-family:sans-serif;max-width:400px;margin:80px auto;"
        "text-align:center;background:#1a1a2e;color:#eee}h1{color:#4fc3f7}"
        "</style></head><body>"
        "<h1>Saved</h1><p>Tariff updated. Redirecting in 3 seconds.</p>"
        "</body></html>";

    httpd_resp_set_type(req, "text/html");
    httpd_resp_send(req, resp, strlen(resp));
    return ESP_OK;
}

/* ── Register all endpoints ── */

esp_err_t ota_server_init(void)
{
    httpd_handle_t server = (httpd_handle_t)wifi_manager_get_httpd_handle();
    if (!server) {
        ESP_LOGW(TAG, "HTTP server not running, OTA endpoints not registered");
        return ESP_ERR_INVALID_STATE;
    }

    const httpd_uri_t uris[] = {
        { .uri = "/",       .method = HTTP_GET,  .handler = http_get_root_handler },
        { .uri = "/update", .method = HTTP_GET,  .handler = http_get_update_handler },
        { .uri = "/update", .method = HTTP_POST, .handler = http_post_update_handler },
        { .uri = "/mqtt",   .method = HTTP_GET,  .handler = http_get_mqtt_handler },
        { .uri = "/mqtt",   .method = HTTP_POST, .handler = http_post_mqtt_handler },
    };

    for (size_t i = 0; i < sizeof(uris) / sizeof(uris[0]); i++) {
        esp_err_t ret = httpd_register_uri_handler(server, &uris[i]);
        if (ret != ESP_OK) {
            ESP_LOGW(TAG, "Register %s %s: %s",
                     uris[i].method == HTTP_GET ? "GET" : "POST",
                     uris[i].uri, esp_err_to_name(ret));
        }
    }

    ESP_LOGI(TAG, "OTA server endpoints registered");
    return ESP_OK;
}
