#pragma once

#include "esp_err.h"
#include "web_ui.h"

esp_err_t remote_api_init(void);
esp_err_t remote_api_start(void);
esp_err_t remote_api_save_config(const char *ssid, const char *password,
                                 const char *api_url, const char *device_token);
void remote_api_publish_local_config(const web_ui_command_t *command);
