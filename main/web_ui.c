#include "web_ui.h"

#include "cJSON.h"
#include "esp_check.h"
#include "esp_event.h"
#include "esp_http_server.h"
#include "esp_log.h"
#include "esp_netif.h"
#include "esp_random.h"
#include "esp_wifi.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/semphr.h"
#include "nvs_flash.h"

#include <math.h>
#include <stdio.h>
#include <string.h>

#define WEB_CONFIG_BODY_MAX 256

static const char *TAG = "web_ui";
static QueueHandle_t s_command_queue;
static SemaphoreHandle_t s_state_mutex;
static web_ui_state_t s_state;

static const char s_index_html[] =
    "<!doctype html><html lang=\"en\"><head><meta charset=\"utf-8\">"
    "<meta name=\"viewport\" content=\"width=device-width,initial-scale=1\">"
    "<title>Humidifier Controller</title><style>"
    "*{box-sizing:border-box}body{margin:0;background:#eef3f8;color:#182433;"
    "font:16px system-ui,sans-serif}.wrap{max-width:760px;margin:32px auto;"
    "padding:0 16px}.card{background:white;border-radius:16px;padding:22px;"
    "margin:16px 0;box-shadow:0 5px 20px #14253a12}h1{font-size:25px;margin:0}"
    "p{color:#667587}.tabs{display:flex;gap:10px}.tabs button,button{border:0;"
    "border-radius:10px;padding:12px 16px;background:#e6edf5;color:#182433;"
    "font:inherit;cursor:pointer}.tabs button.active,button.primary{background:"
    "#1769aa;color:#fff}.metrics{display:grid;grid-template-columns:1fr 1fr;gap:12px}"
    ".metric{background:#f4f7fa;border-radius:12px;padding:16px}.label{color:"
    "#667587;font-size:14px}.value{font-size:27px;font-weight:650;margin-top:5px}"
    ".form{display:grid;grid-template-columns:1fr 1fr;gap:14px}.form label{"
    "display:grid;gap:6px;color:#667587}.form input{width:100%;padding:12px;"
    "border:1px solid #cbd5df;border-radius:9px;font:inherit;color:#182433}"
    ".row{display:flex;align-items:center;justify-content:space-between;gap:12px}"
    "#status{font-size:14px;color:#667587}.error{color:#a12727!important}"
    "@media(max-width:520px){.wrap{margin:16px auto}.form{grid-template-columns:1fr}}"
    "</style></head><body><main class=\"wrap\"><section class=\"card\">"
    "<h1>Humidifier Controller</h1><p>Live sensors and setpoint controls</p>"
    "<div class=\"tabs\"><button id=\"weatherTab\" onclick=\"selectSensor(0)\">"
    "Weather Monitor</button><button id=\"dhtTab\" onclick=\"selectSensor(1)\">"
    "DHT22</button></div></section><section class=\"card\"><div class=\"row\">"
    "<h2 id=\"sensorName\">Weather Monitor</h2><span id=\"status\">Connecting...</span>"
    "</div><div class=\"metrics\"><div class=\"metric\"><div class=\"label\">"
    "Humidity</div><div class=\"value\" id=\"humidity\">--</div></div>"
    "<div class=\"metric\"><div class=\"label\">Temperature</div><div class=\"value\""
    " id=\"temperature\">--</div></div></div></section><section class=\"card\">"
    "<h2>Control setpoints</h2><div class=\"form\"><label>Humidity (%RH)"
    "<input id=\"hum\" type=\"number\" min=\"0\" max=\"100\" step=\"0.5\"></label>"
    "<label>Temperature (&deg;C)<input id=\"temp\" type=\"number\" min=\"0\""
    " max=\"50\" step=\"0.5\"></label></div><p>Humidifier turns on below its"
    " humidity setpoint. Bulb relays use the temperature setpoint.</p>"
    "<button class=\"primary\" onclick=\"saveSettings()\">Save setpoints</button>"
    "</section></main><script>"
    "let current=null;let selected=0;"
    "function sensor(){return selected===0?current.weather:current.dht22}"
    "async function sendConfig(n,hum,temp){const r=await fetch('/api/config',{method:"
    "'POST',headers:{'Content-Type':'application/json'},body:JSON.stringify("
    "{activeSensor:n,humThreshold:hum,tempThreshold:temp})});if(!r.ok)throw Error("
    "'Request failed ('+r.status+')')}"
    "async function selectSensor(n){selected=n;if(!current)return;const s=n===0?"
    "current.weather:current.dht22;document.getElementById('hum').value=s.humThreshold;"
    "document.getElementById('temp').value=s.tempThreshold;current.activeSensor=n;render();"
    "try{await sendConfig(n,s.humThreshold,s.tempThreshold)}catch(e){await refresh();"
    "alert('Could not select sensor: '+e.message)}}"
    "function render(){if(!current)return;const s=sensor();document.getElementById("
    "'weatherTab').classList.toggle('active',selected===0);document.getElementById("
    "'dhtTab').classList.toggle('active',selected===1);document.getElementById("
    "'sensorName').textContent=selected===0?'Weather Monitor':'DHT22';"
    "document.getElementById('humidity').textContent=s.error?'Sensor error':"
    "Number(s.humidity).toFixed(1)+' %';document.getElementById('temperature')"
    ".textContent=s.error?'Sensor error':Number(s.temperature).toFixed(1)+' \\u00b0C';"
    "const active=current.activeSensor===selected;const status=document.getElementById("
    "'status');status.classList.toggle('error',s.error);status.textContent=s.error?"
    "'Sensor error - humidifier OFF':(active?'Active - humidifier '+"
    "(Number(s.humidity)<Number(s.humThreshold)?'ON':'OFF'):'Monitoring only');"
    "if(document.activeElement!==document.getElementById('hum'))document.getElementById("
    "'hum').value=s.humThreshold;if(document.activeElement!==document.getElementById("
    "'temp'))document.getElementById('temp').value=s.tempThreshold}"
    "async function refresh(){try{const r=await fetch('/api/state',{cache:'no-store'});"
    "if(!r.ok)throw Error('Status '+r.status);current=await r.json();render()}"
    "catch(e){document.getElementById('status').textContent='Connection lost';"
    "document.getElementById('status').classList.add('error')}}"
    "async function saveSettings(){const hum=Number(document.getElementById("
    "'hum').value);const temp=Number(document.getElementById('temp').value);"
    "if(!Number.isFinite(hum)||hum<0||hum>100||!Number.isFinite(temp)||temp<0||temp>50){"
    "alert('Enter humidity 0-100 and temperature 0-50.');return}try{await sendConfig("
    "selected,hum,temp);const target=sensor();target.humThreshold=hum;"
    "target.tempThreshold=temp;current.activeSensor=selected;render();alert("
    "'Setpoints saved.')}catch(e){await refresh();alert('Could not save setpoints: '+e.message)}}"
    "setInterval(refresh,1000);refresh();</script></body></html>";

static esp_err_t root_handler(httpd_req_t *request)
{
    httpd_resp_set_type(request, "text/html; charset=utf-8");
    return httpd_resp_send(request, s_index_html, HTTPD_RESP_USE_STRLEN);
}

static float json_float(float value)
{
    return isfinite(value) ? value : 0.0f;
}

static esp_err_t service_unavailable(httpd_req_t *request, const char *message)
{
    httpd_resp_set_status(request, "503 Service Unavailable");
    return httpd_resp_sendstr(request, message);
}

static esp_err_t state_handler(httpd_req_t *request)
{
    web_ui_state_t state;
    if (xSemaphoreTake(s_state_mutex, pdMS_TO_TICKS(100)) != pdTRUE) {
        return service_unavailable(request, "State temporarily unavailable");
    }
    state = s_state;
    xSemaphoreGive(s_state_mutex);

    char json[512];
    int length = snprintf(
        json, sizeof(json),
        "{\"activeSensor\":%d,"
        "\"weather\":{\"humidity\":%.1f,\"temperature\":%.1f,"
        "\"humThreshold\":%.1f,\"tempThreshold\":%.1f,\"error\":%s},"
        "\"dht22\":{\"humidity\":%.1f,\"temperature\":%.1f,"
        "\"humThreshold\":%.1f,\"tempThreshold\":%.1f,\"error\":%s}}",
        state.active_sensor,
        json_float(state.weather_humidity),
        json_float(state.weather_temperature),
        json_float(state.weather_hum_threshold),
        json_float(state.weather_temp_threshold),
        state.weather_sensor_error ? "true" : "false",
        json_float(state.dht_humidity),
        json_float(state.dht_temperature),
        json_float(state.dht_hum_threshold),
        json_float(state.dht_temp_threshold),
        state.dht_sensor_error ? "true" : "false");
    if (length < 0 || (size_t)length >= sizeof(json)) {
        return httpd_resp_send_err(request, HTTPD_500_INTERNAL_SERVER_ERROR,
                                   "Could not create state response");
    }

    httpd_resp_set_type(request, "application/json");
    httpd_resp_set_hdr(request, "Cache-Control", "no-store");
    return httpd_resp_send(request, json, length);
}

static esp_err_t config_handler(httpd_req_t *request)
{
    if (request->content_len <= 0 ||
        request->content_len > WEB_CONFIG_BODY_MAX) {
        return httpd_resp_send_err(request, HTTPD_400_BAD_REQUEST,
                                   "Invalid configuration body size");
    }

    char body[WEB_CONFIG_BODY_MAX + 1];
    int received = 0;
    while (received < request->content_len) {
        int result = httpd_req_recv(request, body + received,
                                    request->content_len - received);
        if (result <= 0) {
            return httpd_resp_send_err(request, HTTPD_400_BAD_REQUEST,
                                       "Could not read configuration");
        }
        received += result;
    }
    body[received] = '\0';

    cJSON *root = cJSON_Parse(body);
    cJSON *active_sensor = root != NULL
        ? cJSON_GetObjectItemCaseSensitive(root, "activeSensor") : NULL;
    cJSON *humidity = root != NULL
        ? cJSON_GetObjectItemCaseSensitive(root, "humThreshold") : NULL;
    cJSON *temperature = root != NULL
        ? cJSON_GetObjectItemCaseSensitive(root, "tempThreshold") : NULL;
    bool valid = cJSON_IsNumber(active_sensor) &&
                 cJSON_IsNumber(humidity) &&
                 cJSON_IsNumber(temperature) &&
                 (active_sensor->valueint == 0 || active_sensor->valueint == 1) &&
                 active_sensor->valuedouble == active_sensor->valueint &&
                 isfinite(humidity->valuedouble) &&
                 humidity->valuedouble >= 0.0 &&
                 humidity->valuedouble <= 100.0 &&
                 isfinite(temperature->valuedouble) &&
                 temperature->valuedouble >= 0.0 &&
                 temperature->valuedouble <= 50.0;
    if (!valid) {
        cJSON_Delete(root);
        return httpd_resp_send_err(request, HTTPD_400_BAD_REQUEST,
                                   "Invalid sensor or setpoint");
    }

    web_ui_command_t command = {
        .active_sensor = active_sensor->valueint,
        .hum_threshold = (float)humidity->valuedouble,
        .temp_threshold = (float)temperature->valuedouble,
    };
    cJSON_Delete(root);

    if (xQueueSend(s_command_queue, &command, 0) != pdTRUE) {
        return service_unavailable(request, "Controller is busy; please retry");
    }
    httpd_resp_set_type(request, "application/json");
    return httpd_resp_sendstr(request, "{\"ok\":true}");
}

esp_err_t web_ui_init(void)
{
    esp_err_t err = nvs_flash_init();
    if (err == ESP_ERR_NVS_NO_FREE_PAGES ||
        err == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        ESP_LOGE(TAG, "NVS requires maintenance before Wi-Fi can start: %s",
                 esp_err_to_name(err));
        return err;
    }
    if (err != ESP_OK) {
        return err;
    }

    ESP_RETURN_ON_ERROR(esp_netif_init(), TAG, "Failed to initialize network");
    err = esp_event_loop_create_default();
    if (err != ESP_OK && err != ESP_ERR_INVALID_STATE) {
        return err;
    }
    if (esp_netif_create_default_wifi_ap() == NULL) {
        return ESP_FAIL;
    }

    s_state_mutex = xSemaphoreCreateMutex();
    s_command_queue = xQueueCreate(4, sizeof(web_ui_command_t));
    if (s_state_mutex == NULL || s_command_queue == NULL) {
        return ESP_ERR_NO_MEM;
    }

    wifi_init_config_t wifi_config = WIFI_INIT_CONFIG_DEFAULT();
    ESP_RETURN_ON_ERROR(esp_wifi_init(&wifi_config), TAG, "Failed to initialize Wi-Fi");

    uint8_t random_bytes[6];
    esp_fill_random(random_bytes, sizeof(random_bytes));
    char password[13];
    snprintf(password, sizeof(password), "%02x%02x%02x%02x%02x%02x",
             random_bytes[0], random_bytes[1], random_bytes[2],
             random_bytes[3], random_bytes[4], random_bytes[5]);

    wifi_config_t ap_config = {0};
    memcpy(ap_config.ap.ssid, "Humidifier-Controller",
           sizeof("Humidifier-Controller") - 1);
    memcpy(ap_config.ap.password, password, sizeof(password));
    ap_config.ap.ssid_len = sizeof("Humidifier-Controller") - 1;
    ap_config.ap.channel = 1;
    ap_config.ap.max_connection = 4;
    ap_config.ap.authmode = WIFI_AUTH_WPA2_PSK;

    ESP_RETURN_ON_ERROR(esp_wifi_set_mode(WIFI_MODE_AP), TAG, "Failed to set AP mode");
    ESP_RETURN_ON_ERROR(esp_wifi_set_config(WIFI_IF_AP, &ap_config), TAG,
                        "Failed to configure access point");
    ESP_RETURN_ON_ERROR(esp_wifi_start(), TAG, "Failed to start Wi-Fi");

    httpd_config_t server_config = HTTPD_DEFAULT_CONFIG();
    server_config.max_uri_handlers = 4;
    server_config.stack_size = 6144;
    httpd_handle_t server = NULL;
    ESP_RETURN_ON_ERROR(httpd_start(&server, &server_config), TAG,
                        "Failed to start web server");

    const httpd_uri_t root_uri = {
        .uri = "/",
        .method = HTTP_GET,
        .handler = root_handler,
    };
    const httpd_uri_t state_uri = {
        .uri = "/api/state",
        .method = HTTP_GET,
        .handler = state_handler,
    };
    const httpd_uri_t config_uri = {
        .uri = "/api/config",
        .method = HTTP_POST,
        .handler = config_handler,
    };
    ESP_RETURN_ON_ERROR(httpd_register_uri_handler(server, &root_uri), TAG,
                        "Failed to register dashboard");
    ESP_RETURN_ON_ERROR(httpd_register_uri_handler(server, &state_uri), TAG,
                        "Failed to register state endpoint");
    ESP_RETURN_ON_ERROR(httpd_register_uri_handler(server, &config_uri), TAG,
                        "Failed to register configuration endpoint");

    ESP_LOGI(TAG, "Wi-Fi AP '%s' started; password: %s; open http://192.168.4.1",
             "Humidifier-Controller", password);
    return ESP_OK;
}

void web_ui_publish_state(const web_ui_state_t *state)
{
    if (state == NULL || s_state_mutex == NULL) {
        return;
    }
    if (xSemaphoreTake(s_state_mutex, portMAX_DELAY) == pdTRUE) {
        s_state = *state;
        xSemaphoreGive(s_state_mutex);
    }
}

bool web_ui_receive_command(web_ui_command_t *command)
{
    return command != NULL && s_command_queue != NULL &&
           xQueueReceive(s_command_queue, command, 0) == pdTRUE;
}
