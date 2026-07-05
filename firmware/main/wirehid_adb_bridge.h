#pragma once

#include <stdbool.h>
#include <stdint.h>

#include "esp_err.h"

typedef struct {
    bool usb_host_ready;
    bool phone_connected;
    bool adb_interface_ready;
    bool tcp_client_connected;
    uint16_t tcp_port;
    uint32_t rx_kb;
    uint32_t tx_kb;
    char peer[32];
    char event[40];
} wirehid_adb_bridge_status_t;

typedef void (*wirehid_adb_bridge_status_cb_t)(
    const wirehid_adb_bridge_status_t *status,
    void *user_data
);

esp_err_t wirehid_adb_bridge_start(
    uint16_t tcp_port,
    wirehid_adb_bridge_status_cb_t status_cb,
    void *user_data
);
