#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "esp_err.h"


#define WIREHID_CONFIG_NAMESPACE "wirehid"

typedef struct {
    char device_name[32];
    char ble_name[32];
    char wifi_ssid[32];
    char wifi_password[64];
    uint16_t tcp_port;
    uint8_t wifi_channel;
    bool wifi_enabled;
    bool ble_enabled;
} wirehid_config_t;

void wirehid_config_set_defaults(wirehid_config_t *config);
esp_err_t wirehid_config_load(wirehid_config_t *config);
esp_err_t wirehid_config_save(const wirehid_config_t *config);
esp_err_t wirehid_config_import_json(const char *json_text, wirehid_config_t *config, char *error_text, size_t error_text_size);
void wirehid_config_finalize_defaults(wirehid_config_t *config, const char *fallback_device_name);
