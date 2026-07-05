#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdarg.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

#include "cJSON.h"
#include "class/hid/hid_device.h"
#include "driver/gpio.h"
#include "esp_check.h"
#include "esp_event.h"
#include "esp_log.h"
#include "esp_mac.h"
#include "esp_netif.h"
#include "esp_attr.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "esp_wifi.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "lwip/err.h"
#include "lwip/inet.h"
#include "lwip/sockets.h"
#include "lwip/tcp.h"
#include "nvs_flash.h"
#include "tinyusb.h"
#include "tinyusb_cdc_acm.h"
#include "tinyusb_console.h"
#include "tinyusb_default_config.h"
#include "tusb.h"
#include "wirehid_adb_bridge.h"
#include "wirehid_ble_link.h"
#include "wirehid_config.h"
#include "wirehid_display.h"
#include "wirehid_led.h"
#include "wirehid_storage.h"


#define WIREHID_BOOT_BUTTON_GPIO 0
#define WIREHID_AP_MAX_STA 1
#define WIREHID_HEARTBEAT_TIMEOUT_MS 1200
#define WIREHID_BLE_NOTIFY_GRACE_MS 3000
#define WIREHID_BLE_SESSION_GRACE_MS 4000
#define WIREHID_GUARD_POLL_MS 100
#define WIREHID_DISPLAY_REFRESH_MS 200
#define WIREHID_MAX_CLIPBOARD_TEXT 1024
#define WIREHID_MAINTENANCE_HOLD_MS 1800
#define WIREHID_MAINTENANCE_POLL_MS 50
#define WIREHID_MAINTENANCE_MAGIC 0x57484D53u
#define WIREHID_ADB_MAGIC 0x57484144u
#define WIREHID_ADB_CLICK_WINDOW_MS 1200
#define WIREHID_ADB_CLICK_MAX_HOLD_MS 700

#define WIREHID_REPORT_ID_KEYBOARD 1
#define WIREHID_REPORT_ID_MOUSE 2

#ifndef CONFIG_WIREHID_ADB_TCP_PORT
#define CONFIG_WIREHID_ADB_TCP_PORT 5039
#endif

#define WIREHID_USB_PID_RUNTIME 0x4005
#define WIREHID_USB_PID_MAINT 0x4006

#define WIREHID_TCP_LINE_BUFFER_SIZE 4096
#define WIREHID_CLIPBOARD_DELAY_MS 10
#define WIREHID_HID_READY_TIMEOUT_MS 12

#define WH_FLAG_LEFT_BUTTON 0x0100
#define WH_FLAG_RIGHT_BUTTON 0x0200
#define WH_FLAG_MIDDLE_BUTTON 0x0400
#define WH_FLAG_X1_BUTTON 0x0800
#define WH_FLAG_X2_BUTTON 0x1000

static const char *TAG = "wirehid";

typedef struct {
    char text[WIREHID_MAX_CLIPBOARD_TEXT + 1];
    size_t length;
} wirehid_clipboard_job_t;

typedef enum {
    WIREHID_USB_MODE_RUNTIME = 0,
    WIREHID_USB_MODE_MAINTENANCE = 1,
} wirehid_usb_mode_t;

static SemaphoreHandle_t s_hid_mutex = NULL;
static SemaphoreHandle_t s_state_mutex = NULL;
static SemaphoreHandle_t s_mouse_motion_mutex = NULL;
static QueueHandle_t s_clipboard_queue = NULL;
static TaskHandle_t s_mouse_motion_task_handle = NULL;

static wirehid_config_t s_config = {0};
static wirehid_display_status_t s_display_status = {0};

static uint8_t s_keyboard_modifiers = 0;
static uint8_t s_keyboard_keys[6] = {0};
static uint8_t s_mouse_buttons = 0;
static int32_t s_pending_mouse_dx = 0;
static int32_t s_pending_mouse_dy = 0;

static int64_t s_last_packet_us = 0;
static bool s_clipboard_busy = false;
static bool s_maintenance_mode = false;
static bool s_adb_mode = false;
static bool s_wifi_stack_ready = false;
static bool s_wifi_running = false;
static bool s_ble_stack_ready = false;
static bool s_usb_console_ready = false;
static bool s_display_ready = false;
static bool s_wifi_paused_for_ble = false;

static uint32_t s_rx_total = 0;
static uint32_t s_rx_interval_total = 0;
static uint32_t s_rx_interval_key = 0;
static uint32_t s_rx_interval_mouse = 0;
static uint32_t s_rx_interval_control = 0;
static int64_t s_last_rx_stats_us = 0;

static uint32_t s_hid_keyboard_reports = 0;
static uint32_t s_hid_mouse_reports = 0;
static uint32_t s_hid_ready_timeouts = 0;
static uint32_t s_hid_report_failures = 0;
static int32_t s_hid_mouse_dx_sent = 0;
static int32_t s_hid_mouse_dy_sent = 0;

static int s_tcp_listener_fd = -1;
static int s_tcp_client_fd = -1;

static char s_device_name[32] = "WireHID";
static char s_serial_number[24] = "wirehid-s3";
static char s_tcp_line_buffer[WIREHID_TCP_LINE_BUFFER_SIZE] = {0};
static size_t s_tcp_line_length = 0;
static char s_ble_line_buffer[WIREHID_TCP_LINE_BUFFER_SIZE] = {0};
static size_t s_ble_line_length = 0;
static RTC_NOINIT_ATTR uint32_t s_maintenance_request_magic;
static RTC_NOINIT_ATTR uint32_t s_adb_request_magic;

static const uint8_t s_hid_report_descriptor[] = {
    TUD_HID_REPORT_DESC_KEYBOARD(HID_REPORT_ID(WIREHID_REPORT_ID_KEYBOARD)),
    TUD_HID_REPORT_DESC_MOUSE(HID_REPORT_ID(WIREHID_REPORT_ID_MOUSE)),
};

static const tusb_desc_device_t s_runtime_device_descriptor = {
    .bLength = sizeof(tusb_desc_device_t),
    .bDescriptorType = TUSB_DESC_DEVICE,
    .bcdUSB = 0x0200,
    .bDeviceClass = TUSB_CLASS_MISC,
    .bDeviceSubClass = MISC_SUBCLASS_COMMON,
    .bDeviceProtocol = MISC_PROTOCOL_IAD,
    .bMaxPacketSize0 = CFG_TUD_ENDPOINT0_SIZE,
    .idVendor = TINYUSB_ESPRESSIF_VID,
    .idProduct = WIREHID_USB_PID_RUNTIME,
    .bcdDevice = 0x0101,
    .iManufacturer = 0x01,
    .iProduct = 0x02,
    .iSerialNumber = 0x03,
    .bNumConfigurations = 0x01,
};

static const tusb_desc_device_t s_maintenance_device_descriptor = {
    .bLength = sizeof(tusb_desc_device_t),
    .bDescriptorType = TUSB_DESC_DEVICE,
    .bcdUSB = 0x0200,
    .bDeviceClass = TUSB_CLASS_MISC,
    .bDeviceSubClass = MISC_SUBCLASS_COMMON,
    .bDeviceProtocol = MISC_PROTOCOL_IAD,
    .bMaxPacketSize0 = CFG_TUD_ENDPOINT0_SIZE,
    .idVendor = TINYUSB_ESPRESSIF_VID,
    .idProduct = WIREHID_USB_PID_MAINT,
    .bcdDevice = 0x0101,
    .iManufacturer = 0x01,
    .iProduct = 0x02,
    .iSerialNumber = 0x03,
    .bNumConfigurations = 0x01,
};

static const char *s_runtime_string_descriptor[] = {
    (char[]){0x09, 0x04},
    "WireHID",
    s_device_name,
    s_serial_number,
    "WireHID CDC",
    "WireHID HID",
};

static const char *s_maintenance_string_descriptor[] = {
    (char[]){0x09, 0x04},
    "WireHID",
    "WireHID Maintenance",
    s_serial_number,
    "WireHID CDC",
    "WireHID MSC",
};

static const uint8_t s_runtime_configuration_descriptor[] = {
    TUD_CONFIG_DESCRIPTOR(1, 3, 0, TUD_CONFIG_DESC_LEN + TUD_CDC_DESC_LEN + TUD_HID_DESC_LEN, TUSB_DESC_CONFIG_ATT_REMOTE_WAKEUP, 100),
    TUD_CDC_DESCRIPTOR(0, 4, 0x81, 8, 0x02, 0x82, (TUD_OPT_HIGH_SPEED ? 512 : 64)),
    TUD_HID_DESCRIPTOR(2, 5, false, sizeof(s_hid_report_descriptor), 0x83, 16, 1),
};

static const uint8_t s_maintenance_configuration_descriptor[] = {
    TUD_CONFIG_DESCRIPTOR(1, 3, 0, TUD_CONFIG_DESC_LEN + TUD_CDC_DESC_LEN + TUD_MSC_DESC_LEN, TUSB_DESC_CONFIG_ATT_REMOTE_WAKEUP, 100),
    TUD_CDC_DESCRIPTOR(0, 4, 0x81, 8, 0x02, 0x82, (TUD_OPT_HIGH_SPEED ? 512 : 64)),
    TUD_MSC_DESCRIPTOR(2, 5, 0x03, 0x83, (TUD_OPT_HIGH_SPEED ? 512 : 64)),
};

static void wirehid_usb_event_handler(tinyusb_event_t *event, void *arg);
static void handle_packet_line_with_transport(const char *line, wirehid_display_transport_t transport);
static void ble_link_rx_callback(const uint8_t *data, size_t length, void *user_data);
static esp_err_t wirehid_wifi_start(void);
static void wirehid_wifi_stop(void);
static void wirehid_transport_activate(wirehid_display_transport_t transport, const char *peer);
static void wirehid_transport_deactivate(wirehid_display_transport_t transport);
static void wirehid_update_usb_storage_state(bool exposed);
static const char *wirehid_reset_reason_text(esp_reset_reason_t reason);
static bool wirehid_consume_maintenance_request(void);
static bool wirehid_consume_adb_request(void);
static void wirehid_request_adb_reboot(const char *source);
static void wirehid_request_runtime_reboot(const char *source);
#if CONFIG_WIREHID_ENABLE_ADB_BRIDGE
static void wirehid_adb_status_callback(const wirehid_adb_bridge_status_t *status, void *user_data);
#endif
static void maintenance_button_task(void *arg);


uint8_t const *tud_hid_descriptor_report_cb(uint8_t instance)
{
    (void) instance;
    return s_hid_report_descriptor;
}

uint16_t tud_hid_get_report_cb(uint8_t instance, uint8_t report_id, hid_report_type_t report_type, uint8_t *buffer, uint16_t reqlen)
{
    (void) instance;
    (void) report_id;
    (void) report_type;
    (void) buffer;
    (void) reqlen;
    return 0;
}

void tud_hid_set_report_cb(uint8_t instance, uint8_t report_id, hid_report_type_t report_type, uint8_t const *buffer, uint16_t bufsize)
{
    (void) instance;
    (void) report_id;
    (void) report_type;
    (void) buffer;
    (void) bufsize;
}

static int clamp_i8(int value)
{
    if (value > 127) {
        return 127;
    }
    if (value < -127) {
        return -127;
    }
    return value;
}

static TickType_t ticks_at_least_one(uint32_t timeout_ms)
{
    TickType_t ticks = pdMS_TO_TICKS(timeout_ms);
    return ticks > 0 ? ticks : 1;
}

static bool wait_hid_ready(uint32_t timeout_ms)
{
    const int64_t deadline_us = esp_timer_get_time() + ((int64_t) timeout_ms * 1000);
    while (esp_timer_get_time() < deadline_us) {
        if (tud_mounted() && tud_hid_ready()) {
            return true;
        }
        vTaskDelay(ticks_at_least_one(1));
    }
    if (tud_mounted() && tud_hid_ready()) {
        return true;
    }
    s_hid_ready_timeouts++;
    return false;
}

static void send_keyboard_report_locked(void)
{
    if (!wait_hid_ready(WIREHID_HID_READY_TIMEOUT_MS)) {
        return;
    }
    if (tud_hid_keyboard_report(WIREHID_REPORT_ID_KEYBOARD, s_keyboard_modifiers, s_keyboard_keys)) {
        s_hid_keyboard_reports++;
    } else {
        s_hid_report_failures++;
    }
}

static void send_mouse_report_locked(int dx, int dy, int wheel)
{
    bool must_send = true;
    while (must_send || dx != 0 || dy != 0 || wheel != 0) {
        int step_x = clamp_i8(dx);
        int step_y = clamp_i8(dy);
        int step_wheel = clamp_i8(wheel);

        if (!wait_hid_ready(WIREHID_HID_READY_TIMEOUT_MS)) {
            return;
        }

        if (tud_hid_mouse_report(WIREHID_REPORT_ID_MOUSE, s_mouse_buttons, step_x, step_y, step_wheel, 0)) {
            s_hid_mouse_reports++;
            s_hid_mouse_dx_sent += step_x;
            s_hid_mouse_dy_sent += step_y;
        } else {
            s_hid_report_failures++;
            return;
        }
        dx -= step_x;
        dy -= step_y;
        wheel -= step_wheel;
        must_send = false;
    }
}

static void release_all_locked(void)
{
    memset(s_keyboard_keys, 0, sizeof(s_keyboard_keys));
    s_keyboard_modifiers = 0;
    s_mouse_buttons = 0;
    send_keyboard_report_locked();
    send_mouse_report_locked(0, 0, 0);
}

static void release_all_inputs(void)
{
    if (s_hid_mutex == NULL) {
        return;
    }
    if (s_mouse_motion_mutex != NULL && xSemaphoreTake(s_mouse_motion_mutex, pdMS_TO_TICKS(1)) == pdTRUE) {
        s_pending_mouse_dx = 0;
        s_pending_mouse_dy = 0;
        xSemaphoreGive(s_mouse_motion_mutex);
    }
    if (xSemaphoreTake(s_hid_mutex, pdMS_TO_TICKS(50)) == pdTRUE) {
        release_all_locked();
        xSemaphoreGive(s_hid_mutex);
    }
}

static void apply_keyboard_event(uint8_t usage, uint8_t modifier_mask, bool is_down)
{
    if (s_hid_mutex == NULL) {
        return;
    }

    if (xSemaphoreTake(s_hid_mutex, pdMS_TO_TICKS(50)) != pdTRUE) {
        return;
    }

    if (modifier_mask != 0) {
        if (is_down) {
            s_keyboard_modifiers |= modifier_mask;
        } else {
            s_keyboard_modifiers &= (uint8_t) ~modifier_mask;
        }
    }

    if (usage != 0) {
        if (is_down) {
            bool already_present = false;
            for (size_t i = 0; i < sizeof(s_keyboard_keys); ++i) {
                if (s_keyboard_keys[i] == usage) {
                    already_present = true;
                    break;
                }
            }

            if (!already_present) {
                for (size_t i = 0; i < sizeof(s_keyboard_keys); ++i) {
                    if (s_keyboard_keys[i] == 0) {
                        s_keyboard_keys[i] = usage;
                        break;
                    }
                }
            }
        } else {
            for (size_t i = 0; i < sizeof(s_keyboard_keys); ++i) {
                if (s_keyboard_keys[i] == usage) {
                    s_keyboard_keys[i] = 0;
                }
            }
        }
    }

    send_keyboard_report_locked();
    xSemaphoreGive(s_hid_mutex);
}

static uint8_t mouse_flags_to_buttons(int flags)
{
    uint8_t buttons = 0;
    if (flags & WH_FLAG_LEFT_BUTTON) {
        buttons |= 0x01;
    }
    if (flags & WH_FLAG_RIGHT_BUTTON) {
        buttons |= 0x02;
    }
    if (flags & WH_FLAG_MIDDLE_BUTTON) {
        buttons |= 0x04;
    }
    if (flags & WH_FLAG_X1_BUTTON) {
        buttons |= 0x08;
    }
    if (flags & WH_FLAG_X2_BUTTON) {
        buttons |= 0x10;
    }
    return buttons;
}

static void apply_mouse_button_event(int flags, bool is_down)
{
    uint8_t mask = mouse_flags_to_buttons(flags);
    if (mask == 0 || s_hid_mutex == NULL) {
        return;
    }

    if (xSemaphoreTake(s_hid_mutex, pdMS_TO_TICKS(50)) != pdTRUE) {
        return;
    }

    if (is_down) {
        s_mouse_buttons |= mask;
    } else {
        s_mouse_buttons &= (uint8_t) ~mask;
    }

    send_mouse_report_locked(0, 0, 0);
    xSemaphoreGive(s_hid_mutex);
}

static void apply_mouse_motion_event(int dx, int dy)
{
    if ((dx == 0 && dy == 0) || s_mouse_motion_mutex == NULL || s_clipboard_busy) {
        return;
    }

    if (xSemaphoreTake(s_mouse_motion_mutex, pdMS_TO_TICKS(1)) != pdTRUE) {
        return;
    }

    s_pending_mouse_dx += dx;
    s_pending_mouse_dy += dy;
    xSemaphoreGive(s_mouse_motion_mutex);

    if (s_mouse_motion_task_handle != NULL) {
        xTaskNotifyGive(s_mouse_motion_task_handle);
    }
}

static void apply_mouse_wheel_event(int raw_delta)
{
    int steps = raw_delta / 120;
    if (steps == 0) {
        if (raw_delta > 0) {
            steps = 1;
        } else if (raw_delta < 0) {
            steps = -1;
        }
    }

    if (steps == 0 || s_hid_mutex == NULL) {
        return;
    }

    if (xSemaphoreTake(s_hid_mutex, pdMS_TO_TICKS(50)) != pdTRUE) {
        return;
    }

    send_mouse_report_locked(0, 0, steps);
    xSemaphoreGive(s_hid_mutex);
}

static void mouse_motion_task(void *arg)
{
    (void) arg;

    while (true) {
        ulTaskNotifyTake(pdTRUE, portMAX_DELAY);

        while (true) {
            int32_t dx = 0;
            int32_t dy = 0;

            if (s_mouse_motion_mutex != NULL && xSemaphoreTake(s_mouse_motion_mutex, pdMS_TO_TICKS(1)) == pdTRUE) {
                dx = s_pending_mouse_dx;
                dy = s_pending_mouse_dy;
                s_pending_mouse_dx = 0;
                s_pending_mouse_dy = 0;
                xSemaphoreGive(s_mouse_motion_mutex);
            }

            if (dx == 0 && dy == 0) {
                break;
            }
            if (s_clipboard_busy || s_hid_mutex == NULL) {
                continue;
            }
            if (xSemaphoreTake(s_hid_mutex, pdMS_TO_TICKS(10)) == pdTRUE) {
                send_mouse_report_locked((int) dx, (int) dy, 0);
                xSemaphoreGive(s_hid_mutex);
            }
        }
    }
}

static void state_set_last_event(const char *fmt, ...)
{
    char buffer[sizeof(s_display_status.last_event)];
    va_list args;
    va_start(args, fmt);
    vsnprintf(buffer, sizeof(buffer), fmt, args);
    va_end(args);

    if (xSemaphoreTake(s_state_mutex, pdMS_TO_TICKS(20)) == pdTRUE) {
        snprintf(s_display_status.last_event, sizeof(s_display_status.last_event), "%s", buffer);
        xSemaphoreGive(s_state_mutex);
    }
}

static void state_mark_packet_received(wirehid_display_transport_t transport)
{
    s_last_packet_us = esp_timer_get_time();
    if (xSemaphoreTake(s_state_mutex, pdMS_TO_TICKS(20)) == pdTRUE) {
        s_display_status.active_transport = transport;
        s_display_status.session_stale = false;
        s_display_status.last_packet_age_ms = 0;
        xSemaphoreGive(s_state_mutex);
    }
}

static void copy_display_snapshot(wirehid_display_status_t *snapshot)
{
    if (!snapshot) {
        return;
    }

    memset(snapshot, 0, sizeof(*snapshot));
    if (xSemaphoreTake(s_state_mutex, pdMS_TO_TICKS(20)) == pdTRUE) {
        *snapshot = s_display_status;
        if (s_last_packet_us > 0 && snapshot->active_transport != WIREHID_DISPLAY_TRANSPORT_NONE) {
            snapshot->last_packet_age_ms = (uint32_t) ((esp_timer_get_time() - s_last_packet_us) / 1000);
        } else {
            snapshot->last_packet_age_ms = 0;
        }
        xSemaphoreGive(s_state_mutex);
    }
}

static void state_update_led_from_snapshot(const wirehid_display_status_t *snapshot)
{
    if (!snapshot) {
        return;
    }

    if (snapshot->maintenance_mode) {
        wirehid_led_set_rgb(255, 180, 32, 10);
        return;
    }
    if (snapshot->session_stale) {
        wirehid_led_set_rgb(255, 72, 16, 10);
        return;
    }
    if (snapshot->active_transport == WIREHID_DISPLAY_TRANSPORT_TCP && snapshot->tcp_connected) {
        wirehid_led_set_rgb(32, 220, 64, 10);
        return;
    }
    if (snapshot->active_transport == WIREHID_DISPLAY_TRANSPORT_BLE && snapshot->ble_connected) {
        wirehid_led_set_rgb(64, 120, 255, 10);
        return;
    }
    if (snapshot->ble_advertising && snapshot->wifi_ready) {
        wirehid_led_set_rgb(32, 196, 200, 8);
        return;
    }
    if (snapshot->ble_advertising) {
        wirehid_led_set_rgb(120, 72, 255, 8);
        return;
    }
    if (snapshot->wifi_ready) {
        wirehid_led_set_rgb(24, 120, 255, 8);
        return;
    }
    wirehid_led_set_rgb(255, 48, 48, 7);
}

static void feed_line_buffer(char *buffer, size_t *line_length, const uint8_t *data, size_t length, void (*line_handler)(const char *))
{
    for (size_t i = 0; i < length; ++i) {
        char ch = (char) data[i];
        if (ch == '\n') {
            if (*line_length > 0) {
                buffer[*line_length] = '\0';
                line_handler(buffer);
                *line_length = 0;
            }
            continue;
        }
        if (ch == '\r') {
            continue;
        }
        if (*line_length < (WIREHID_TCP_LINE_BUFFER_SIZE - 1)) {
            buffer[(*line_length)++] = ch;
        } else {
            ESP_LOGW(TAG, "Dropping oversized packet line.");
            *line_length = 0;
        }
    }
}

static bool ascii_to_hid(char ch, uint8_t *usage, uint8_t *modifier)
{
    *usage = 0;
    *modifier = 0;

    if (ch >= 'a' && ch <= 'z') {
        *usage = 0x04 + (ch - 'a');
        return true;
    }
    if (ch >= 'A' && ch <= 'Z') {
        *usage = 0x04 + (ch - 'A');
        *modifier = 0x02;
        return true;
    }
    if (ch >= '1' && ch <= '9') {
        *usage = 0x1E + (ch - '1');
        return true;
    }
    if (ch == '0') {
        *usage = 0x27;
        return true;
    }

    switch (ch) {
        case '\n': *usage = 0x28; return true;
        case '\t': *usage = 0x2B; return true;
        case ' ': *usage = 0x2C; return true;
        case '-': *usage = 0x2D; return true;
        case '_': *usage = 0x2D; *modifier = 0x02; return true;
        case '=': *usage = 0x2E; return true;
        case '+': *usage = 0x2E; *modifier = 0x02; return true;
        case '[': *usage = 0x2F; return true;
        case '{': *usage = 0x2F; *modifier = 0x02; return true;
        case ']': *usage = 0x30; return true;
        case '}': *usage = 0x30; *modifier = 0x02; return true;
        case '\\': *usage = 0x31; return true;
        case '|': *usage = 0x31; *modifier = 0x02; return true;
        case ';': *usage = 0x33; return true;
        case ':': *usage = 0x33; *modifier = 0x02; return true;
        case '\'': *usage = 0x34; return true;
        case '"': *usage = 0x34; *modifier = 0x02; return true;
        case '`': *usage = 0x35; return true;
        case '~': *usage = 0x35; *modifier = 0x02; return true;
        case ',': *usage = 0x36; return true;
        case '<': *usage = 0x36; *modifier = 0x02; return true;
        case '.': *usage = 0x37; return true;
        case '>': *usage = 0x37; *modifier = 0x02; return true;
        case '/': *usage = 0x38; return true;
        case '?': *usage = 0x38; *modifier = 0x02; return true;
        case '!': *usage = 0x1E; *modifier = 0x02; return true;
        case '@': *usage = 0x1F; *modifier = 0x02; return true;
        case '#': *usage = 0x20; *modifier = 0x02; return true;
        case '$': *usage = 0x21; *modifier = 0x02; return true;
        case '%': *usage = 0x22; *modifier = 0x02; return true;
        case '^': *usage = 0x23; *modifier = 0x02; return true;
        case '&': *usage = 0x24; *modifier = 0x02; return true;
        case '*': *usage = 0x25; *modifier = 0x02; return true;
        case '(': *usage = 0x26; *modifier = 0x02; return true;
        case ')': *usage = 0x27; *modifier = 0x02; return true;
        default: return false;
    }
}

static void set_clipboard_keyboard_state(uint8_t modifier, uint8_t usage, uint32_t hold_ms)
{
    if (s_hid_mutex == NULL) {
        return;
    }
    if (xSemaphoreTake(s_hid_mutex, pdMS_TO_TICKS(50)) != pdTRUE) {
        return;
    }

    memset(s_keyboard_keys, 0, sizeof(s_keyboard_keys));
    s_keyboard_modifiers = modifier;
    if (usage != 0) {
        s_keyboard_keys[0] = usage;
    }
    send_keyboard_report_locked();
    xSemaphoreGive(s_hid_mutex);

    if (hold_ms > 0) {
        vTaskDelay(pdMS_TO_TICKS(hold_ms));
    }
}

static void queue_clipboard_text(const char *text)
{
    if (!text || s_clipboard_queue == NULL) {
        return;
    }

    wirehid_clipboard_job_t job = {0};
    job.length = strnlen(text, WIREHID_MAX_CLIPBOARD_TEXT);
    memcpy(job.text, text, job.length);
    job.text[job.length] = '\0';
    xQueueOverwrite(s_clipboard_queue, &job);
    state_set_last_event("clip %u", (unsigned int) job.length);
}

static void type_clipboard_text(const char *text, size_t length)
{
    release_all_inputs();
    uint8_t current_modifier = 0;

    for (size_t i = 0; i < length; ++i) {
        unsigned char raw = (unsigned char) text[i];
        if (raw == '\r') {
            continue;
        }
        char normalized = raw < 0x80 ? (char) raw : '?';
        uint8_t usage = 0;
        uint8_t modifier = 0;
        if (!ascii_to_hid(normalized, &usage, &modifier)) {
            ascii_to_hid('?', &usage, &modifier);
        }

        if (modifier != current_modifier) {
            current_modifier = modifier;
            set_clipboard_keyboard_state(current_modifier, 0, WIREHID_CLIPBOARD_DELAY_MS);
        }

        set_clipboard_keyboard_state(current_modifier, usage, WIREHID_CLIPBOARD_DELAY_MS);
        set_clipboard_keyboard_state(current_modifier, 0, 4);
    }
    set_clipboard_keyboard_state(0, 0, WIREHID_CLIPBOARD_DELAY_MS);
    release_all_inputs();
}

static int json_get_int(cJSON *root, const char *name, int default_value)
{
    cJSON *item = cJSON_GetObjectItemCaseSensitive(root, name);
    if (cJSON_IsNumber(item)) {
        return item->valueint;
    }
    return default_value;
}

static const char *json_get_string(cJSON *root, const char *name)
{
    cJSON *item = cJSON_GetObjectItemCaseSensitive(root, name);
    if (cJSON_IsString(item) && item->valuestring != NULL) {
        return item->valuestring;
    }
    return "";
}

static void record_rx_packet(const char *kind)
{
    s_rx_total++;
    s_rx_interval_total++;

    if (kind && strcmp(kind, "key") == 0) {
        s_rx_interval_key++;
    } else if (kind && strcmp(kind, "mouse") == 0) {
        s_rx_interval_mouse++;
    } else if (kind && strcmp(kind, "control") == 0) {
        s_rx_interval_control++;
    }

    int64_t now_us = esp_timer_get_time();
    if (s_last_rx_stats_us == 0) {
        s_last_rx_stats_us = now_us;
        return;
    }
    int64_t stats_interval_us = (s_rx_interval_key > 0 || s_rx_interval_mouse > 0) ? 2000000 : 15000000;
    if ((now_us - s_last_rx_stats_us) < stats_interval_us) {
        return;
    }

    ESP_LOGI(TAG,
             "RX stats: total=%u interval=%u key=%u mouse=%u control=%u active=%s hid_key=%u hid_mouse=%u hid_timeout=%u hid_fail=%u hid_dx=%ld hid_dy=%ld",
             (unsigned int) s_rx_total,
             (unsigned int) s_rx_interval_total,
             (unsigned int) s_rx_interval_key,
             (unsigned int) s_rx_interval_mouse,
             (unsigned int) s_rx_interval_control,
             kind ? kind : "-",
             (unsigned int) s_hid_keyboard_reports,
             (unsigned int) s_hid_mouse_reports,
             (unsigned int) s_hid_ready_timeouts,
             (unsigned int) s_hid_report_failures,
             (long) s_hid_mouse_dx_sent,
             (long) s_hid_mouse_dy_sent);
    s_rx_interval_total = 0;
    s_rx_interval_key = 0;
    s_rx_interval_mouse = 0;
    s_rx_interval_control = 0;
    s_last_rx_stats_us = now_us;
}

static void handle_event_packet(cJSON *root)
{
    if (s_clipboard_busy) {
        return;
    }

    const char *event_name = json_get_string(root, "event_name");

    if (strcmp(event_name, "key_down") == 0 || strcmp(event_name, "key_up") == 0) {
        record_rx_packet("key");
        apply_keyboard_event(
            (uint8_t) json_get_int(root, "hid_usage", 0),
            (uint8_t) json_get_int(root, "hid_modifier", 0),
            strcmp(event_name, "key_down") == 0
        );
        return;
    }

    if (strcmp(event_name, "mouse_move") == 0) {
        record_rx_packet("mouse");
        apply_mouse_motion_event(json_get_int(root, "dx", 0), json_get_int(root, "dy", 0));
        return;
    }

    if (strcmp(event_name, "mouse_button_down") == 0 || strcmp(event_name, "mouse_button_up") == 0) {
        record_rx_packet("mouse");
        apply_mouse_button_event(
            json_get_int(root, "flags", 0),
            strcmp(event_name, "mouse_button_down") == 0
        );
        return;
    }

    if (strcmp(event_name, "mouse_wheel") == 0) {
        record_rx_packet("mouse");
        apply_mouse_wheel_event(json_get_int(root, "data", 0));
    }
}

static bool handle_fast_packet_line(const char *line)
{
    if (!line || !line[0]) {
        return false;
    }

    int a = 0;
    int b = 0;
    int c = 0;
    char extra = '\0';

    if ((line[0] == 'P' || line[0] == 'p') && line[1] == '\0') {
        record_rx_packet("control");
        return true;
    }

    if ((line[0] == 'R' || line[0] == 'r') && line[1] == '\0') {
        record_rx_packet("control");
        release_all_inputs();
        state_set_last_event("release all");
        return true;
    }

    if ((line[0] == 'H' || line[0] == 'h') && line[1] == ',') {
        char app[32] = {0};
        char transport[16] = {0};
        if (sscanf(line + 2, "%31[^,],%d,%15[^,]%c", app, &a, transport, &extra) == 3) {
            record_rx_packet("control");
            state_set_last_event("hello %s", transport);
            ESP_LOGI(TAG, "Host connected: %s proto=%d transport=%s", app, a, transport);
            return true;
        }
        return false;
    }

    if ((line[0] == 'K' || line[0] == 'k') && line[1] == ',') {
        if (sscanf(line + 2, "%d,%d,%d%c", &a, &b, &c, &extra) == 3) {
            record_rx_packet("key");
            apply_keyboard_event((uint8_t) b, (uint8_t) c, a != 0);
            return true;
        }
        return false;
    }

    if ((line[0] == 'm' || line[0] == 'M') && line[1] == ',') {
        if (sscanf(line + 2, "%d,%d%c", &a, &b, &extra) == 2) {
            record_rx_packet("mouse");
            apply_mouse_motion_event(a, b);
            return true;
        }
        return false;
    }

    if ((line[0] == 'w' || line[0] == 'W') && line[1] == ',') {
        if (sscanf(line + 2, "%d%c", &a, &extra) == 1) {
            record_rx_packet("mouse");
            apply_mouse_wheel_event(a);
            return true;
        }
        return false;
    }

    if ((line[0] == 'b' || line[0] == 'B') && line[1] == ',') {
        if (sscanf(line + 2, "%d,%d%c", &a, &b, &extra) == 2) {
            record_rx_packet("mouse");
            apply_mouse_button_event(b, a != 0);
            return true;
        }
        return false;
    }

    return false;
}

static void handle_tcp_line(const char *line)
{
    handle_packet_line_with_transport(line, WIREHID_DISPLAY_TRANSPORT_TCP);
}

static void handle_ble_line(const char *line)
{
    handle_packet_line_with_transport(line, WIREHID_DISPLAY_TRANSPORT_BLE);
}

static void ble_link_rx_callback(const uint8_t *data, size_t length, void *user_data)
{
    (void) user_data;
    if (!wirehid_ble_link_notify_enabled()) {
        ESP_LOGW(TAG, "Ignoring BLE payload before notifications are enabled.");
        return;
    }
    feed_line_buffer(s_ble_line_buffer, &s_ble_line_length, data, length, handle_ble_line);
}

static void handle_packet_line_with_transport(const char *line, wirehid_display_transport_t transport)
{
    if (transport == WIREHID_DISPLAY_TRANSPORT_BLE) {
        char ble_peer[24] = "-";
        if (s_ble_stack_ready) {
            wirehid_ble_link_get_peer(ble_peer, sizeof(ble_peer));
        }
        wirehid_transport_activate(WIREHID_DISPLAY_TRANSPORT_BLE, ble_peer);
    }

    state_mark_packet_received(transport);

    if (handle_fast_packet_line(line)) {
        return;
    }

    cJSON *root = cJSON_Parse(line);
    if (root == NULL) {
        ESP_LOGW(TAG, "Ignoring invalid packet line.");
        return;
    }

    const char *type = json_get_string(root, "type");
    if (strcmp(type, "control") == 0) {
        const char *command = json_get_string(root, "command");
        record_rx_packet("control");
        if (strcmp(command, "release_all") == 0) {
            release_all_inputs();
            state_set_last_event("release all");
        } else if (strcmp(command, "heartbeat") == 0) {
            /* timeout guard only */
        } else if (strcmp(command, "clipboard_text") == 0) {
            queue_clipboard_text(json_get_string(root, "text"));
        } else if (strcmp(command, "enter_adb_mode") == 0) {
            state_set_last_event("adb reboot");
            wirehid_request_adb_reboot("host command");
        }
    } else if (strcmp(type, "event") == 0) {
        handle_event_packet(root);
    } else if (strcmp(type, "hello") == 0) {
        record_rx_packet("control");
        state_set_last_event("hello %s", json_get_string(root, "transport"));
        ESP_LOGI(TAG, "Host connected: %s", json_get_string(root, "app"));
    }

    cJSON_Delete(root);
}

static bool wirehid_boot_button_pressed(void)
{
    const gpio_config_t config = {
        .pin_bit_mask = 1ULL << WIREHID_BOOT_BUTTON_GPIO,
        .mode = GPIO_MODE_INPUT,
        .pull_up_en = GPIO_PULLUP_ENABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type = GPIO_INTR_DISABLE,
    };
    gpio_config(&config);
    for (int attempt = 0; attempt < 40; ++attempt) {
        if (gpio_get_level(WIREHID_BOOT_BUTTON_GPIO) == 0) {
            return true;
        }
        vTaskDelay(pdMS_TO_TICKS(10));
    }
    return false;
}

static bool wirehid_consume_maintenance_request(void)
{
    if (s_maintenance_request_magic == WIREHID_MAINTENANCE_MAGIC) {
        s_maintenance_request_magic = 0;
        return true;
    }
    return false;
}

static bool wirehid_consume_adb_request(void)
{
    if (s_adb_request_magic == WIREHID_ADB_MAGIC) {
        s_adb_request_magic = 0;
        return true;
    }
    return false;
}

#if CONFIG_WIREHID_ENABLE_ADB_BRIDGE
static void wirehid_adb_status_callback(const wirehid_adb_bridge_status_t *status, void *user_data)
{
    (void) user_data;
    if (!status || xSemaphoreTake(s_state_mutex, pdMS_TO_TICKS(50)) != pdTRUE) {
        return;
    }

    s_display_status.adb_mode = true;
    s_display_status.adb_usb_host_ready = status->usb_host_ready;
    s_display_status.adb_phone_connected = status->phone_connected;
    s_display_status.adb_interface_ready = status->adb_interface_ready;
    s_display_status.adb_client_connected = status->tcp_client_connected;
    s_display_status.adb_tcp_port = status->tcp_port;
    s_display_status.adb_rx_kb = status->rx_kb;
    s_display_status.adb_tx_kb = status->tx_kb;
    snprintf(s_display_status.peer, sizeof(s_display_status.peer), "%s", status->peer[0] ? status->peer : "-");
    if (status->event[0]) {
        snprintf(s_display_status.last_event, sizeof(s_display_status.last_event), "%s", status->event);
    }

    xSemaphoreGive(s_state_mutex);
}
#endif

static void wirehid_request_adb_reboot(const char *source)
{
#if CONFIG_WIREHID_ENABLE_ADB_BRIDGE
    ESP_LOGW(TAG, "Rebooting into ADB Bridge mode (%s).", source ? source : "request");
    release_all_inputs();
    if (s_display_ready) {
        wirehid_display_show_message("ADB", "Rebooting...", "USB Host bridge", false);
    }
    s_adb_request_magic = WIREHID_ADB_MAGIC;
    vTaskDelay(pdMS_TO_TICKS(250));
    esp_restart();
#else
    ESP_LOGW(TAG, "ADB Bridge requested from %s, but this firmware image is HID-only.", source ? source : "request");
    if (s_display_ready) {
        wirehid_display_show_message("ADB", "Not enabled", "Flash HID+ADB bin", true);
        vTaskDelay(pdMS_TO_TICKS(1200));
    }
#endif
}

static void wirehid_request_runtime_reboot(const char *source)
{
    ESP_LOGW(TAG, "Rebooting into HID runtime mode (%s).", source ? source : "request");
    s_adb_request_magic = 0;
    s_maintenance_request_magic = 0;
    if (s_display_ready) {
        wirehid_display_show_message("HID", "Rebooting...", "Runtime mode", false);
    }
    vTaskDelay(pdMS_TO_TICKS(250));
    esp_restart();
}

static void wirehid_init_identity_from_mac(void)
{
    uint8_t mac[6] = {0};
    ESP_ERROR_CHECK(esp_read_mac(mac, ESP_MAC_WIFI_SOFTAP));
    snprintf(s_device_name, sizeof(s_device_name), "WireHID-%02X%02X", mac[4], mac[5]);
    snprintf(s_serial_number, sizeof(s_serial_number), "%02X%02X%02X%02X", mac[2], mac[3], mac[4], mac[5]);
}

static void wirehid_init_display_state(void)
{
    if (xSemaphoreTake(s_state_mutex, pdMS_TO_TICKS(20)) != pdTRUE) {
        return;
    }

    memset(&s_display_status, 0, sizeof(s_display_status));
    snprintf(s_display_status.device_name, sizeof(s_display_status.device_name), "%s", s_device_name);
    snprintf(s_display_status.wifi_ssid, sizeof(s_display_status.wifi_ssid), "%s", "-");
    snprintf(s_display_status.peer, sizeof(s_display_status.peer), "%s", "-");
    snprintf(s_display_status.last_event, sizeof(s_display_status.last_event), "%s", "boot");
    snprintf(
        s_display_status.usb_mode,
        sizeof(s_display_status.usb_mode),
        "%s",
        s_maintenance_mode ? "MSC+CDC" : (s_adb_mode ? "ADB-HOST" : "HID+CDC")
    );
    s_display_status.usb_cdc_ready = false;
    s_display_status.usb_msc_ready = s_maintenance_mode;
    s_display_status.usb_storage_exposed = false;
    s_display_status.sd_ready = false;
    s_display_status.maintenance_mode = s_maintenance_mode;
    s_display_status.adb_mode = s_adb_mode;
    s_display_status.tcp_port = s_config.tcp_port;
    s_display_status.adb_tcp_port = CONFIG_WIREHID_ADB_TCP_PORT;
    s_display_status.active_transport = WIREHID_DISPLAY_TRANSPORT_NONE;
    xSemaphoreGive(s_state_mutex);
}

static void wirehid_update_sd_state(bool ready)
{
    if (xSemaphoreTake(s_state_mutex, pdMS_TO_TICKS(20)) == pdTRUE) {
        s_display_status.sd_ready = ready;
        xSemaphoreGive(s_state_mutex);
    }
}

static void wirehid_update_usb_storage_state(bool exposed)
{
    if (xSemaphoreTake(s_state_mutex, pdMS_TO_TICKS(20)) == pdTRUE) {
        s_display_status.usb_storage_exposed = exposed;
        xSemaphoreGive(s_state_mutex);
    }
}

static void wirehid_usb_event_handler(tinyusb_event_t *event, void *arg)
{
    (void) arg;
    if (!event) {
        return;
    }

    if (xSemaphoreTake(s_state_mutex, pdMS_TO_TICKS(20)) != pdTRUE) {
        return;
    }

    switch (event->id) {
        case TINYUSB_EVENT_ATTACHED:
            s_display_status.usb_mounted = true;
            s_display_status.usb_suspended = false;
            break;
        case TINYUSB_EVENT_DETACHED:
            s_display_status.usb_mounted = false;
            s_display_status.usb_suspended = false;
            break;
#ifdef CONFIG_TINYUSB_SUSPEND_CALLBACK
        case TINYUSB_EVENT_SUSPENDED:
            s_display_status.usb_suspended = true;
            break;
#endif
#ifdef CONFIG_TINYUSB_RESUME_CALLBACK
        case TINYUSB_EVENT_RESUMED:
            s_display_status.usb_suspended = false;
            break;
#endif
        default:
            break;
    }

    xSemaphoreGive(s_state_mutex);
}

static esp_err_t wirehid_usb_init(wirehid_usb_mode_t mode)
{
    tinyusb_config_t tusb_cfg = TINYUSB_DEFAULT_CONFIG(wirehid_usb_event_handler);
    tusb_cfg.descriptor.device = (mode == WIREHID_USB_MODE_RUNTIME) ? &s_runtime_device_descriptor : &s_maintenance_device_descriptor;
    tusb_cfg.descriptor.string = (mode == WIREHID_USB_MODE_RUNTIME) ? s_runtime_string_descriptor : s_maintenance_string_descriptor;
    tusb_cfg.descriptor.string_count = (mode == WIREHID_USB_MODE_RUNTIME)
        ? (sizeof(s_runtime_string_descriptor) / sizeof(s_runtime_string_descriptor[0]))
        : (sizeof(s_maintenance_string_descriptor) / sizeof(s_maintenance_string_descriptor[0]));
    tusb_cfg.descriptor.full_speed_config = (mode == WIREHID_USB_MODE_RUNTIME)
        ? s_runtime_configuration_descriptor
        : s_maintenance_configuration_descriptor;
#if (TUD_OPT_HIGH_SPEED)
    tusb_cfg.descriptor.high_speed_config = (mode == WIREHID_USB_MODE_RUNTIME)
        ? s_runtime_configuration_descriptor
        : s_maintenance_configuration_descriptor;
#endif
    ESP_RETURN_ON_ERROR(tinyusb_driver_install(&tusb_cfg), TAG, "tinyusb install failed");

    tinyusb_config_cdcacm_t acm_cfg = {
        .cdc_port = TINYUSB_CDC_ACM_0,
        .callback_rx = NULL,
        .callback_rx_wanted_char = NULL,
        .callback_line_state_changed = NULL,
        .callback_line_coding_changed = NULL,
    };
    ESP_RETURN_ON_ERROR(tinyusb_cdcacm_init(&acm_cfg), TAG, "tinyusb cdc init failed");
    ESP_RETURN_ON_ERROR(tinyusb_console_init(TINYUSB_CDC_ACM_0), TAG, "tinyusb console init failed");
    s_usb_console_ready = true;

    if (xSemaphoreTake(s_state_mutex, pdMS_TO_TICKS(20)) == pdTRUE) {
        snprintf(s_display_status.usb_mode, sizeof(s_display_status.usb_mode), "%s", mode == WIREHID_USB_MODE_RUNTIME ? "HID+CDC" : "MSC+CDC");
        s_display_status.usb_cdc_ready = true;
        s_display_status.usb_msc_ready = mode == WIREHID_USB_MODE_MAINTENANCE;
        xSemaphoreGive(s_state_mutex);
    }

    return ESP_OK;
}

static void wirehid_tcp_close_client(void)
{
    int client_fd = s_tcp_client_fd;
    s_tcp_client_fd = -1;
    if (client_fd >= 0) {
        shutdown(client_fd, SHUT_RDWR);
        close(client_fd);
    }
}

static void wirehid_tcp_close_listener(void)
{
    int listen_fd = s_tcp_listener_fd;
    s_tcp_listener_fd = -1;
    if (listen_fd >= 0) {
        shutdown(listen_fd, SHUT_RDWR);
        close(listen_fd);
    }
}

static void wirehid_transport_activate(wirehid_display_transport_t transport, const char *peer)
{
    bool changed = false;

    if (xSemaphoreTake(s_state_mutex, pdMS_TO_TICKS(20)) == pdTRUE) {
        if (s_display_status.active_transport != transport) {
            s_display_status.active_transport = transport;
            changed = true;
        }

        if (transport == WIREHID_DISPLAY_TRANSPORT_TCP) {
            s_display_status.tcp_connected = true;
        } else if (transport == WIREHID_DISPLAY_TRANSPORT_BLE) {
            s_display_status.ble_connected = true;
        }

        s_display_status.session_stale = false;
        s_display_status.last_packet_age_ms = 0;
        snprintf(s_display_status.peer, sizeof(s_display_status.peer), "%s", (peer && peer[0]) ? peer : "-");
        xSemaphoreGive(s_state_mutex);
    }

    if (!changed) {
        return;
    }

    ESP_LOGI(
        TAG,
        "Transport activate: %s peer=%s wifi_running=%d wifi_paused_for_ble=%d",
        transport == WIREHID_DISPLAY_TRANSPORT_TCP ? "tcp" :
            transport == WIREHID_DISPLAY_TRANSPORT_BLE ? "ble" : "none",
        (peer && peer[0]) ? peer : "-",
        s_wifi_running,
        s_wifi_paused_for_ble
    );

    if (transport == WIREHID_DISPLAY_TRANSPORT_TCP) {
        if (s_ble_stack_ready) {
            wirehid_ble_link_set_advertising_enabled(false);
        }
        state_set_last_event("tcp active");
    } else if (transport == WIREHID_DISPLAY_TRANSPORT_BLE) {
        s_wifi_paused_for_ble = false;
        wirehid_wifi_stop();
        state_set_last_event("ble active");
    }
}

static void wirehid_transport_deactivate(wirehid_display_transport_t transport)
{
    bool was_active = false;

    if (xSemaphoreTake(s_state_mutex, pdMS_TO_TICKS(20)) == pdTRUE) {
        if (s_display_status.active_transport == transport) {
            was_active = true;
            s_display_status.active_transport = WIREHID_DISPLAY_TRANSPORT_NONE;
            s_display_status.session_stale = false;
            s_display_status.last_packet_age_ms = 0;
            snprintf(s_display_status.peer, sizeof(s_display_status.peer), "%s", "-");
        }

        if (transport == WIREHID_DISPLAY_TRANSPORT_TCP) {
            s_display_status.tcp_connected = false;
        } else if (transport == WIREHID_DISPLAY_TRANSPORT_BLE) {
            s_display_status.ble_connected = false;
            s_display_status.ble_notify_enabled = false;
        }
        xSemaphoreGive(s_state_mutex);
    }

    if (!was_active) {
        return;
    }

    ESP_LOGI(
        TAG,
        "Transport deactivate: %s wifi_running=%d wifi_paused_for_ble=%d",
        transport == WIREHID_DISPLAY_TRANSPORT_TCP ? "tcp" :
            transport == WIREHID_DISPLAY_TRANSPORT_BLE ? "ble" : "none",
        s_wifi_running,
        s_wifi_paused_for_ble
    );

    if (transport == WIREHID_DISPLAY_TRANSPORT_TCP) {
        if (s_ble_stack_ready && s_config.ble_enabled) {
            wirehid_ble_link_set_advertising_enabled(true);
        }
        s_tcp_line_length = 0;
    } else if (transport == WIREHID_DISPLAY_TRANSPORT_BLE) {
        s_ble_line_length = 0;
        s_wifi_paused_for_ble = false;
        if (s_config.wifi_enabled && !s_maintenance_mode) {
            wirehid_wifi_start();
        }
    }
}

static void wifi_event_handler(void *arg, esp_event_base_t event_base, int32_t event_id, void *event_data)
{
    (void) arg;
    if (event_base != WIFI_EVENT) {
        return;
    }

    if (event_id == WIFI_EVENT_AP_STACONNECTED) {
        wifi_event_ap_staconnected_t *event = (wifi_event_ap_staconnected_t *) event_data;
        ESP_LOGI(TAG, "station " MACSTR " joined, AID=%d", MAC2STR(event->mac), event->aid);
        if (xSemaphoreTake(s_state_mutex, pdMS_TO_TICKS(20)) == pdTRUE) {
            s_display_status.wifi_clients += 1;
            xSemaphoreGive(s_state_mutex);
        }
    } else if (event_id == WIFI_EVENT_AP_STADISCONNECTED) {
        wifi_event_ap_stadisconnected_t *event = (wifi_event_ap_stadisconnected_t *) event_data;
        ESP_LOGI(TAG, "station " MACSTR " left, AID=%d", MAC2STR(event->mac), event->aid);
        if (xSemaphoreTake(s_state_mutex, pdMS_TO_TICKS(20)) == pdTRUE) {
            if (s_display_status.wifi_clients > 0) {
                s_display_status.wifi_clients -= 1;
            }
            xSemaphoreGive(s_state_mutex);
        }
        if (s_tcp_client_fd < 0) {
            release_all_inputs();
        }
    }
}

static esp_err_t wirehid_wifi_start(void)
{
    if (!s_config.wifi_enabled) {
        return ESP_ERR_NOT_SUPPORTED;
    }
    if (s_wifi_running) {
        return ESP_OK;
    }

    if (!s_wifi_stack_ready) {
        esp_err_t err = esp_netif_init();
        if (err != ESP_OK && err != ESP_ERR_INVALID_STATE) {
            return err;
        }
        err = esp_event_loop_create_default();
        if (err != ESP_OK && err != ESP_ERR_INVALID_STATE) {
            return err;
        }
        esp_netif_create_default_wifi_ap();

        wifi_init_config_t wifi_init_cfg = WIFI_INIT_CONFIG_DEFAULT();
        ESP_RETURN_ON_ERROR(esp_wifi_init(&wifi_init_cfg), TAG, "wifi init failed");
        ESP_RETURN_ON_ERROR(esp_event_handler_instance_register(WIFI_EVENT, ESP_EVENT_ANY_ID, &wifi_event_handler, NULL, NULL), TAG, "wifi event register failed");
        s_wifi_stack_ready = true;
    }

    wifi_config_t wifi_config = {0};
    snprintf((char *) wifi_config.ap.ssid, sizeof(wifi_config.ap.ssid), "%s", s_config.wifi_ssid);
    snprintf((char *) wifi_config.ap.password, sizeof(wifi_config.ap.password), "%s", s_config.wifi_password);
    wifi_config.ap.ssid_len = strlen(s_config.wifi_ssid);
    wifi_config.ap.channel = s_config.wifi_channel;
    wifi_config.ap.max_connection = WIREHID_AP_MAX_STA;
    wifi_config.ap.ssid_hidden = 0;
    wifi_config.ap.authmode = strlen(s_config.wifi_password) >= 8 ? WIFI_AUTH_WPA2_PSK : WIFI_AUTH_OPEN;
    wifi_config.ap.pmf_cfg.required = false;

    ESP_RETURN_ON_ERROR(esp_wifi_set_mode(WIFI_MODE_AP), TAG, "wifi mode ap failed");
    ESP_RETURN_ON_ERROR(esp_wifi_set_config(WIFI_IF_AP, &wifi_config), TAG, "wifi set config failed");
    ESP_RETURN_ON_ERROR(esp_wifi_start(), TAG, "wifi start failed");
    s_wifi_running = true;

    if (xSemaphoreTake(s_state_mutex, pdMS_TO_TICKS(20)) == pdTRUE) {
        snprintf(s_display_status.wifi_ssid, sizeof(s_display_status.wifi_ssid), "%s", s_config.wifi_ssid);
        s_display_status.wifi_ready = true;
        s_display_status.wifi_hidden = false;
        s_display_status.tcp_port = s_config.tcp_port;
        xSemaphoreGive(s_state_mutex);
    }

    ESP_LOGI(TAG, "SoftAP ready: SSID=%s port=%u", s_config.wifi_ssid, (unsigned int) s_config.tcp_port);
    return ESP_OK;
}

static void wirehid_wifi_stop(void)
{
    if (!s_wifi_stack_ready || !s_wifi_running) {
        if (xSemaphoreTake(s_state_mutex, pdMS_TO_TICKS(20)) == pdTRUE) {
            s_display_status.wifi_ready = false;
            s_display_status.wifi_hidden = true;
            s_display_status.wifi_clients = 0;
            xSemaphoreGive(s_state_mutex);
        }
        return;
    }

    wirehid_tcp_close_client();
    wirehid_tcp_close_listener();
    esp_wifi_stop();
    s_wifi_running = false;

    if (xSemaphoreTake(s_state_mutex, pdMS_TO_TICKS(20)) == pdTRUE) {
        s_display_status.wifi_ready = false;
        s_display_status.wifi_hidden = true;
        s_display_status.wifi_clients = 0;
        xSemaphoreGive(s_state_mutex);
    }
}

static void handle_client_socket(int client_fd)
{
    char rx_buffer[1024];
    s_tcp_line_length = 0;

    while (true) {
        int received = recv(client_fd, rx_buffer, sizeof(rx_buffer), 0);
        if (received <= 0) {
            break;
        }
        feed_line_buffer(s_tcp_line_buffer, &s_tcp_line_length, (const uint8_t *) rx_buffer, (size_t) received, handle_tcp_line);
    }
}

static void wirehid_tcp_server_task(void *arg)
{
    (void) arg;

    while (true) {
        if (!s_config.wifi_enabled || !s_wifi_running) {
            vTaskDelay(pdMS_TO_TICKS(250));
            continue;
        }

        struct sockaddr_in listen_addr = {
            .sin_family = AF_INET,
            .sin_port = htons(s_config.tcp_port),
            .sin_addr.s_addr = htonl(INADDR_ANY),
        };

        int listen_fd = socket(AF_INET, SOCK_STREAM, IPPROTO_IP);
        if (listen_fd < 0) {
            ESP_LOGE(TAG, "socket() failed");
            vTaskDelay(pdMS_TO_TICKS(1000));
            continue;
        }
        s_tcp_listener_fd = listen_fd;

        int opt = 1;
        setsockopt(listen_fd, SOL_SOCKET, SO_REUSEADDR, &opt, sizeof(opt));

        if (bind(listen_fd, (struct sockaddr *) &listen_addr, sizeof(listen_addr)) != 0) {
            ESP_LOGE(TAG, "bind() failed");
            wirehid_tcp_close_listener();
            vTaskDelay(pdMS_TO_TICKS(1000));
            continue;
        }

        if (listen(listen_fd, 1) != 0) {
            ESP_LOGE(TAG, "listen() failed");
            wirehid_tcp_close_listener();
            vTaskDelay(pdMS_TO_TICKS(1000));
            continue;
        }

        ESP_LOGI(TAG, "TCP server listening on :%u", (unsigned int) s_config.tcp_port);

        while (s_wifi_running) {
            struct sockaddr_in client_addr = {0};
            socklen_t client_len = sizeof(client_addr);
            int client_fd = accept(listen_fd, (struct sockaddr *) &client_addr, &client_len);
            if (client_fd < 0) {
                break;
            }

            if (wirehid_ble_link_is_connected()) {
                ESP_LOGW(TAG, "Rejecting TCP client because BLE transport is active.");
                close(client_fd);
                continue;
            }

            setsockopt(client_fd, IPPROTO_TCP, TCP_NODELAY, &opt, sizeof(opt));
            s_tcp_client_fd = client_fd;

            char client_ip[16] = {0};
            inet_ntoa_r(client_addr.sin_addr, client_ip, sizeof(client_ip));
            ESP_LOGI(TAG, "Host connected from %s:%u", client_ip, ntohs(client_addr.sin_port));
            wirehid_transport_activate(WIREHID_DISPLAY_TRANSPORT_TCP, client_ip);

            handle_client_socket(client_fd);

            close(client_fd);
            s_tcp_client_fd = -1;
            release_all_inputs();
            wirehid_transport_deactivate(WIREHID_DISPLAY_TRANSPORT_TCP);
            state_set_last_event("tcp disconnect");
            ESP_LOGI(TAG, "TCP host disconnected.");
        }

        wirehid_tcp_close_listener();
        vTaskDelay(pdMS_TO_TICKS(250));
    }
}

static void clipboard_worker_task(void *arg)
{
    (void) arg;

    wirehid_clipboard_job_t job = {0};
    while (true) {
        if (xQueueReceive(s_clipboard_queue, &job, portMAX_DELAY) != pdTRUE) {
            continue;
        }
        s_clipboard_busy = true;
        state_set_last_event("paste %u", (unsigned int) job.length);
        type_clipboard_text(job.text, job.length);
        s_clipboard_busy = false;
    }
}

static void safety_guard_task(void *arg)
{
    (void) arg;
    static bool prev_ble_connected = false;
    static bool prev_ble_notify = false;
    static bool prev_ble_adv = false;
    static bool prev_wifi_running = false;
    static bool prev_wifi_paused = false;
    static wirehid_display_transport_t prev_active_transport = WIREHID_DISPLAY_TRANSPORT_NONE;
    static int64_t ble_link_started_us = 0;
    static int64_t ble_notify_started_us = 0;

    while (true) {
        const int64_t now_us = esp_timer_get_time();
        bool should_release = false;
        bool should_pause_wifi_for_ble = false;
        bool should_resume_wifi_after_ble = false;
        bool should_disconnect_idle_ble = false;
        const char *ble_disconnect_reason = NULL;
        bool ble_connected = s_ble_stack_ready && wirehid_ble_link_is_connected();
        bool ble_notify = s_ble_stack_ready && wirehid_ble_link_notify_enabled();
        bool ble_adv = s_ble_stack_ready && wirehid_ble_link_is_advertising();
        wirehid_display_transport_t active_transport = WIREHID_DISPLAY_TRANSPORT_NONE;

        if (ble_connected && !prev_ble_connected) {
            ble_link_started_us = now_us;
            ble_notify_started_us = 0;
            state_set_last_event("ble link");
            ESP_LOGI(
                TAG,
                "BLE link detected, waiting up to %d ms for notify/session takeover.",
                WIREHID_BLE_NOTIFY_GRACE_MS
            );
        } else if (!ble_connected && prev_ble_connected) {
            ble_link_started_us = 0;
            ble_notify_started_us = 0;
        }

        if (ble_connected && ble_notify && !prev_ble_notify) {
            ble_notify_started_us = now_us;
            state_set_last_event("ble notify");
            ESP_LOGI(
                TAG,
                "BLE notify enabled, waiting up to %d ms for WireHID session traffic.",
                WIREHID_BLE_SESSION_GRACE_MS
            );
        } else if (!ble_notify) {
            ble_notify_started_us = 0;
        }

        if (xSemaphoreTake(s_state_mutex, pdMS_TO_TICKS(20)) == pdTRUE) {
            s_display_status.ble_connected = ble_connected;
            s_display_status.ble_notify_enabled = ble_notify;
            s_display_status.ble_advertising = ble_adv;
            active_transport = s_display_status.active_transport;

            if (s_last_packet_us > 0 && s_display_status.active_transport != WIREHID_DISPLAY_TRANSPORT_NONE) {
                s_display_status.last_packet_age_ms = (uint32_t) ((esp_timer_get_time() - s_last_packet_us) / 1000);
                if (s_display_status.last_packet_age_ms > WIREHID_HEARTBEAT_TIMEOUT_MS && !s_display_status.session_stale) {
                    s_display_status.session_stale = true;
                    should_release = true;
                }
            } else {
                s_display_status.last_packet_age_ms = 0;
                s_display_status.session_stale = false;
            }
            xSemaphoreGive(s_state_mutex);
        }

        if (
            ble_connected != prev_ble_connected ||
            ble_notify != prev_ble_notify ||
            ble_adv != prev_ble_adv ||
            active_transport != prev_active_transport ||
            s_wifi_running != prev_wifi_running ||
            s_wifi_paused_for_ble != prev_wifi_paused
        ) {
            ESP_LOGI(
                TAG,
                "Runtime state: ble_connected=%d notify=%d adv=%d active=%s wifi_running=%d wifi_paused=%d tcp_client=%d",
                ble_connected,
                ble_notify,
                ble_adv,
                active_transport == WIREHID_DISPLAY_TRANSPORT_TCP ? "tcp" :
                    active_transport == WIREHID_DISPLAY_TRANSPORT_BLE ? "ble" : "none",
                s_wifi_running,
                s_wifi_paused_for_ble,
                s_tcp_client_fd >= 0
            );
        }

        if (ble_connected && ble_notify && s_tcp_client_fd >= 0) {
            ESP_LOGW(TAG, "BLE session ready while TCP is active, terminating BLE to keep one owner.");
            wirehid_ble_link_disconnect();
        } else if (!ble_connected || !ble_notify) {
            wirehid_transport_deactivate(WIREHID_DISPLAY_TRANSPORT_BLE);
        }

        if (
            ble_connected &&
            !ble_notify &&
            active_transport != WIREHID_DISPLAY_TRANSPORT_TCP &&
            ble_link_started_us > 0 &&
            ((now_us - ble_link_started_us) / 1000) > WIREHID_BLE_NOTIFY_GRACE_MS
        ) {
            should_disconnect_idle_ble = true;
            ble_disconnect_reason = "notify timeout";
        } else if (
            ble_connected &&
            ble_notify &&
            active_transport != WIREHID_DISPLAY_TRANSPORT_BLE &&
            active_transport != WIREHID_DISPLAY_TRANSPORT_TCP &&
            ble_notify_started_us > 0 &&
            ((now_us - ble_notify_started_us) / 1000) > WIREHID_BLE_SESSION_GRACE_MS
        ) {
            should_disconnect_idle_ble = true;
            ble_disconnect_reason = "session timeout";
        }

        if (active_transport == WIREHID_DISPLAY_TRANSPORT_BLE && s_config.wifi_enabled && s_wifi_running) {
            should_pause_wifi_for_ble = true;
        }
        if (active_transport != WIREHID_DISPLAY_TRANSPORT_BLE && s_wifi_paused_for_ble && s_config.wifi_enabled && !s_maintenance_mode) {
            should_resume_wifi_after_ble = true;
        }

        if (should_disconnect_idle_ble) {
            ESP_LOGW(TAG, "Disconnecting idle BLE link (%s).", ble_disconnect_reason ? ble_disconnect_reason : "guard");
            wirehid_ble_link_disconnect();
            state_set_last_event("ble %s", ble_disconnect_reason ? ble_disconnect_reason : "guard");
        }

        if (should_pause_wifi_for_ble) {
            s_wifi_paused_for_ble = true;
            ESP_LOGI(TAG, "Pausing Wi-Fi while BLE session is active.");
            wirehid_wifi_stop();
        } else if (should_resume_wifi_after_ble) {
            s_wifi_paused_for_ble = false;
            ESP_LOGI(TAG, "Resuming Wi-Fi after BLE session closed.");
            wirehid_wifi_start();
        }

        if (should_release) {
            ESP_LOGW(TAG, "Heartbeat timeout, releasing all input.");
            release_all_inputs();
            state_set_last_event("timeout");
        }

        prev_ble_adv = ble_adv;
        prev_ble_connected = ble_connected;
        prev_ble_notify = ble_notify;
        prev_active_transport = active_transport;
        prev_wifi_running = s_wifi_running;
        prev_wifi_paused = s_wifi_paused_for_ble;

        vTaskDelay(pdMS_TO_TICKS(WIREHID_GUARD_POLL_MS));
    }
}

static void display_task(void *arg)
{
    (void) arg;

    wirehid_display_status_t snapshot = {0};
    while (true) {
        copy_display_snapshot(&snapshot);
        state_update_led_from_snapshot(&snapshot);
        wirehid_display_render(&snapshot);
        vTaskDelay(pdMS_TO_TICKS(WIREHID_DISPLAY_REFRESH_MS));
    }
}

static void maintenance_button_task(void *arg)
{
    (void) arg;

    const gpio_config_t config = {
        .pin_bit_mask = 1ULL << WIREHID_BOOT_BUTTON_GPIO,
        .mode = GPIO_MODE_INPUT,
        .pull_up_en = GPIO_PULLUP_ENABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type = GPIO_INTR_DISABLE,
    };
    gpio_config(&config);

    int held_ms = 0;
    int press_ms = 0;
    int click_window_ms = 0;
    int click_count = 0;
    bool notice_shown = false;
    bool was_pressed = false;

    while (true) {
        bool pressed = gpio_get_level(WIREHID_BOOT_BUTTON_GPIO) == 0;
        if (pressed) {
            held_ms += WIREHID_MAINTENANCE_POLL_MS;
            press_ms += WIREHID_MAINTENANCE_POLL_MS;
            if (!notice_shown && held_ms >= 800) {
                notice_shown = true;
                state_set_last_event("hold boot");
            }
            if (held_ms >= WIREHID_MAINTENANCE_HOLD_MS) {
                ESP_LOGW(TAG, "BOOT held for %d ms, rebooting into maintenance mode.", held_ms);
                state_set_last_event("msc reboot");
                if (s_display_ready) {
                    wirehid_display_show_message("MAINT", "Rebooting...", "MSC + CDC mode", false);
                }
                s_maintenance_request_magic = WIREHID_MAINTENANCE_MAGIC;
                vTaskDelay(pdMS_TO_TICKS(250));
                esp_restart();
            }
        } else {
            if (was_pressed && press_ms > 0 && press_ms <= WIREHID_ADB_CLICK_MAX_HOLD_MS) {
                if (click_window_ms <= 0) {
                    click_count = 0;
                }
                click_count++;
                click_window_ms = WIREHID_ADB_CLICK_WINDOW_MS;
                ESP_LOGI(TAG, "BOOT short click %d/3 for %s mode.", click_count, s_adb_mode ? "HID runtime" : "ADB Bridge");
                if (click_count >= 3) {
                    click_count = 0;
                    click_window_ms = 0;
                    if (s_adb_mode) {
                        state_set_last_event("hid clicks");
                        wirehid_request_runtime_reboot("triple BOOT click");
                    } else {
                        state_set_last_event("adb clicks");
                        wirehid_request_adb_reboot("triple BOOT click");
                    }
                }
            }
            held_ms = 0;
            press_ms = 0;
            notice_shown = false;
        }

        if (!pressed && click_window_ms > 0) {
            click_window_ms -= WIREHID_MAINTENANCE_POLL_MS;
            if (click_window_ms <= 0) {
                click_count = 0;
            }
        }

        was_pressed = pressed;
        vTaskDelay(pdMS_TO_TICKS(WIREHID_MAINTENANCE_POLL_MS));
    }
}

static void wirehid_runtime_storage_prepare(void)
{
    esp_err_t err = wirehid_storage_mount_runtime_sd();
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "Runtime SD mount failed: %s", esp_err_to_name(err));
        wirehid_update_sd_state(false);
        return;
    }

    wirehid_update_sd_state(true);
    wirehid_storage_install_log_sink();
    wirehid_storage_prepare_runtime_files(&s_config);

    bool applied = false;
    char message[128] = {0};
    err = wirehid_storage_try_apply_config_file(&s_config, &applied, message, sizeof(message));
    if (err == ESP_OK && applied) {
        snprintf(s_device_name, sizeof(s_device_name), "%s", s_config.device_name);
        state_set_last_event("cfg applied");
        ESP_LOGI(TAG, "Config imported from SD: %s", message);
    } else if (err != ESP_ERR_NOT_FOUND) {
        ESP_LOGW(TAG, "Config import skipped: %s", message);
        if (s_display_ready) {
            wirehid_display_show_message("CONFIG", "Config error", message, true);
            vTaskDelay(pdMS_TO_TICKS(1800));
        }
    }
}

static const char *wirehid_reset_reason_text(esp_reset_reason_t reason)
{
    switch (reason) {
        case ESP_RST_UNKNOWN: return "unknown";
        case ESP_RST_POWERON: return "poweron";
        case ESP_RST_EXT: return "external";
        case ESP_RST_SW: return "software";
        case ESP_RST_PANIC: return "panic";
        case ESP_RST_INT_WDT: return "int_wdt";
        case ESP_RST_TASK_WDT: return "task_wdt";
        case ESP_RST_WDT: return "other_wdt";
        case ESP_RST_DEEPSLEEP: return "deepsleep";
        case ESP_RST_BROWNOUT: return "brownout";
        case ESP_RST_SDIO: return "sdio";
        case ESP_RST_USB: return "usb";
        case ESP_RST_JTAG: return "jtag";
        case ESP_RST_EFUSE: return "efuse";
        case ESP_RST_PWR_GLITCH: return "pwr_glitch";
        case ESP_RST_CPU_LOCKUP: return "cpu_lockup";
        default: return "other";
    }
}

void app_main(void)
{
    esp_err_t ret = nvs_flash_init();
    if (ret == ESP_ERR_NVS_NO_FREE_PAGES || ret == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        ESP_ERROR_CHECK(nvs_flash_erase());
        ret = nvs_flash_init();
    }
    ESP_ERROR_CHECK(ret);

    s_hid_mutex = xSemaphoreCreateMutex();
    s_state_mutex = xSemaphoreCreateMutex();
    s_mouse_motion_mutex = xSemaphoreCreateMutex();
    s_clipboard_queue = xQueueCreate(1, sizeof(wirehid_clipboard_job_t));
    configASSERT(s_hid_mutex != NULL);
    configASSERT(s_state_mutex != NULL);
    configASSERT(s_mouse_motion_mutex != NULL);
    configASSERT(s_clipboard_queue != NULL);

    esp_log_level_set("NimBLE", ESP_LOG_WARN);
    esp_log_level_set("BLE_INIT", ESP_LOG_WARN);
    esp_log_level_set("tusb_desc", ESP_LOG_WARN);

    wirehid_init_identity_from_mac();
    s_maintenance_mode = wirehid_consume_maintenance_request() || wirehid_boot_button_pressed();
    bool requested_adb_mode = wirehid_consume_adb_request();
    s_adb_mode = requested_adb_mode && !s_maintenance_mode;

    wirehid_config_set_defaults(&s_config);
    ESP_ERROR_CHECK(wirehid_config_load(&s_config));
    wirehid_config_finalize_defaults(&s_config, s_device_name);
    snprintf(s_device_name, sizeof(s_device_name), "%s", s_config.device_name);

    wirehid_led_init();
    wirehid_led_boot_animation();
    s_display_ready = wirehid_display_init() == ESP_OK;
    if (s_display_ready) {
        wirehid_display_boot_animation("WIREHID", s_maintenance_mode ? "Maintenance" : (s_adb_mode ? "ADB Bridge" : "Runtime"));
    }

    wirehid_init_display_state();

    if (s_maintenance_mode) {
        wirehid_update_sd_state(false);
        ESP_ERROR_CHECK(wirehid_storage_init_maintenance_usb(&s_config));
        wirehid_update_sd_state(true);
        ESP_ERROR_CHECK(wirehid_usb_init(WIREHID_USB_MODE_MAINTENANCE));
        ESP_ERROR_CHECK(wirehid_storage_set_usb_exposed(true));
        wirehid_update_usb_storage_state(true);
        if (s_display_ready) {
            wirehid_display_show_message("MAINT", "MSC + CDC ready", "Copy config/logs", false);
            xTaskCreate(display_task, "wirehid_display", 4096, NULL, 3, NULL);
        }
        state_set_last_event("msc exposed");
        return;
    }

    wirehid_runtime_storage_prepare();
    ESP_LOGW(TAG, "Boot reset reason: %s", wirehid_reset_reason_text(esp_reset_reason()));
    wirehid_init_display_state();
    wirehid_update_sd_state(wirehid_storage_is_ready());

    if (s_adb_mode) {
#if CONFIG_WIREHID_ENABLE_ADB_BRIDGE
        if (!s_config.wifi_enabled) {
            ESP_LOGW(TAG, "ADB Bridge requires Wi-Fi; enabling SoftAP for this boot.");
            s_config.wifi_enabled = true;
        }
        if (s_config.wifi_enabled) {
            vTaskDelay(pdMS_TO_TICKS(150));
            ESP_ERROR_CHECK(wirehid_wifi_start());
        }
        if (s_display_ready) {
            xTaskCreate(display_task, "wirehid_display", 4096, NULL, 3, NULL);
        }
        ESP_ERROR_CHECK(wirehid_adb_bridge_start(CONFIG_WIREHID_ADB_TCP_PORT, wirehid_adb_status_callback, NULL));
        xTaskCreate(maintenance_button_task, "wirehid_maint", 3072, NULL, 3, NULL);
        state_set_last_event("adb bridge");
        return;
#else
        ESP_LOGW(TAG, "ADB magic was set, but this firmware image is HID-only. Continuing HID runtime.");
        s_adb_mode = false;
        wirehid_init_display_state();
#endif
    }

    ESP_ERROR_CHECK(wirehid_usb_init(WIREHID_USB_MODE_RUNTIME));
    wirehid_update_usb_storage_state(false);

    if (s_config.ble_enabled) {
        ESP_ERROR_CHECK(wirehid_ble_link_init(s_config.ble_name, ble_link_rx_callback, NULL));
        s_ble_stack_ready = true;
    }
    if (s_config.wifi_enabled) {
        vTaskDelay(pdMS_TO_TICKS(150));
        ESP_ERROR_CHECK(wirehid_wifi_start());
    }

    if (s_display_ready) {
        xTaskCreate(display_task, "wirehid_display", 4096, NULL, 3, NULL);
    }

    xTaskCreate(wirehid_tcp_server_task, "wirehid_tcp", 6144, NULL, 5, NULL);
    xTaskCreate(mouse_motion_task, "wirehid_mouse", 4096, NULL, 6, &s_mouse_motion_task_handle);
    xTaskCreate(clipboard_worker_task, "wirehid_clip", 4096, NULL, 4, NULL);
    xTaskCreate(safety_guard_task, "wirehid_guard", 4096, NULL, 4, NULL);
    xTaskCreate(maintenance_button_task, "wirehid_maint", 3072, NULL, 3, NULL);
    state_set_last_event("ready");
}
