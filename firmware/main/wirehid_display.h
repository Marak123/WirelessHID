#pragma once

#include <stdbool.h>
#include <stdint.h>

#include "esp_err.h"


typedef enum {
    WIREHID_DISPLAY_TRANSPORT_NONE = 0,
    WIREHID_DISPLAY_TRANSPORT_BLE = 1,
    WIREHID_DISPLAY_TRANSPORT_TCP = 2,
} wirehid_display_transport_t;

typedef struct {
    char device_name[32];
    char wifi_ssid[32];
    char peer[32];
    char last_event[40];
    char usb_mode[16];
    bool usb_mounted;
    bool usb_suspended;
    bool usb_cdc_ready;
    bool usb_msc_ready;
    bool usb_storage_exposed;
    bool wifi_ready;
    bool wifi_hidden;
    int wifi_clients;
    bool ble_connected;
    bool ble_advertising;
    bool ble_notify_enabled;
    bool tcp_connected;
    bool sd_ready;
    bool maintenance_mode;
    bool adb_mode;
    bool adb_usb_host_ready;
    bool adb_phone_connected;
    bool adb_interface_ready;
    bool adb_client_connected;
    uint16_t tcp_port;
    uint16_t adb_tcp_port;
    uint32_t adb_rx_kb;
    uint32_t adb_tx_kb;
    bool session_stale;
    uint32_t last_packet_age_ms;
    wirehid_display_transport_t active_transport;
} wirehid_display_status_t;

esp_err_t wirehid_display_init(void);
void wirehid_display_boot_animation(const char *title, const char *subtitle);
void wirehid_display_show_message(const char *title, const char *line1, const char *line2, bool warning);
void wirehid_display_render(const wirehid_display_status_t *status);
