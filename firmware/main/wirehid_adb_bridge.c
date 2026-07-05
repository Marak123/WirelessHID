#include "wirehid_adb_bridge.h"

#include "sdkconfig.h"

#include <errno.h>
#include <string.h>

#include "esp_check.h"
#include "esp_intr_alloc.h"
#include "esp_log.h"
#include "esp_bit_defs.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "lwip/inet.h"
#include "lwip/netdb.h"
#include "lwip/sockets.h"

#if CONFIG_WIREHID_ENABLE_ADB_BRIDGE
#include "usb/usb_helpers.h"
#include "usb/usb_host.h"
#endif

static const char *TAG = "wirehid_adb";

#if !CONFIG_WIREHID_ENABLE_ADB_BRIDGE

esp_err_t wirehid_adb_bridge_start(
    uint16_t tcp_port,
    wirehid_adb_bridge_status_cb_t status_cb,
    void *user_data
)
{
    (void) tcp_port;
    (void) status_cb;
    (void) user_data;
    ESP_LOGW(TAG, "ADB bridge was requested, but this firmware was built without CONFIG_WIREHID_ENABLE_ADB_BRIDGE.");
    return ESP_ERR_NOT_SUPPORTED;
}

#else

#define WIREHID_ADB_CLASS 0xFF
#define WIREHID_ADB_SUBCLASS 0x42
#define WIREHID_ADB_PROTOCOL 0x01
#define WIREHID_ADB_TCP_BACKLOG 1
#define WIREHID_ADB_TRANSFER_SIZE 4096
#define WIREHID_ADB_CLIENT_EVENTS 8

/*
 * adbd on the phone expects USB traffic framed as ADB messages: every
 * 24-byte amessage header must arrive as its own bulk transfer, followed by
 * exactly data_length payload bytes. TCP is a byte stream with arbitrary
 * segmentation, so the bridge has to re-frame both directions instead of
 * forwarding raw recv() chunks.
 */
#define WIREHID_ADB_HEADER_SIZE 24
#define WIREHID_ADB_MAX_PAYLOAD (1024u * 1024u)
#define WIREHID_ADB_WAIT_SLICE_MS 100
#define WIREHID_ADB_OUT_TIMEOUT_MS 8000
#define WIREHID_ADB_IN_PAYLOAD_TIMEOUT_MS 10000

typedef enum {
    WIREHID_ADB_ACTION_NONE = 0,
    WIREHID_ADB_ACTION_OPEN = 1 << 0,
    WIREHID_ADB_ACTION_CLOSE = 1 << 1,
} wirehid_adb_action_t;

typedef struct {
    usb_device_handle_t dev_hdl;
    uint8_t interface_num;
    uint8_t alt_setting;
    uint8_t ep_in;
    uint8_t ep_out;
    uint16_t ep_in_mps;
    uint16_t ep_out_mps;
    bool claimed;
} wirehid_adb_usb_if_t;

typedef struct {
    SemaphoreHandle_t lock;
    wirehid_adb_bridge_status_cb_t status_cb;
    void *status_user_data;
    wirehid_adb_bridge_status_t status;

    usb_host_client_handle_t client_hdl;
    uint8_t pending_dev_addr;
    uint32_t actions;
    wirehid_adb_usb_if_t usb;

    int listen_fd;
    int client_fd;
    TaskHandle_t host_lib_task;
    TaskHandle_t client_task;
    TaskHandle_t tcp_task;
    bool shutting_down;
    uint32_t rx_bytes;
    uint32_t tx_bytes;
} wirehid_adb_state_t;

static wirehid_adb_state_t s_adb = {
    .listen_fd = -1,
    .client_fd = -1,
};

static void adb_set_event_locked(const char *event)
{
    if (!event) {
        return;
    }
    snprintf(s_adb.status.event, sizeof(s_adb.status.event), "%s", event);
}

static void adb_publish_status_locked(void)
{
    if (s_adb.status_cb) {
        wirehid_adb_bridge_status_t snapshot = s_adb.status;
        s_adb.status_cb(&snapshot, s_adb.status_user_data);
    }
}

static void adb_status_update(const char *event)
{
    if (!s_adb.lock) {
        return;
    }
    if (xSemaphoreTake(s_adb.lock, pdMS_TO_TICKS(100)) == pdTRUE) {
        adb_set_event_locked(event);
        adb_publish_status_locked();
        xSemaphoreGive(s_adb.lock);
    }
}

static void adb_close_fd(int *fd)
{
    if (!fd || *fd < 0) {
        return;
    }
    int value = *fd;
    *fd = -1;
    shutdown(value, SHUT_RDWR);
    close(value);
}

static void adb_close_active_tcp_client(void)
{
    if (xSemaphoreTake(s_adb.lock, pdMS_TO_TICKS(250)) == pdTRUE) {
        adb_close_fd(&s_adb.client_fd);
        s_adb.status.tcp_client_connected = false;
        s_adb.status.peer[0] = '\0';
        adb_publish_status_locked();
        xSemaphoreGive(s_adb.lock);
    }
}

static bool adb_usb_snapshot(wirehid_adb_usb_if_t *out)
{
    bool ready = false;
    if (xSemaphoreTake(s_adb.lock, pdMS_TO_TICKS(250)) == pdTRUE) {
        ready = s_adb.status.adb_interface_ready && s_adb.usb.dev_hdl != NULL;
        if (ready && out) {
            *out = s_adb.usb;
        }
        xSemaphoreGive(s_adb.lock);
    }
    return ready;
}

static bool adb_tcp_client_is_active(int client_fd)
{
    bool active = false;
    if (xSemaphoreTake(s_adb.lock, pdMS_TO_TICKS(50)) == pdTRUE) {
        active = !s_adb.shutting_down && s_adb.client_fd == client_fd;
        xSemaphoreGive(s_adb.lock);
    }
    return active;
}

static void adb_add_rx_bytes(uint32_t bytes)
{
    if (bytes == 0) {
        return;
    }
    if (xSemaphoreTake(s_adb.lock, pdMS_TO_TICKS(50)) == pdTRUE) {
        s_adb.rx_bytes += bytes;
        s_adb.status.rx_kb = s_adb.rx_bytes / 1024;
        xSemaphoreGive(s_adb.lock);
    }
}

static void adb_add_tx_bytes(uint32_t bytes)
{
    if (bytes == 0) {
        return;
    }
    if (xSemaphoreTake(s_adb.lock, pdMS_TO_TICKS(50)) == pdTRUE) {
        s_adb.tx_bytes += bytes;
        s_adb.status.tx_kb = s_adb.tx_bytes / 1024;
        xSemaphoreGive(s_adb.lock);
    }
}

static bool adb_find_interface(
    const usb_config_desc_t *config_desc,
    uint8_t *interface_num,
    uint8_t *alt_setting,
    uint8_t *ep_in,
    uint8_t *ep_out,
    uint16_t *ep_in_mps,
    uint16_t *ep_out_mps
)
{
    if (!config_desc) {
        return false;
    }

    const uint8_t *base = (const uint8_t *) config_desc;
    const int total = config_desc->wTotalLength;
    int offset = 0;
    bool candidate = false;
    uint8_t current_interface = 0;
    uint8_t current_alt = 0;
    uint8_t candidate_ep_in = 0;
    uint8_t candidate_ep_out = 0;
    uint16_t candidate_in_mps = 64;
    uint16_t candidate_out_mps = 64;

    while (offset + (int) sizeof(usb_standard_desc_t) <= total) {
        const usb_standard_desc_t *desc = (const usb_standard_desc_t *) (base + offset);
        if (desc->bLength == 0 || offset + desc->bLength > total) {
            break;
        }

        if (desc->bDescriptorType == USB_B_DESCRIPTOR_TYPE_INTERFACE && desc->bLength >= sizeof(usb_intf_desc_t)) {
            const usb_intf_desc_t *intf = (const usb_intf_desc_t *) desc;
            candidate =
                intf->bInterfaceClass == WIREHID_ADB_CLASS &&
                intf->bInterfaceSubClass == WIREHID_ADB_SUBCLASS &&
                intf->bInterfaceProtocol == WIREHID_ADB_PROTOCOL;
            current_interface = intf->bInterfaceNumber;
            current_alt = intf->bAlternateSetting;
            candidate_ep_in = 0;
            candidate_ep_out = 0;
            candidate_in_mps = 64;
            candidate_out_mps = 64;
        } else if (candidate && desc->bDescriptorType == USB_B_DESCRIPTOR_TYPE_ENDPOINT && desc->bLength >= sizeof(usb_ep_desc_t)) {
            const usb_ep_desc_t *ep = (const usb_ep_desc_t *) desc;
            if ((ep->bmAttributes & USB_BM_ATTRIBUTES_XFERTYPE_MASK) == USB_BM_ATTRIBUTES_XFER_BULK) {
                if (ep->bEndpointAddress & USB_B_ENDPOINT_ADDRESS_EP_DIR_MASK) {
                    candidate_ep_in = ep->bEndpointAddress;
                    candidate_in_mps = USB_EP_DESC_GET_MPS(ep);
                } else {
                    candidate_ep_out = ep->bEndpointAddress;
                    candidate_out_mps = USB_EP_DESC_GET_MPS(ep);
                }
            }
            if (candidate_ep_in != 0 && candidate_ep_out != 0) {
                *interface_num = current_interface;
                *alt_setting = current_alt;
                *ep_in = candidate_ep_in;
                *ep_out = candidate_ep_out;
                *ep_in_mps = candidate_in_mps ? candidate_in_mps : 64;
                *ep_out_mps = candidate_out_mps ? candidate_out_mps : 64;
                return true;
            }
        }

        offset += desc->bLength;
    }

    return false;
}

/*
 * Returns false when the device cannot be closed yet (pump transfers still
 * pending on its endpoints); the caller should retry after the next
 * usb_host_client_handle_events() pass delivers the aborted completions.
 */
static bool adb_close_usb_device_locked(void)
{
    /* Stop handing out the interface first so the pump tasks abort their transfers. */
    s_adb.status.phone_connected = false;
    s_adb.status.adb_interface_ready = false;

    if (s_adb.usb.dev_hdl) {
        if (s_adb.usb.claimed) {
            esp_err_t release_err = usb_host_interface_release(
                s_adb.client_hdl,
                s_adb.usb.dev_hdl,
                s_adb.usb.interface_num
            );
            if (release_err != ESP_OK) {
                ESP_LOGW(TAG, "ADB interface release pending: %s", esp_err_to_name(release_err));
                return false;
            }
            s_adb.usb.claimed = false;
        }

        esp_err_t close_err = usb_host_device_close(s_adb.client_hdl, s_adb.usb.dev_hdl);
        if (close_err != ESP_OK) {
            ESP_LOGW(TAG, "USB device close pending: %s", esp_err_to_name(close_err));
            return false;
        }
    }

    memset(&s_adb.usb, 0, sizeof(s_adb.usb));
    adb_set_event_locked("phone gone");
    return true;
}

static void adb_open_device(uint8_t dev_addr)
{
    usb_device_handle_t dev_hdl = NULL;
    const usb_device_desc_t *dev_desc = NULL;
    const usb_config_desc_t *config_desc = NULL;
    uint8_t interface_num = 0;
    uint8_t alt_setting = 0;
    uint8_t ep_in = 0;
    uint8_t ep_out = 0;
    uint16_t ep_in_mps = 64;
    uint16_t ep_out_mps = 64;

    ESP_LOGI(TAG, "Opening USB device address %u for ADB probe.", (unsigned int) dev_addr);
    esp_err_t err = usb_host_device_open(s_adb.client_hdl, dev_addr, &dev_hdl);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "USB device open failed: %s", esp_err_to_name(err));
        adb_status_update("open fail");
        return;
    }

    err = usb_host_get_device_descriptor(dev_hdl, &dev_desc);
    if (err == ESP_OK && dev_desc) {
        ESP_LOGI(
            TAG,
            "USB device VID=%04x PID=%04x class=%02x configs=%u",
            dev_desc->idVendor,
            dev_desc->idProduct,
            dev_desc->bDeviceClass,
            dev_desc->bNumConfigurations
        );
    }

    err = usb_host_get_active_config_descriptor(dev_hdl, &config_desc);
    if (err != ESP_OK || !config_desc) {
        ESP_LOGW(TAG, "USB config descriptor unavailable: %s", esp_err_to_name(err));
        usb_host_device_close(s_adb.client_hdl, dev_hdl);
        adb_status_update("no config");
        return;
    }

    if (!adb_find_interface(config_desc, &interface_num, &alt_setting, &ep_in, &ep_out, &ep_in_mps, &ep_out_mps)) {
        ESP_LOGW(TAG, "No Android ADB interface found. Enable USB debugging and approve the RSA prompt on Android.");
        usb_print_config_descriptor(config_desc, NULL);
        usb_host_device_close(s_adb.client_hdl, dev_hdl);
        if (xSemaphoreTake(s_adb.lock, pdMS_TO_TICKS(250)) == pdTRUE) {
            s_adb.status.phone_connected = true;
            s_adb.status.adb_interface_ready = false;
            adb_set_event_locked("no adb iface");
            adb_publish_status_locked();
            xSemaphoreGive(s_adb.lock);
        }
        return;
    }

    err = usb_host_interface_claim(s_adb.client_hdl, dev_hdl, interface_num, alt_setting);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "ADB interface claim failed: %s", esp_err_to_name(err));
        usb_host_device_close(s_adb.client_hdl, dev_hdl);
        adb_status_update("claim fail");
        return;
    }

    if (xSemaphoreTake(s_adb.lock, pdMS_TO_TICKS(250)) == pdTRUE) {
        if (s_adb.usb.dev_hdl && !adb_close_usb_device_locked()) {
            /* Previous device still winding down; retry this attach shortly. */
            s_adb.pending_dev_addr = dev_addr;
            s_adb.actions |= WIREHID_ADB_ACTION_OPEN;
            xSemaphoreGive(s_adb.lock);
            usb_host_interface_release(s_adb.client_hdl, dev_hdl, interface_num);
            usb_host_device_close(s_adb.client_hdl, dev_hdl);
            return;
        }
        s_adb.usb.dev_hdl = dev_hdl;
        s_adb.usb.interface_num = interface_num;
        s_adb.usb.alt_setting = alt_setting;
        s_adb.usb.ep_in = ep_in;
        s_adb.usb.ep_out = ep_out;
        s_adb.usb.ep_in_mps = ep_in_mps;
        s_adb.usb.ep_out_mps = ep_out_mps;
        s_adb.usb.claimed = true;
        s_adb.status.phone_connected = true;
        s_adb.status.adb_interface_ready = true;
        adb_set_event_locked("adb ready");
        adb_publish_status_locked();
        xSemaphoreGive(s_adb.lock);
    }

    ESP_LOGI(
        TAG,
        "ADB interface ready: intf=%u alt=%u ep_in=0x%02x mps=%u ep_out=0x%02x mps=%u",
        interface_num,
        alt_setting,
        ep_in,
        ep_in_mps,
        ep_out,
        ep_out_mps
    );
}

static void adb_client_event_cb(const usb_host_client_event_msg_t *event_msg, void *arg)
{
    (void) arg;
    if (!event_msg) {
        return;
    }

    if (xSemaphoreTake(s_adb.lock, pdMS_TO_TICKS(50)) != pdTRUE) {
        return;
    }

    switch (event_msg->event) {
        case USB_HOST_CLIENT_EVENT_NEW_DEV:
            s_adb.pending_dev_addr = event_msg->new_dev.address;
            s_adb.actions |= WIREHID_ADB_ACTION_OPEN;
            adb_set_event_locked("usb attach");
            break;
        case USB_HOST_CLIENT_EVENT_DEV_GONE:
            s_adb.actions |= WIREHID_ADB_ACTION_CLOSE;
            adb_set_event_locked("usb detach");
            break;
        default:
            ESP_LOGI(TAG, "USB client event: %d", (int) event_msg->event);
            break;
    }

    adb_publish_status_locked();
    xSemaphoreGive(s_adb.lock);
}

static void adb_usb_client_task(void *arg)
{
    (void) arg;

    usb_host_client_config_t client_config = {
        .is_synchronous = false,
        .max_num_event_msg = WIREHID_ADB_CLIENT_EVENTS,
        .async = {
            .client_event_callback = adb_client_event_cb,
            .callback_arg = NULL,
        },
    };

    esp_err_t err = usb_host_client_register(&client_config, &s_adb.client_hdl);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "USB host client register failed: %s", esp_err_to_name(err));
        adb_status_update("client fail");
        vTaskDelete(NULL);
        return;
    }

    ESP_LOGI(TAG, "ADB USB host client registered.");
    adb_status_update("wait phone");

    while (!s_adb.shutting_down) {
        err = usb_host_client_handle_events(s_adb.client_hdl, pdMS_TO_TICKS(50));
        if (err != ESP_OK && err != ESP_ERR_TIMEOUT) {
            ESP_LOGW(TAG, "USB host client event loop: %s", esp_err_to_name(err));
        }

        uint32_t actions = 0;
        uint8_t dev_addr = 0;
        if (xSemaphoreTake(s_adb.lock, pdMS_TO_TICKS(50)) == pdTRUE) {
            actions = s_adb.actions;
            dev_addr = s_adb.pending_dev_addr;
            s_adb.actions = 0;
            xSemaphoreGive(s_adb.lock);
        }

        if (actions & WIREHID_ADB_ACTION_CLOSE) {
            adb_close_active_tcp_client();
            if (xSemaphoreTake(s_adb.lock, pdMS_TO_TICKS(250)) == pdTRUE) {
                if (!adb_close_usb_device_locked()) {
                    /* Pump transfers still pending; retry after the next event pass. */
                    s_adb.actions |= WIREHID_ADB_ACTION_CLOSE;
                }
                adb_publish_status_locked();
                xSemaphoreGive(s_adb.lock);
            }
        }
        if ((actions & WIREHID_ADB_ACTION_OPEN) && dev_addr != 0) {
            adb_open_device(dev_addr);
        }
    }

    for (int attempt = 0; attempt < 20; ++attempt) {
        bool closed = false;
        if (xSemaphoreTake(s_adb.lock, pdMS_TO_TICKS(250)) == pdTRUE) {
            closed = adb_close_usb_device_locked();
            xSemaphoreGive(s_adb.lock);
        }
        if (closed) {
            break;
        }
        usb_host_client_handle_events(s_adb.client_hdl, pdMS_TO_TICKS(50));
    }
    usb_host_client_deregister(s_adb.client_hdl);
    s_adb.client_hdl = NULL;
    vTaskDelete(NULL);
}

static void adb_host_lib_task(void *arg)
{
    TaskHandle_t notify_task = (TaskHandle_t) arg;
    usb_host_config_t host_config = {
        .skip_phy_setup = false,
        .root_port_unpowered = false,
        .intr_flags = ESP_INTR_FLAG_LOWMED,
        .peripheral_map = BIT0,
    };

    ESP_LOGI(TAG, "Installing USB Host Library for ADB Bridge.");
    esp_err_t err = usb_host_install(&host_config);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "USB Host install failed: %s", esp_err_to_name(err));
        adb_status_update("usbh fail");
        xTaskNotifyGive(notify_task);
        vTaskDelete(NULL);
        return;
    }

    if (xSemaphoreTake(s_adb.lock, pdMS_TO_TICKS(250)) == pdTRUE) {
        s_adb.status.usb_host_ready = true;
        adb_set_event_locked("usbh ready");
        adb_publish_status_locked();
        xSemaphoreGive(s_adb.lock);
    }

    xTaskNotifyGive(notify_task);

    while (!s_adb.shutting_down) {
        uint32_t event_flags = 0;
        err = usb_host_lib_handle_events(pdMS_TO_TICKS(250), &event_flags);
        if (err != ESP_OK && err != ESP_ERR_TIMEOUT) {
            ESP_LOGW(TAG, "USB Host lib event loop: %s", esp_err_to_name(err));
        }
    }

    usb_host_device_free_all();
    usb_host_uninstall();
    vTaskDelete(NULL);
}

static void adb_transfer_cb(usb_transfer_t *transfer)
{
    if (transfer && transfer->context) {
        xSemaphoreGive((SemaphoreHandle_t) transfer->context);
    }
}

typedef struct {
    usb_transfer_t *transfer;
    SemaphoreHandle_t done;
    bool transfer_lost;
} wirehid_adb_pipe_t;

static uint32_t adb_message_u32(const uint8_t *buffer, size_t offset)
{
    return (uint32_t) buffer[offset] |
           ((uint32_t) buffer[offset + 1] << 8) |
           ((uint32_t) buffer[offset + 2] << 16) |
           ((uint32_t) buffer[offset + 3] << 24);
}

/* amessage layout: command, arg0, arg1, data_length, data_check, magic (all LE u32). */
static bool adb_message_header_valid(const uint8_t *header, uint32_t *data_length)
{
    const uint32_t command = adb_message_u32(header, 0);
    const uint32_t length = adb_message_u32(header, 12);
    const uint32_t magic = adb_message_u32(header, 20);

    if (magic != (command ^ 0xFFFFFFFFu) || length > WIREHID_ADB_MAX_PAYLOAD) {
        return false;
    }
    if (data_length) {
        *data_length = length;
    }
    return true;
}

static bool adb_tcp_recv_exact(int fd, uint8_t *buffer, size_t length)
{
    size_t total = 0;
    while (total < length) {
        int received = recv(fd, buffer + total, length - total, 0);
        if (received <= 0) {
            return false;
        }
        total += (size_t) received;
    }
    return true;
}

static bool adb_tcp_send_all(int fd, const uint8_t *buffer, size_t length)
{
    size_t total = 0;
    while (total < length) {
        int sent = send(fd, buffer + total, length - total, 0);
        if (sent <= 0) {
            return false;
        }
        total += (size_t) sent;
    }
    return true;
}

static void adb_abort_endpoint(usb_device_handle_t dev_hdl, uint8_t endpoint)
{
    usb_host_endpoint_halt(dev_hdl, endpoint);
    usb_host_endpoint_flush(dev_hdl, endpoint);
    usb_host_endpoint_clear(dev_hdl, endpoint);
}

/*
 * Submits the pipe's transfer and waits for completion. If the TCP client or
 * the phone goes away (or idle_limit_ms elapses, when non-zero), the transfer
 * is cancelled via endpoint halt+flush+clear and its completion is consumed
 * before returning, so the transfer stays reusable.
 */
static esp_err_t adb_submit_wait(
    wirehid_adb_pipe_t *pipe,
    const wirehid_adb_usb_if_t *usb,
    uint8_t endpoint,
    int num_bytes,
    int client_fd,
    uint32_t idle_limit_ms
)
{
    usb_transfer_t *transfer = pipe->transfer;
    transfer->device_handle = usb->dev_hdl;
    transfer->bEndpointAddress = endpoint;
    transfer->num_bytes = num_bytes;
    transfer->actual_num_bytes = 0;
    transfer->flags = 0;
    transfer->timeout_ms = 0;
    transfer->callback = adb_transfer_cb;
    transfer->context = pipe->done;

    while (xSemaphoreTake(pipe->done, 0) == pdTRUE) {
        /* drain stale completions */
    }

    esp_err_t err = usb_host_transfer_submit(transfer);
    if (err != ESP_OK) {
        return err;
    }

    uint32_t waited_ms = 0;
    while (xSemaphoreTake(pipe->done, pdMS_TO_TICKS(WIREHID_ADB_WAIT_SLICE_MS)) != pdTRUE) {
        waited_ms += WIREHID_ADB_WAIT_SLICE_MS;
        const bool client_ok = adb_tcp_client_is_active(client_fd);
        const bool device_ok = adb_usb_snapshot(NULL);
        const bool timed_out = idle_limit_ms > 0 && waited_ms >= idle_limit_ms;
        if (client_ok && device_ok && !timed_out) {
            continue;
        }

        adb_abort_endpoint(usb->dev_hdl, endpoint);
        if (xSemaphoreTake(pipe->done, pdMS_TO_TICKS(1000)) != pdTRUE) {
            /* Transfer is still owned by the host stack; it must not be reused or freed. */
            pipe->transfer_lost = true;
            ESP_LOGE(TAG, "ADB transfer abort did not complete on ep=0x%02x.", endpoint);
            return ESP_ERR_INVALID_STATE;
        }
        return (timed_out && client_ok && device_ok) ? ESP_ERR_TIMEOUT : ESP_ERR_NOT_FOUND;
    }

    if (transfer->status != USB_TRANSFER_STATUS_COMPLETED) {
        ESP_LOGW(TAG, "USB transfer status=%d ep=0x%02x", (int) transfer->status, endpoint);
        return transfer->status == USB_TRANSFER_STATUS_NO_DEVICE ? ESP_ERR_NOT_FOUND : ESP_FAIL;
    }

    return ESP_OK;
}

static bool adb_pipe_open(wirehid_adb_pipe_t *pipe, const char *label)
{
    pipe->done = xSemaphoreCreateBinary();
    pipe->transfer = NULL;
    pipe->transfer_lost = false;
    if (!pipe->done || usb_host_transfer_alloc(WIREHID_ADB_TRANSFER_SIZE, 0, &pipe->transfer) != ESP_OK) {
        ESP_LOGE(TAG, "ADB %s transfer allocation failed.", label);
        if (pipe->done) {
            vSemaphoreDelete(pipe->done);
            pipe->done = NULL;
        }
        return false;
    }
    return true;
}

static void adb_pipe_close(wirehid_adb_pipe_t *pipe)
{
    if (pipe->transfer && !pipe->transfer_lost) {
        usb_host_transfer_free(pipe->transfer);
    }
    pipe->transfer = NULL;
    if (pipe->done && !pipe->transfer_lost) {
        vSemaphoreDelete(pipe->done);
        pipe->done = NULL;
    }
}

static bool adb_wait_for_usb(wirehid_adb_usb_if_t *usb, int client_fd)
{
    while (!adb_usb_snapshot(usb)) {
        if (!adb_tcp_client_is_active(client_fd)) {
            return false;
        }
        vTaskDelay(pdMS_TO_TICKS(WIREHID_ADB_WAIT_SLICE_MS));
    }
    return true;
}

static void adb_tcp_to_usb_task(void *arg)
{
    const int client_fd = (int) (intptr_t) arg;
    wirehid_adb_pipe_t pipe;
    uint8_t header[WIREHID_ADB_HEADER_SIZE];

    if (!adb_pipe_open(&pipe, "OUT")) {
        adb_close_active_tcp_client();
        vTaskDelete(NULL);
        return;
    }

    while (adb_tcp_client_is_active(client_fd)) {
        if (!adb_tcp_recv_exact(client_fd, header, sizeof(header))) {
            break;
        }

        uint32_t payload_remaining = 0;
        if (!adb_message_header_valid(header, &payload_remaining)) {
            ESP_LOGW(TAG, "ADB host stream desync; dropping tunnel.");
            break;
        }
        const uint32_t message_bytes = WIREHID_ADB_HEADER_SIZE + payload_remaining;

        wirehid_adb_usb_if_t usb = {0};
        if (!adb_wait_for_usb(&usb, client_fd)) {
            break;
        }

        memcpy(pipe.transfer->data_buffer, header, sizeof(header));
        if (adb_submit_wait(&pipe, &usb, usb.ep_out, sizeof(header), client_fd, WIREHID_ADB_OUT_TIMEOUT_MS) != ESP_OK) {
            break;
        }

        bool message_ok = true;
        while (payload_remaining > 0) {
            const int chunk = payload_remaining > WIREHID_ADB_TRANSFER_SIZE
                ? WIREHID_ADB_TRANSFER_SIZE
                : (int) payload_remaining;
            if (!adb_tcp_recv_exact(client_fd, pipe.transfer->data_buffer, (size_t) chunk)) {
                message_ok = false;
                break;
            }
            if (adb_submit_wait(&pipe, &usb, usb.ep_out, chunk, client_fd, WIREHID_ADB_OUT_TIMEOUT_MS) != ESP_OK) {
                message_ok = false;
                break;
            }
            payload_remaining -= (uint32_t) chunk;
        }
        if (!message_ok) {
            break;
        }

        adb_add_rx_bytes(message_bytes);
    }

    adb_pipe_close(&pipe);
    adb_close_active_tcp_client();
    ESP_LOGI(TAG, "ADB TCP->USB task stopped.");
    vTaskDelete(NULL);
}

static void adb_usb_to_tcp_task(void *arg)
{
    const int client_fd = (int) (intptr_t) arg;
    wirehid_adb_pipe_t pipe;
    uint8_t header[WIREHID_ADB_HEADER_SIZE];

    if (!adb_pipe_open(&pipe, "IN")) {
        adb_close_active_tcp_client();
        vTaskDelete(NULL);
        return;
    }

    while (adb_tcp_client_is_active(client_fd)) {
        wirehid_adb_usb_if_t usb = {0};
        if (!adb_wait_for_usb(&usb, client_fd)) {
            break;
        }
        const uint16_t mps = usb.ep_in_mps ? usb.ep_in_mps : 64;

        /* adbd sends the 24-byte header as its own transfer, so this read
         * completes with a short packet; idle tunnels just keep waiting. */
        esp_err_t err = adb_submit_wait(
            &pipe,
            &usb,
            usb.ep_in,
            usb_round_up_to_mps(WIREHID_ADB_HEADER_SIZE, mps),
            client_fd,
            0
        );
        if (err == ESP_ERR_INVALID_STATE) {
            break;
        }
        if (err != ESP_OK) {
            continue;
        }

        if (pipe.transfer->actual_num_bytes != WIREHID_ADB_HEADER_SIZE) {
            ESP_LOGW(TAG, "ADB phone stream desync (header=%d bytes); dropping tunnel.", pipe.transfer->actual_num_bytes);
            break;
        }
        memcpy(header, pipe.transfer->data_buffer, sizeof(header));

        uint32_t payload_remaining = 0;
        if (!adb_message_header_valid(header, &payload_remaining)) {
            ESP_LOGW(TAG, "ADB phone header invalid; dropping tunnel.");
            break;
        }
        const uint32_t message_bytes = WIREHID_ADB_HEADER_SIZE + payload_remaining;

        if (!adb_tcp_send_all(client_fd, header, sizeof(header))) {
            break;
        }

        bool message_ok = true;
        while (payload_remaining > 0) {
            const int want = payload_remaining > WIREHID_ADB_TRANSFER_SIZE
                ? WIREHID_ADB_TRANSFER_SIZE
                : (int) payload_remaining;
            err = adb_submit_wait(
                &pipe,
                &usb,
                usb.ep_in,
                usb_round_up_to_mps(want, mps),
                client_fd,
                WIREHID_ADB_IN_PAYLOAD_TIMEOUT_MS
            );
            if (err != ESP_OK) {
                message_ok = false;
                break;
            }
            const int got = pipe.transfer->actual_num_bytes;
            if (got <= 0 || got > (int) payload_remaining) {
                ESP_LOGW(TAG, "ADB phone payload desync (got=%d expected<=%u).", got, (unsigned int) payload_remaining);
                message_ok = false;
                break;
            }
            if (!adb_tcp_send_all(client_fd, pipe.transfer->data_buffer, (size_t) got)) {
                message_ok = false;
                break;
            }
            payload_remaining -= (uint32_t) got;
        }
        if (!message_ok) {
            break;
        }

        adb_add_tx_bytes(message_bytes);
    }

    adb_pipe_close(&pipe);
    adb_close_active_tcp_client();
    ESP_LOGI(TAG, "ADB USB->TCP task stopped.");
    vTaskDelete(NULL);
}

static void adb_tcp_server_task(void *arg)
{
    (void) arg;

    int listen_fd = socket(AF_INET, SOCK_STREAM, IPPROTO_IP);
    if (listen_fd < 0) {
        ESP_LOGE(TAG, "ADB TCP socket create failed: errno=%d", errno);
        adb_status_update("tcp fail");
        vTaskDelete(NULL);
        return;
    }

    int yes = 1;
    setsockopt(listen_fd, SOL_SOCKET, SO_REUSEADDR, &yes, sizeof(yes));

    struct sockaddr_in listen_addr = {
        .sin_family = AF_INET,
        .sin_addr.s_addr = htonl(INADDR_ANY),
        .sin_port = htons(s_adb.status.tcp_port),
    };

    if (bind(listen_fd, (struct sockaddr *) &listen_addr, sizeof(listen_addr)) != 0) {
        ESP_LOGE(TAG, "ADB TCP bind failed: errno=%d", errno);
        close(listen_fd);
        adb_status_update("bind fail");
        vTaskDelete(NULL);
        return;
    }
    if (listen(listen_fd, WIREHID_ADB_TCP_BACKLOG) != 0) {
        ESP_LOGE(TAG, "ADB TCP listen failed: errno=%d", errno);
        close(listen_fd);
        adb_status_update("listen fail");
        vTaskDelete(NULL);
        return;
    }

    if (xSemaphoreTake(s_adb.lock, pdMS_TO_TICKS(250)) == pdTRUE) {
        s_adb.listen_fd = listen_fd;
        adb_set_event_locked("adb tcp wait");
        adb_publish_status_locked();
        xSemaphoreGive(s_adb.lock);
    }

    ESP_LOGI(TAG, "ADB bridge TCP tunnel listening on :%u", (unsigned int) s_adb.status.tcp_port);

    while (!s_adb.shutting_down) {
        struct sockaddr_in source_addr = {0};
        socklen_t addr_len = sizeof(source_addr);
        int client_fd = accept(listen_fd, (struct sockaddr *) &source_addr, &addr_len);
        if (client_fd < 0) {
            if (errno != EINTR) {
                ESP_LOGW(TAG, "ADB TCP accept failed: errno=%d", errno);
                vTaskDelay(pdMS_TO_TICKS(250));
            }
            continue;
        }

        if (!adb_usb_snapshot(NULL)) {
            ESP_LOGI(TAG, "ADB proxy client connected before the phone; tunnel will start once ADB interface is ready.");
        }

        char peer[32] = {0};
        inet_ntop(AF_INET, &source_addr.sin_addr, peer, sizeof(peer));
        int no_delay = 1;
        setsockopt(client_fd, IPPROTO_TCP, TCP_NODELAY, &no_delay, sizeof(no_delay));

        if (xSemaphoreTake(s_adb.lock, pdMS_TO_TICKS(250)) == pdTRUE) {
            if (s_adb.client_fd >= 0) {
                ESP_LOGW(TAG, "Rejecting second ADB proxy client from %s.", peer);
                xSemaphoreGive(s_adb.lock);
                close(client_fd);
                continue;
            }
            s_adb.client_fd = client_fd;
            s_adb.status.tcp_client_connected = true;
            snprintf(s_adb.status.peer, sizeof(s_adb.status.peer), "%s", peer);
            adb_set_event_locked("adb proxy");
            adb_publish_status_locked();
            xSemaphoreGive(s_adb.lock);
        }

        ESP_LOGI(TAG, "ADB proxy connected from %s.", peer);
        xTaskCreate(adb_tcp_to_usb_task, "adb_tcp_usb", 6144, (void *) (intptr_t) client_fd, 6, NULL);
        xTaskCreate(adb_usb_to_tcp_task, "adb_usb_tcp", 6144, (void *) (intptr_t) client_fd, 6, NULL);
    }

    adb_close_fd(&listen_fd);
    vTaskDelete(NULL);
}

esp_err_t wirehid_adb_bridge_start(
    uint16_t tcp_port,
    wirehid_adb_bridge_status_cb_t status_cb,
    void *user_data
)
{
    if (s_adb.lock == NULL) {
        s_adb.lock = xSemaphoreCreateMutex();
        if (s_adb.lock == NULL) {
            return ESP_ERR_NO_MEM;
        }
    }

    if (xSemaphoreTake(s_adb.lock, pdMS_TO_TICKS(250)) == pdTRUE) {
        s_adb.status_cb = status_cb;
        s_adb.status_user_data = user_data;
        memset(&s_adb.status, 0, sizeof(s_adb.status));
        s_adb.status.tcp_port = tcp_port;
        s_adb.listen_fd = -1;
        s_adb.client_fd = -1;
        s_adb.shutting_down = false;
        s_adb.rx_bytes = 0;
        s_adb.tx_bytes = 0;
        adb_set_event_locked("adb start");
        adb_publish_status_locked();
        xSemaphoreGive(s_adb.lock);
    }

    BaseType_t created = xTaskCreatePinnedToCore(
        adb_host_lib_task,
        "adb_usbh",
        4096,
        xTaskGetCurrentTaskHandle(),
        4,
        &s_adb.host_lib_task,
        0
    );
    if (created != pdTRUE) {
        return ESP_ERR_NO_MEM;
    }

    ulTaskNotifyTake(pdFALSE, pdMS_TO_TICKS(1500));

    if (!s_adb.status.usb_host_ready) {
        return ESP_FAIL;
    }

    created = xTaskCreatePinnedToCore(
        adb_usb_client_task,
        "adb_usb_client",
        6144,
        NULL,
        5,
        &s_adb.client_task,
        0
    );
    if (created != pdTRUE) {
        return ESP_ERR_NO_MEM;
    }

    created = xTaskCreate(
        adb_tcp_server_task,
        "adb_tcp",
        6144,
        NULL,
        5,
        &s_adb.tcp_task
    );
    if (created != pdTRUE) {
        return ESP_ERR_NO_MEM;
    }

    ESP_LOGI(TAG, "ADB Bridge started. Connect host proxy to dongle port %u.", (unsigned int) tcp_port);
    return ESP_OK;
}

#endif
