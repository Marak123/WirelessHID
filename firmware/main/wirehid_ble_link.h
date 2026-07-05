#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "esp_err.h"

typedef void (*wirehid_ble_link_rx_cb_t)(const uint8_t *data, size_t length, void *user_data);

esp_err_t wirehid_ble_link_init(const char *device_name, wirehid_ble_link_rx_cb_t rx_cb, void *user_data);
bool wirehid_ble_link_is_connected(void);
bool wirehid_ble_link_notify_enabled(void);
bool wirehid_ble_link_is_advertising(void);
esp_err_t wirehid_ble_link_set_advertising_enabled(bool enabled);
esp_err_t wirehid_ble_link_disconnect(void);
void wirehid_ble_link_get_peer(char *buffer, size_t buffer_size);
