#pragma once

/* Copy to mqtt_config.h and fill in the values for your installation.
 * mqtt_config.h is ignored by git so credentials stay local. */
#ifndef HUMIDIFIER_WIFI_SSID
#define HUMIDIFIER_WIFI_SSID "YOUR_WIFI_SSID"
#endif
#ifndef HUMIDIFIER_WIFI_PASSWORD
#define HUMIDIFIER_WIFI_PASSWORD "YOUR_WIFI_PASSWORD"
#endif
#ifndef HUMIDIFIER_MQTT_BROKER_URI
#define HUMIDIFIER_MQTT_BROKER_URI "mqtts://YOUR_MQTT_BROKER:8883"
#endif
#ifndef HUMIDIFIER_MQTT_DEVICE_ID
#define HUMIDIFIER_MQTT_DEVICE_ID "01"
#endif
#ifndef HUMIDIFIER_MQTT_USERNAME
#define HUMIDIFIER_MQTT_USERNAME "YOUR_MQTT_USERNAME"
#endif
#ifndef HUMIDIFIER_MQTT_PASSWORD
#define HUMIDIFIER_MQTT_PASSWORD "YOUR_MQTT_PASSWORD"
#endif
