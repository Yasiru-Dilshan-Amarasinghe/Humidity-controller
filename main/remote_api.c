#include "remote_api.h"

#include "cJSON.h"
#include "esp_check.h"
#include "esp_crt_bundle.h"
#include "esp_event.h"
#include "esp_http_client.h"
#include "esp_log.h"
#include "esp_netif.h"
#include "esp_netif_sntp.h"
#include "esp_wifi.h"
#include "freertos/FreeRTOS.h"
#include "freertos/event_groups.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "nvs.h"
#include "web_ui.h"

#include <ctype.h>
#include <math.h>
#include <stdio.h>
#include <string.h>
#include <time.h>

#define REMOTE_WIFI_SSID_MAX 32
#define REMOTE_WIFI_PASSWORD_MAX 63
#define REMOTE_API_URL_MAX 255
#define REMOTE_DEVICE_TOKEN_LENGTH 64
#define REMOTE_POLL_INTERVAL_MS 5000
#define REMOTE_RESPONSE_MAX 256
#define REMOTE_CONNECTED_BIT BIT0

typedef struct {
    char ssid[REMOTE_WIFI_SSID_MAX + 1];
    char password[REMOTE_WIFI_PASSWORD_MAX + 1];
    char api_url[REMOTE_API_URL_MAX + 1];
    char device_token[REMOTE_DEVICE_TOKEN_LENGTH + 1];
    bool configured;
} remote_config_t;

typedef struct {
    char body[REMOTE_RESPONSE_MAX];
    size_t length;
    bool overflow;
} response_buffer_t;

static const char *TAG = "remote_api";
static remote_config_t s_config;
static SemaphoreHandle_t s_config_mutex;
static EventGroupHandle_t s_wifi_events;
static TaskHandle_t s_poll_task;
static volatile bool s_reconfiguring_wifi;
static bool s_last_config_valid;
static web_ui_command_t s_last_config;
static bool s_local_config_pending;
static web_ui_command_t s_pending_local_config;
static uint32_t s_local_config_revision;
static bool s_sntp_initialized;

static bool is_hex_token(const char *token)
{
    if (token == NULL || strlen(token) != REMOTE_DEVICE_TOKEN_LENGTH) {
        return false;
    }
    for (size_t i = 0; i < REMOTE_DEVICE_TOKEN_LENGTH; ++i) {
        if (!isxdigit((unsigned char)token[i])) {
            return false;
        }
    }
    return true;
}

static bool valid_api_url(const char *url)
{
    if (url == NULL || strncmp(url, "https://", 8) != 0 ||
        url[8] == '\0' || strchr(url, '?') != NULL || strchr(url, '#') != NULL) {
        return false;
    }
    const char *authority_end = strchr(url + 8, '/');
    size_t authority_length = authority_end == NULL
        ? strlen(url + 8)
        : (size_t)(authority_end - (url + 8));
    if (authority_length == 0 ||
        (authority_end != NULL &&
         (authority_end[1] != '\0' || strchr(authority_end + 1, '/') != NULL))) {
        return false;
    }
    for (size_t i = 0; i < authority_length; ++i) {
        char character = url[8 + i];
        if (!isalnum((unsigned char)character) &&
            character != '.' && character != '-' && character != ':') {
            return false;
        }
    }
    for (const char *character = url; *character != '\0'; ++character) {
        if (isspace((unsigned char)*character)) {
            return false;
        }
    }
    return true;
}

static esp_err_t read_nvs_string(nvs_handle_t handle, const char *key,
                                 char *value, size_t capacity)
{
    size_t length = capacity;
    esp_err_t err = nvs_get_str(handle, key, value, &length);
    if (err == ESP_ERR_NVS_NOT_FOUND) {
        value[0] = '\0';
        return ESP_OK;
    }
    if (err != ESP_OK) {
        return err;
    }
    if (length == 0 || length > capacity) {
        return ESP_ERR_INVALID_SIZE;
    }
    return ESP_OK;
}

static esp_err_t load_config(void)
{
    nvs_handle_t handle;
    esp_err_t err = nvs_open("ctrl_remote", NVS_READONLY, &handle);
    if (err == ESP_ERR_NVS_NOT_FOUND) {
        return ESP_OK;
    }
    if (err != ESP_OK) {
        return err;
    }

    err = read_nvs_string(handle, "ssid", s_config.ssid, sizeof(s_config.ssid));
    if (err == ESP_OK) {
        err = read_nvs_string(handle, "wifi_pass", s_config.password,
                              sizeof(s_config.password));
    }
    if (err == ESP_OK) {
        err = read_nvs_string(handle, "api_url", s_config.api_url,
                              sizeof(s_config.api_url));
    }
    if (err == ESP_OK) {
        err = read_nvs_string(handle, "device_key", s_config.device_token,
                              sizeof(s_config.device_token));
    }
    nvs_close(handle);
    if (err != ESP_OK) {
        return err;
    }

    size_t api_url_length = strlen(s_config.api_url);
    if (api_url_length > 0 && s_config.api_url[api_url_length - 1] == '/') {
        s_config.api_url[api_url_length - 1] = '\0';
    }
    bool has_any_setting = s_config.ssid[0] != '\0' ||
                           s_config.password[0] != '\0' ||
                           s_config.api_url[0] != '\0' ||
                           s_config.device_token[0] != '\0';
    if (!has_any_setting) {
        return ESP_OK;
    }

    s_config.configured =
        strlen(s_config.ssid) > 0 &&
        strlen(s_config.password) >= 8 &&
        valid_api_url(s_config.api_url) &&
        is_hex_token(s_config.device_token);
    if (!s_config.configured) {
        ESP_LOGE(TAG, "Stored remote settings are incomplete or invalid; "
                      "reconfigure them from the controller's local dashboard");
        memset(&s_config, 0, sizeof(s_config));
    }
    return ESP_OK;
}

static void wifi_event_handler(void *arg, esp_event_base_t event_base,
                               int32_t event_id, void *event_data)
{
    (void)arg;
    (void)event_data;
    if (event_base == WIFI_EVENT && event_id == WIFI_EVENT_STA_DISCONNECTED) {
        xEventGroupClearBits(s_wifi_events, REMOTE_CONNECTED_BIT);
        if (s_config.configured && !s_reconfiguring_wifi) {
            ESP_LOGW(TAG, "Router Wi-Fi disconnected; reconnecting");
            esp_wifi_connect();
        }
    } else if (event_base == IP_EVENT && event_id == IP_EVENT_STA_GOT_IP) {
        xEventGroupSetBits(s_wifi_events, REMOTE_CONNECTED_BIT);
        ESP_LOGI(TAG, "Connected to router Wi-Fi; remote polling enabled");
    }
}

esp_err_t remote_api_init(void)
{
    s_config_mutex = xSemaphoreCreateMutex();
    s_wifi_events = xEventGroupCreate();
    if (s_config_mutex == NULL || s_wifi_events == NULL) {
        return ESP_ERR_NO_MEM;
    }

    ESP_RETURN_ON_ERROR(load_config(), TAG, "Could not read remote settings");
    s_local_config_revision = esp_random();
    ESP_RETURN_ON_ERROR(
        esp_event_handler_register(WIFI_EVENT, WIFI_EVENT_STA_DISCONNECTED,
                                   wifi_event_handler, NULL),
        TAG, "Could not register Wi-Fi reconnect handler");
    ESP_RETURN_ON_ERROR(
        esp_event_handler_register(IP_EVENT, IP_EVENT_STA_GOT_IP,
                                   wifi_event_handler, NULL),
        TAG, "Could not register Wi-Fi address handler");

    if (s_config.configured) {
        wifi_config_t station_config = {0};
        memcpy(station_config.sta.ssid, s_config.ssid, strlen(s_config.ssid));
        memcpy(station_config.sta.password, s_config.password,
               strlen(s_config.password));
        station_config.sta.threshold.authmode = WIFI_AUTH_WPA2_PSK;
        ESP_RETURN_ON_ERROR(
            esp_wifi_set_config(WIFI_IF_STA, &station_config),
            TAG, "Could not configure router Wi-Fi");
    }
    return ESP_OK;
}

void remote_api_publish_local_config(const web_ui_command_t *command)
{
    if (command == NULL || !s_config.configured ||
        xSemaphoreTake(s_config_mutex, pdMS_TO_TICKS(100)) != pdTRUE) {
        return;
    }
    s_pending_local_config = *command;
    ++s_local_config_revision;
    s_local_config_pending = true;
    xSemaphoreGive(s_config_mutex);
}

static esp_err_t save_nvs_config(const remote_config_t *config)
{
    nvs_handle_t handle;
    ESP_RETURN_ON_ERROR(nvs_open("ctrl_remote", NVS_READWRITE, &handle),
                        TAG, "Could not open remote settings");
    esp_err_t err = nvs_set_str(handle, "ssid", config->ssid);
    if (err == ESP_OK) err = nvs_set_str(handle, "wifi_pass", config->password);
    if (err == ESP_OK) err = nvs_set_str(handle, "api_url", config->api_url);
    if (err == ESP_OK) err = nvs_set_str(handle, "device_key", config->device_token);
    if (err == ESP_OK) err = nvs_commit(handle);
    nvs_close(handle);
    return err;
}

esp_err_t remote_api_save_config(const char *ssid, const char *password,
                                 const char *api_url, const char *device_token)
{
    if (ssid == NULL || password == NULL || api_url == NULL ||
        device_token == NULL || strlen(ssid) == 0 ||
        strlen(ssid) > REMOTE_WIFI_SSID_MAX ||
        strlen(password) < 8 || strlen(password) > REMOTE_WIFI_PASSWORD_MAX ||
        strlen(api_url) > REMOTE_API_URL_MAX ||
        !valid_api_url(api_url) || !is_hex_token(device_token)) {
        return ESP_ERR_INVALID_ARG;
    }

    remote_config_t next = {0};
    strlcpy(next.ssid, ssid, sizeof(next.ssid));
    strlcpy(next.password, password, sizeof(next.password));
    strlcpy(next.api_url, api_url, sizeof(next.api_url));
    size_t api_url_length = strlen(next.api_url);
    if (api_url_length > 0 && next.api_url[api_url_length - 1] == '/') {
        next.api_url[api_url_length - 1] = '\0';
    }
    strlcpy(next.device_token, device_token, sizeof(next.device_token));
    next.configured = true;

    esp_err_t err = save_nvs_config(&next);
    if (err != ESP_OK) {
        return err;
    }

    xSemaphoreTake(s_config_mutex, portMAX_DELAY);
    s_config = next;
    xSemaphoreGive(s_config_mutex);

    wifi_config_t station_config = {0};
    memcpy(station_config.sta.ssid, next.ssid, strlen(next.ssid));
    memcpy(station_config.sta.password, next.password, strlen(next.password));
    station_config.sta.threshold.authmode = WIFI_AUTH_WPA2_PSK;

    s_reconfiguring_wifi = true;
    xEventGroupClearBits(s_wifi_events, REMOTE_CONNECTED_BIT);
    esp_wifi_disconnect();
    err = esp_wifi_set_mode(WIFI_MODE_APSTA);
    if (err == ESP_OK) {
        err = esp_wifi_set_config(WIFI_IF_STA, &station_config);
    }
    s_reconfiguring_wifi = false;
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Saved remote settings but could not apply Wi-Fi settings: %s",
                 esp_err_to_name(err));
        return err;
    }

    if (s_poll_task != NULL) {
        err = esp_wifi_connect();
    }
    if (s_poll_task != NULL && err != ESP_OK && err != ESP_ERR_WIFI_CONN) {
        ESP_LOGE(TAG, "Settings saved, but router connection could not start: %s",
                 esp_err_to_name(err));
        return err;
    }
    return remote_api_start();
}

static float safe_json_float(float value)
{
    return isfinite(value) ? value : 0.0f;
}

static bool synchronize_clock(void)
{
    if (time(NULL) > 1735689600) {
        return true;
    }

    if (!s_sntp_initialized) {
        esp_sntp_config_t config =
            ESP_NETIF_SNTP_DEFAULT_CONFIG("pool.ntp.org");
        esp_err_t err = esp_netif_sntp_init(&config);
        if (err != ESP_OK) {
            ESP_LOGE(TAG, "Could not initialize time synchronization: %s",
                     esp_err_to_name(err));
            return false;
        }
        s_sntp_initialized = true;
    }

    esp_err_t err = esp_netif_sntp_sync_wait(pdMS_TO_TICKS(10000));
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "Waiting for system time synchronization failed: %s",
                 esp_err_to_name(err));
        return false;
    }
    ESP_LOGI(TAG, "System time synchronized for HTTPS certificate validation");
    return true;
}

static esp_err_t collect_response(esp_http_client_event_t *event)
{
    if (event->event_id != HTTP_EVENT_ON_DATA || event->user_data == NULL) {
        return ESP_OK;
    }
    response_buffer_t *response = event->user_data;
    if (event->data_len < 0 ||
        (size_t)event->data_len >= sizeof(response->body) - response->length) {
        response->overflow = true;
        return ESP_FAIL;
    }
    memcpy(response->body + response->length, event->data, event->data_len);
    response->length += event->data_len;
    response->body[response->length] = '\0';
    return ESP_OK;
}

static bool same_config(const web_ui_command_t *left,
                        const web_ui_command_t *right)
{
    return left->active_sensor == right->active_sensor &&
           fabsf(left->hum_threshold - right->hum_threshold) < 0.01f &&
           fabsf(left->temp_threshold - right->temp_threshold) < 0.01f;
}

static bool apply_remote_config(const char *body)
{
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
        ESP_LOGE(TAG, "Cloud API returned an invalid setpoint response");
        cJSON_Delete(root);
        return false;
    }

    web_ui_command_t command = {
        .active_sensor = active_sensor->valueint,
        .hum_threshold = (float)humidity->valuedouble,
        .temp_threshold = (float)temperature->valuedouble,
    };
    cJSON_Delete(root);

    if (s_last_config_valid && same_config(&command, &s_last_config)) {
        return true;
    }
    if (!web_ui_submit_command(&command)) {
        ESP_LOGW(TAG, "Controller command queue is full; cloud setpoint will retry");
        return false;
    }
    s_last_config = command;
    s_last_config_valid = true;
    ESP_LOGI(TAG, "Applied setpoints received from the authenticated cloud API");
    return true;
}

static void poll_cloud(void)
{
    remote_config_t config;
    bool has_local_config;
    web_ui_command_t local_config;
    uint32_t local_revision;
    if (xSemaphoreTake(s_config_mutex, pdMS_TO_TICKS(100)) != pdTRUE) {
        ESP_LOGW(TAG, "Could not read remote settings; retrying");
        return;
    }
    config = s_config;
    has_local_config = s_local_config_pending;
    local_config = s_pending_local_config;
    local_revision = s_local_config_revision;
    xSemaphoreGive(s_config_mutex);
    if (!config.configured) return;

    web_ui_state_t state;
    if (!web_ui_get_state(&state)) {
        ESP_LOGW(TAG, "Sensor state temporarily unavailable");
        return;
    }

    char url[REMOTE_API_URL_MAX + sizeof("/api/device/poll")];
    int url_length = snprintf(url, sizeof(url), "%s/api/device/poll", config.api_url);
    if (url_length < 0 || (size_t)url_length >= sizeof(url)) {
        ESP_LOGE(TAG, "Remote API URL is too long");
        return;
    }

    char body[768];
    int body_length = snprintf(
        body, sizeof(body),
        "{\"activeSensor\":%d,"
        "\"weather\":{\"humidity\":%.1f,\"temperature\":%.1f,"
        "\"humThreshold\":%.1f,\"tempThreshold\":%.1f,\"error\":%s},"
        "\"dht22\":{\"humidity\":%.1f,\"temperature\":%.1f,"
        "\"humThreshold\":%.1f,\"tempThreshold\":%.1f,\"error\":%s}}",
        state.active_sensor,
        safe_json_float(state.weather_humidity),
        safe_json_float(state.weather_temperature),
        safe_json_float(state.weather_hum_threshold),
        safe_json_float(state.weather_temp_threshold),
        state.weather_sensor_error ? "true" : "false",
        safe_json_float(state.dht_humidity),
        safe_json_float(state.dht_temperature),
        safe_json_float(state.dht_hum_threshold),
        safe_json_float(state.dht_temp_threshold),
        state.dht_sensor_error ? "true" : "false");
    if (body_length < 0 || (size_t)body_length >= sizeof(body)) {
        ESP_LOGE(TAG, "Could not create sensor state request");
        return;
    }
    if (has_local_config) {
        size_t body_offset = (size_t)body_length - 1;
        int appended = snprintf(
            body + body_offset, sizeof(body) - body_offset,
            ",\"localRevision\":%u,\"localConfig\":{\"activeSensor\":%d,"
            "\"humThreshold\":%.1f,\"tempThreshold\":%.1f}}",
            (unsigned int)local_revision,
            local_config.active_sensor,
            local_config.hum_threshold,
            local_config.temp_threshold);
        if (appended < 0 ||
            (size_t)appended >= sizeof(body) - body_offset) {
            ESP_LOGE(TAG, "Could not append local setpoints to sensor state");
            return;
        }
        body_length = (int)(body_offset + (size_t)appended);
    }

    char authorization[sizeof("Bearer ") + REMOTE_DEVICE_TOKEN_LENGTH];
    snprintf(authorization, sizeof(authorization), "Bearer %s", config.device_token);
    response_buffer_t response = {0};
    esp_http_client_config_t client_config = {
        .url = url,
        .method = HTTP_METHOD_POST,
        .timeout_ms = 5000,
        .buffer_size = 512,
        .buffer_size_tx = 512,
        .event_handler = collect_response,
        .user_data = &response,
        .crt_bundle_attach = esp_crt_bundle_attach,
    };
    esp_http_client_handle_t client = esp_http_client_init(&client_config);
    if (client == NULL) {
        ESP_LOGE(TAG, "Could not create HTTPS client");
        return;
    }

    esp_http_client_set_header(client, "Content-Type", "application/json");
    esp_http_client_set_header(client, "Authorization", authorization);
    esp_http_client_set_post_field(client, body, body_length);
    esp_err_t err = esp_http_client_perform(client);
    int status = esp_http_client_get_status_code(client);
    if (err == ESP_OK && status == 200 && !response.overflow) {
        if (apply_remote_config(response.body) &&
            has_local_config &&
            xSemaphoreTake(s_config_mutex, pdMS_TO_TICKS(100)) == pdTRUE) {
            if (s_local_config_pending &&
                same_config(&s_pending_local_config, &local_config)) {
                s_local_config_pending = false;
            }
            xSemaphoreGive(s_config_mutex);
        }
    } else if (err != ESP_OK) {
        ESP_LOGW(TAG, "Cloud poll failed: %s", esp_err_to_name(err));
    } else {
        ESP_LOGW(TAG, "Cloud poll returned HTTP %d", status);
    }
    esp_http_client_cleanup(client);
}

static void remote_poll_task(void *arg)
{
    (void)arg;
    while (true) {
        EventBits_t bits = xEventGroupWaitBits(
            s_wifi_events, REMOTE_CONNECTED_BIT, pdFALSE, pdTRUE,
            pdMS_TO_TICKS(10000));
        if ((bits & REMOTE_CONNECTED_BIT) != 0) {
            if (synchronize_clock()) {
                poll_cloud();
            }
        }
        vTaskDelay(pdMS_TO_TICKS(REMOTE_POLL_INTERVAL_MS));
    }
}

esp_err_t remote_api_start(void)
{
    if (!s_config.configured || s_poll_task != NULL) {
        return ESP_OK;
    }
    esp_err_t err = esp_wifi_connect();
    if (err != ESP_OK && err != ESP_ERR_WIFI_CONN) {
        return err;
    }
    if (xTaskCreate(remote_poll_task, "remote_api", 6144, NULL, 4,
                    &s_poll_task) != pdPASS) {
        s_poll_task = NULL;
        return ESP_ERR_NO_MEM;
    }
    return ESP_OK;
}
