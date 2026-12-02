#pragma once

#include "esp_err.h"
#include <stdbool.h>

typedef struct {
    int active_sensor;
    float hum_threshold;
    float temp_threshold;
} web_ui_command_t;

typedef struct {
    int active_sensor;
    float weather_humidity;
    float weather_temperature;
    float weather_hum_threshold;
    float weather_temp_threshold;
    bool weather_sensor_error;
    float dht_humidity;
    float dht_temperature;
    float dht_hum_threshold;
    float dht_temp_threshold;
    bool dht_sensor_error;
} web_ui_state_t;

esp_err_t web_ui_init(void);
void web_ui_publish_state(const web_ui_state_t *state);
bool web_ui_receive_command(web_ui_command_t *command);
bool web_ui_get_state(web_ui_state_t *state);
bool web_ui_submit_command(const web_ui_command_t *command);
