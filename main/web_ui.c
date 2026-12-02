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
#include "remote_api.h"
#include "lwip/sockets.h"

#include <math.h>
#include <stdio.h>
#include <string.h>

#define WEB_CONFIG_BODY_MAX 768

static const char *TAG = "web_ui";
static QueueHandle_t s_command_queue;
static SemaphoreHandle_t s_state_mutex;
static web_ui_state_t s_state;

extern const char web_ui_html_start[] asm("_binary_web_ui_html_start");
extern const char web_ui_html_end[] asm("_binary_web_ui_html_end");

static bool request_arrived_on_access_point(httpd_req_t *request)
{
    int socket_fd = httpd_req_to_sockfd(request);
    struct sockaddr_storage local_address;
    socklen_t address_length = sizeof(local_address);
    if (socket_fd < 0 ||
        getsockname(socket_fd, (struct sockaddr *)&local_address,
                    &address_length) != 0 ||
        local_address.ss_family != AF_INET) {
        return false;
    }

    esp_netif_t *ap_netif = esp_netif_get_handle_from_ifkey("WIFI_AP_DEF");
    esp_netif_ip_info_t ap_ip;
    if (ap_netif == NULL ||
        esp_netif_get_ip_info(ap_netif, &ap_ip) != ESP_OK) {
        return false;
    }
    const struct sockaddr_in *address =
        (const struct sockaddr_in *)&local_address;
    return address->sin_addr.s_addr == ap_ip.ip.addr;
}

static esp_err_t reject_non_ap_request(httpd_req_t *request)
{
    return httpd_resp_send_err(request, HTTPD_403_FORBIDDEN,
                               "Controller API is available only on its Wi-Fi access point");
}

static esp_err_t root_handler(httpd_req_t *request)
{
    if (!request_arrived_on_access_point(request)) {
        return reject_non_ap_request(request);
    }
    httpd_resp_set_type(request, "text/html; charset=utf-8");
    return httpd_resp_send(request, web_ui_html_start,
                           web_ui_html_end - web_ui_html_start);
}

static bool request_has_json_content_type(httpd_req_t *request)
{
    size_t length = httpd_req_get_hdr_value_len(request, "Content-Type");
    if (length < sizeof("application/json") - 1 || length >= 64) {
        return false;
    }

    char content_type[64];
    if (httpd_req_get_hdr_value_str(request, "Content-Type", content_type,
                                    sizeof(content_type)) != ESP_OK) {
        return false;
    }
    return strncmp(content_type, "application/json",
                   sizeof("application/json") - 1) == 0 &&
           (content_type[sizeof("application/json") - 1] == '\0' ||
            content_type[sizeof("application/json") - 1] == ';');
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
    if (!request_arrived_on_access_point(request)) {
        return reject_non_ap_request(request);
    }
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
    if (!request_arrived_on_access_point(request)) {
        return reject_non_ap_request(request);
    }
    if (!request_has_json_content_type(request)) {
        return httpd_resp_send_err(request, HTTPD_400_BAD_REQUEST,
                                   "Content-Type must be application/json");
    }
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

    if (!web_ui_submit_command(&command)) {
        return service_unavailable(request, "Controller is busy; please retry");
    }
    remote_api_publish_local_config(&command);
    httpd_resp_set_type(request, "application/json");
    return httpd_resp_sendstr(request, "{\"ok\":true}");
}

static esp_err_t remote_config_handler(httpd_req_t *request)
{
    if (!request_arrived_on_access_point(request)) {
        return reject_non_ap_request(request);
    }
    if (!request_has_json_content_type(request)) {
        return httpd_resp_send_err(request, HTTPD_400_BAD_REQUEST,
                                   "Content-Type must be application/json");
    }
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
                                       "Could not read remote configuration");
        }
        received += result;
    }
    body[received] = '\0';

    cJSON *root = cJSON_Parse(body);
    cJSON *ssid = root != NULL
        ? cJSON_GetObjectItemCaseSensitive(root, "ssid") : NULL;
    cJSON *password = root != NULL
        ? cJSON_GetObjectItemCaseSensitive(root, "password") : NULL;
    cJSON *api_url = root != NULL
        ? cJSON_GetObjectItemCaseSensitive(root, "apiBase") : NULL;
    cJSON *device_token = root != NULL
        ? cJSON_GetObjectItemCaseSensitive(root, "deviceToken") : NULL;
    bool valid = cJSON_IsString(ssid) && cJSON_IsString(password) &&
                 cJSON_IsString(api_url) && cJSON_IsString(device_token);
    if (!valid) {
        cJSON_Delete(root);
        return httpd_resp_send_err(request, HTTPD_400_BAD_REQUEST,
                                   "Invalid remote connection settings");
    }

    esp_err_t err = remote_api_save_config(
        ssid->valuestring, password->valuestring,
        api_url->valuestring, device_token->valuestring);
    cJSON_Delete(root);
    if (err == ESP_ERR_INVALID_ARG) {
        return httpd_resp_send_err(request, HTTPD_400_BAD_REQUEST,
                                   "Invalid remote connection settings");
    }
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Could not save remote connection settings: %s",
                 esp_err_to_name(err));
        return service_unavailable(request, "Could not save or apply settings");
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
    if (esp_netif_create_default_wifi_sta() == NULL) {
        return ESP_FAIL;
    }

    s_state_mutex = xSemaphoreCreateMutex();
    s_command_queue = xQueueCreate(4, sizeof(web_ui_command_t));
    if (s_state_mutex == NULL || s_command_queue == NULL) {
        return ESP_ERR_NO_MEM;
    }

    wifi_init_config_t wifi_config = WIFI_INIT_CONFIG_DEFAULT();
    ESP_RETURN_ON_ERROR(esp_wifi_init(&wifi_config), TAG, "Failed to initialize Wi-Fi");
    ESP_RETURN_ON_ERROR(esp_wifi_set_storage(WIFI_STORAGE_RAM), TAG,
                        "Could not disable Wi-Fi driver credential persistence");
    ESP_RETURN_ON_ERROR(esp_wifi_set_mode(WIFI_MODE_APSTA), TAG,
                        "Failed to set access point/station mode");
    ESP_RETURN_ON_ERROR(remote_api_init(), TAG,
                        "Failed to initialize remote controller connection");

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
    const httpd_uri_t remote_config_uri = {
        .uri = "/api/remote-config",
        .method = HTTP_POST,
        .handler = remote_config_handler,
    };
    ESP_RETURN_ON_ERROR(httpd_register_uri_handler(server, &root_uri), TAG,
                        "Failed to register dashboard");
    ESP_RETURN_ON_ERROR(httpd_register_uri_handler(server, &state_uri), TAG,
                        "Failed to register state endpoint");
    ESP_RETURN_ON_ERROR(httpd_register_uri_handler(server, &config_uri), TAG,
                        "Failed to register configuration endpoint");
    ESP_RETURN_ON_ERROR(httpd_register_uri_handler(server, &remote_config_uri), TAG,
                        "Failed to register remote configuration endpoint");

    ESP_LOGI(TAG, "Wi-Fi AP '%s' started; password: %s; local dashboard http://192.168.4.1",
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

bool web_ui_get_state(web_ui_state_t *state)
{
    if (state == NULL || s_state_mutex == NULL) {
        return false;
    }
    if (xSemaphoreTake(s_state_mutex, pdMS_TO_TICKS(100)) != pdTRUE) {
        return false;
    }
    *state = s_state;
    xSemaphoreGive(s_state_mutex);
    return true;
}

bool web_ui_submit_command(const web_ui_command_t *command)
{
    return command != NULL && s_command_queue != NULL &&
           xQueueSend(s_command_queue, command, 0) == pdTRUE;
}
