#include "wirehid_ble_link.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "esp_check.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "host/ble_hs.h"
#include "host/ble_hs_id.h"
#include "host/ble_store.h"
#include "host/ble_uuid.h"
#include "host/util/util.h"
#include "nimble/nimble_port.h"
#include "nimble/nimble_port_freertos.h"
#include "os/os_mbuf.h"
#include "services/gap/ble_svc_gap.h"
#include "services/gatt/ble_svc_gatt.h"

void ble_store_config_init(void);


static const char *TAG = "wirehid_ble";

static const ble_uuid128_t s_ble_uart_service_uuid =
    BLE_UUID128_INIT(0x9e, 0xca, 0xdc, 0x24, 0x0e, 0xe5, 0xa9, 0xe0, 0x93, 0xf3, 0xa3, 0xb5, 0x01, 0x00, 0x40, 0x6e);
static const ble_uuid128_t s_ble_uart_rx_uuid =
    BLE_UUID128_INIT(0x9e, 0xca, 0xdc, 0x24, 0x0e, 0xe5, 0xa9, 0xe0, 0x93, 0xf3, 0xa3, 0xb5, 0x02, 0x00, 0x40, 0x6e);
static const ble_uuid128_t s_ble_uart_tx_uuid =
    BLE_UUID128_INIT(0x9e, 0xca, 0xdc, 0x24, 0x0e, 0xe5, 0xa9, 0xe0, 0x93, 0xf3, 0xa3, 0xb5, 0x03, 0x00, 0x40, 0x6e);

static SemaphoreHandle_t s_ble_mutex = NULL;
static wirehid_ble_link_rx_cb_t s_rx_callback = NULL;
static void *s_rx_user_data = NULL;
static char s_device_name[32] = "WireHID";
static char s_peer_text[24] = "-";
static char s_ble_tx_readback[24] = "wirehid-ready";
static bool s_ble_connected = false;
static bool s_ble_notify_enabled = false;
static bool s_ble_advertising_enabled = true;
static bool s_ble_advertising_active = false;
static uint16_t s_ble_conn_handle = BLE_HS_CONN_HANDLE_NONE;
static uint16_t s_ble_tx_value_handle = 0;
static uint8_t s_ble_addr_type = BLE_OWN_ADDR_PUBLIC;


static void wirehid_ble_link_advertise(void);

static void wirehid_ble_gatt_register_cb(struct ble_gatt_register_ctxt *ctxt, void *arg)
{
    (void) arg;

    char uuid_text[BLE_UUID_STR_LEN] = {0};
    switch (ctxt->op) {
        case BLE_GATT_REGISTER_OP_SVC:
            ESP_LOGI(
                TAG,
                "GATT service %s handle=%u",
                ble_uuid_to_str(ctxt->svc.svc_def->uuid, uuid_text),
                (unsigned int) ctxt->svc.handle
            );
            break;
        case BLE_GATT_REGISTER_OP_CHR:
            ESP_LOGI(
                TAG,
                "GATT characteristic %s def=%u val=%u",
                ble_uuid_to_str(ctxt->chr.chr_def->uuid, uuid_text),
                (unsigned int) ctxt->chr.def_handle,
                (unsigned int) ctxt->chr.val_handle
            );
            break;
        case BLE_GATT_REGISTER_OP_DSC:
            ESP_LOGI(
                TAG,
                "GATT descriptor %s handle=%u",
                ble_uuid_to_str(ctxt->dsc.dsc_def->uuid, uuid_text),
                (unsigned int) ctxt->dsc.handle
            );
            break;
        default:
            break;
    }
}

static void lock_ble(void)
{
    if (s_ble_mutex) {
        xSemaphoreTake(s_ble_mutex, portMAX_DELAY);
    }
}

static void unlock_ble(void)
{
    if (s_ble_mutex) {
        xSemaphoreGive(s_ble_mutex);
    }
}

static void format_peer_address(const uint8_t addr[6], char *out_text, size_t out_size)
{
    snprintf(out_text, out_size, "%02X:%02X:%02X:%02X:%02X:%02X", addr[5], addr[4], addr[3], addr[2], addr[1], addr[0]);
}

static void log_ble_state(const char *prefix)
{
    bool connected = false;
    bool notify_enabled = false;
    bool advertising_enabled = false;
    bool advertising_active = false;
    uint16_t conn_handle = BLE_HS_CONN_HANDLE_NONE;

    lock_ble();
    connected = s_ble_connected;
    notify_enabled = s_ble_notify_enabled;
    advertising_enabled = s_ble_advertising_enabled;
    advertising_active = s_ble_advertising_active;
    conn_handle = s_ble_conn_handle;
    unlock_ble();

    ESP_LOGI(
        TAG,
        "%s | connected=%d notify=%d adv_enabled=%d adv_active=%d conn_handle=%u",
        prefix,
        connected,
        notify_enabled,
        advertising_enabled,
        advertising_active,
        (unsigned int) conn_handle
    );
}

static int ble_uart_tx_access_cb(uint16_t conn_handle, uint16_t attr_handle, struct ble_gatt_access_ctxt *ctxt, void *arg)
{
    (void) conn_handle;
    (void) attr_handle;
    (void) arg;

    if (ctxt->op != BLE_GATT_ACCESS_OP_READ_CHR) {
        return BLE_ATT_ERR_UNLIKELY;
    }

    return os_mbuf_append(ctxt->om, s_ble_tx_readback, strlen(s_ble_tx_readback)) == 0
        ? 0
        : BLE_ATT_ERR_INSUFFICIENT_RES;
}

static int ble_uart_rx_access_cb(uint16_t conn_handle, uint16_t attr_handle, struct ble_gatt_access_ctxt *ctxt, void *arg)
{
    (void) conn_handle;
    (void) attr_handle;
    (void) arg;

    if (ctxt->op != BLE_GATT_ACCESS_OP_WRITE_CHR) {
        return BLE_ATT_ERR_UNLIKELY;
    }

    uint16_t total = OS_MBUF_PKTLEN(ctxt->om);
    uint8_t *buffer = malloc(total);
    if (!buffer) {
        return BLE_ATT_ERR_INSUFFICIENT_RES;
    }

    int rc = os_mbuf_copydata(ctxt->om, 0, total, buffer);
    if (rc == 0 && s_rx_callback != NULL) {
        s_rx_callback(buffer, total, s_rx_user_data);
    }
    free(buffer);
    return rc == 0 ? 0 : BLE_ATT_ERR_UNLIKELY;
}

static const struct ble_gatt_svc_def s_ble_gatt_svcs[] = {
    {
        .type = BLE_GATT_SVC_TYPE_PRIMARY,
        .uuid = &s_ble_uart_service_uuid.u,
        .characteristics = (struct ble_gatt_chr_def[]) {
            {
                .uuid = &s_ble_uart_tx_uuid.u,
                .access_cb = ble_uart_tx_access_cb,
                .val_handle = &s_ble_tx_value_handle,
                .flags = BLE_GATT_CHR_F_READ | BLE_GATT_CHR_F_NOTIFY,
            },
            {
                .uuid = &s_ble_uart_rx_uuid.u,
                .access_cb = ble_uart_rx_access_cb,
                .flags = BLE_GATT_CHR_F_WRITE | BLE_GATT_CHR_F_WRITE_NO_RSP,
            },
            {0},
        },
    },
    {0},
};

static int wirehid_ble_gap_event(struct ble_gap_event *event, void *arg)
{
    (void) arg;

    switch (event->type) {
        case BLE_GAP_EVENT_CONNECT:
            if (event->connect.status == 0) {
                struct ble_gap_conn_desc desc;
                if (ble_gap_conn_find(event->connect.conn_handle, &desc) == 0) {
                    char peer_text[24];
                    format_peer_address(desc.peer_id_addr.val, peer_text, sizeof(peer_text));
                    lock_ble();
                    s_ble_conn_handle = event->connect.conn_handle;
                    s_ble_connected = true;
                    s_ble_notify_enabled = false;
                    s_ble_advertising_active = false;
                    snprintf(s_peer_text, sizeof(s_peer_text), "%s", peer_text);
                    unlock_ble();
                    ESP_LOGI(
                        TAG,
                        "BLE connected: %s handle=%u encrypted=%d authenticated=%d bonded=%d",
                        peer_text,
                        (unsigned int) event->connect.conn_handle,
                        desc.sec_state.encrypted,
                        desc.sec_state.authenticated,
                        desc.sec_state.bonded
                    );
                    struct ble_gap_upd_params fast_params = {
                        .itvl_min = 6,             // 7.5 ms
                        .itvl_max = 12,            // 15 ms
                        .latency = 0,
                        .supervision_timeout = 200,
                        .min_ce_len = 0,
                        .max_ce_len = 0,
                    };
                    int upd_rc = ble_gap_update_params(event->connect.conn_handle, &fast_params);
                    if (upd_rc == 0) {
                        ESP_LOGI(TAG, "Requested low-latency BLE connection interval.");
                    } else {
                        ESP_LOGW(TAG, "BLE low-latency params request failed: %d", upd_rc);
                    }
                    log_ble_state("BLE connect success");
                }
            } else {
                ESP_LOGW(TAG, "BLE connect failed: status=%d", event->connect.status);
                log_ble_state("BLE connect failed");
                wirehid_ble_link_advertise();
            }
            return 0;

        case BLE_GAP_EVENT_DISCONNECT:
            lock_ble();
            s_ble_conn_handle = BLE_HS_CONN_HANDLE_NONE;
            s_ble_connected = false;
            s_ble_notify_enabled = false;
            s_ble_advertising_active = false;
            snprintf(s_peer_text, sizeof(s_peer_text), "%s", "-");
            unlock_ble();
            ESP_LOGI(TAG, "BLE disconnected; reason=%d", event->disconnect.reason);
            log_ble_state("BLE disconnect");
            wirehid_ble_link_advertise();
            return 0;

        case BLE_GAP_EVENT_LINK_ESTAB:
            ESP_LOGI(
                TAG,
                "BLE link estab status=%d conn_handle=%u",
                event->link_estab.status,
                (unsigned int) event->link_estab.conn_handle
            );
            return 0;

        case BLE_GAP_EVENT_TERM_FAILURE:
            ESP_LOGW(
                TAG,
                "BLE term failure status=%d conn_handle=%u",
                event->term_failure.status,
                (unsigned int) event->term_failure.conn_handle
            );
            return 0;

        case BLE_GAP_EVENT_CONN_UPDATE:
        {
            struct ble_gap_conn_desc desc;
            if (ble_gap_conn_find(event->conn_update.conn_handle, &desc) == 0) {
                ESP_LOGI(
                    TAG,
                    "BLE conn update status=%d interval=%u latency=%u timeout=%u",
                    event->conn_update.status,
                    (unsigned int) desc.conn_itvl,
                    (unsigned int) desc.conn_latency,
                    (unsigned int) desc.supervision_timeout
                );
            } else {
                ESP_LOGI(TAG, "BLE conn update status=%d", event->conn_update.status);
            }
            return 0;
        }

        case BLE_GAP_EVENT_ADV_COMPLETE:
            lock_ble();
            s_ble_advertising_active = false;
            unlock_ble();
            ESP_LOGI(TAG, "BLE advertising completed; restarting if allowed.");
            wirehid_ble_link_advertise();
            return 0;

        case BLE_GAP_EVENT_SUBSCRIBE:
            lock_ble();
            s_ble_notify_enabled = event->subscribe.cur_notify != 0;
            unlock_ble();
            ESP_LOGI(
                TAG,
                "BLE subscribe change: cur_notify=%d prev_notify=%d attr_handle=%u",
                event->subscribe.cur_notify,
                event->subscribe.prev_notify,
                (unsigned int) event->subscribe.attr_handle
            );
            log_ble_state("BLE subscribe");
            return 0;

        case BLE_GAP_EVENT_MTU:
            ESP_LOGI(
                TAG,
                "BLE MTU update handle=%u cid=%u mtu=%u",
                (unsigned int) event->mtu.conn_handle,
                (unsigned int) event->mtu.channel_id,
                (unsigned int) event->mtu.value
            );
            return 0;

        case BLE_GAP_EVENT_REPEAT_PAIRING: {
            struct ble_gap_conn_desc desc;
            int rc = ble_gap_conn_find(event->repeat_pairing.conn_handle, &desc);
            if (rc == 0) {
                ble_store_util_delete_peer(&desc.peer_id_addr);
                ESP_LOGW(TAG, "Deleted old BLE bond for repeat pairing.");
            }
            return BLE_GAP_REPEAT_PAIRING_RETRY;
        }

        case BLE_GAP_EVENT_ENC_CHANGE:
        {
            struct ble_gap_conn_desc desc;
            bool found = ble_gap_conn_find(event->enc_change.conn_handle, &desc) == 0;
            ESP_LOGI(
                TAG,
                "BLE encryption change status=%d encrypted=%d authenticated=%d bonded=%d",
                event->enc_change.status,
                found ? desc.sec_state.encrypted : 0,
                found ? desc.sec_state.authenticated : 0,
                found ? desc.sec_state.bonded : 0
            );
            log_ble_state("BLE enc change");
            return 0;
        }

        default:
            return 0;
    }
}

static void wirehid_ble_link_on_reset(int reason)
{
    ESP_LOGW(TAG, "BLE reset; reason=%d", reason);
}

static void wirehid_ble_link_on_sync(void)
{
    ble_addr_t random_addr = {0};
    int rc = ble_hs_id_gen_rnd(0, &random_addr);
    if (rc == 0) {
        rc = ble_hs_id_set_rnd(random_addr.val);
    }
    if (rc == 0) {
        s_ble_addr_type = BLE_OWN_ADDR_RANDOM;
        ESP_LOGI(TAG, "BLE using boot-scoped random static address to avoid stale Windows reconnect cache.");
    } else {
        ESP_LOGW(TAG, "BLE random address setup failed: %d; falling back to controller address.", rc);
        if (ble_hs_util_ensure_addr(0) != 0) {
            ESP_LOGE(TAG, "BLE ensure addr failed");
            return;
        }
        if (ble_hs_id_infer_auto(0, &s_ble_addr_type) != 0) {
            ESP_LOGE(TAG, "BLE infer addr failed");
            return;
        }
    }
    uint8_t addr_val[6] = {0};
    const uint8_t copy_addr_type = s_ble_addr_type == BLE_OWN_ADDR_RANDOM ? BLE_ADDR_RANDOM : BLE_ADDR_PUBLIC;
    if (ble_hs_id_copy_addr(copy_addr_type, addr_val, NULL) == 0) {
        char addr_text[24];
        format_peer_address(addr_val, addr_text, sizeof(addr_text));
        ESP_LOGI(
            TAG,
            "BLE stack synced; device=%s addr_type=%u addr=%s",
            s_device_name,
            (unsigned int) s_ble_addr_type,
            addr_text
        );
    } else {
        ESP_LOGI(TAG, "BLE stack synced; device=%s addr_type=%u", s_device_name, (unsigned int) s_ble_addr_type);
    }
    wirehid_ble_link_advertise();
}

static void wirehid_ble_link_host_task(void *param)
{
    (void) param;
    nimble_port_run();
    nimble_port_freertos_deinit();
}

static void wirehid_ble_link_advertise(void)
{
    struct ble_gap_adv_params adv_params = {0};
    struct ble_hs_adv_fields fields = {0};
    struct ble_hs_adv_fields response_fields = {0};
    ble_uuid128_t advertised_service = s_ble_uart_service_uuid;

    lock_ble();
    const bool can_advertise = s_ble_advertising_enabled && !s_ble_connected;
    unlock_ble();
    if (!can_advertise) {
        log_ble_state("BLE advertise skipped");
        return;
    }
    if (ble_gap_adv_active()) {
        lock_ble();
        s_ble_advertising_active = true;
        unlock_ble();
        log_ble_state("BLE advertising already active");
        return;
    }

    fields.flags = BLE_HS_ADV_F_DISC_GEN | BLE_HS_ADV_F_BREDR_UNSUP;
    fields.name = (uint8_t *) s_device_name;
    fields.name_len = strlen(s_device_name);
    fields.name_is_complete = 1;

    int rc = ble_gap_adv_set_fields(&fields);
    if (rc != 0) {
        ESP_LOGE(TAG, "BLE adv fields failed: %d", rc);
        return;
    }

    response_fields.uuids128 = &advertised_service;
    response_fields.num_uuids128 = 1;
    response_fields.uuids128_is_complete = 1;
    response_fields.name = (uint8_t *) s_device_name;
    response_fields.name_len = strlen(s_device_name);
    response_fields.name_is_complete = 1;
    rc = ble_gap_adv_rsp_set_fields(&response_fields);
    if (rc != 0) {
        memset(&response_fields, 0, sizeof(response_fields));
        response_fields.uuids128 = &advertised_service;
        response_fields.num_uuids128 = 1;
        response_fields.uuids128_is_complete = 1;
        if (ble_gap_adv_rsp_set_fields(&response_fields) != 0) {
            ESP_LOGW(TAG, "BLE scan response fields failed; continuing without scan response payload.");
        }
    }

    adv_params.conn_mode = BLE_GAP_CONN_MODE_UND;
    adv_params.disc_mode = BLE_GAP_DISC_MODE_GEN;
    rc = ble_gap_adv_start(s_ble_addr_type, NULL, BLE_HS_FOREVER, &adv_params, wirehid_ble_gap_event, NULL);
    if (rc != 0) {
        ESP_LOGE(TAG, "BLE adv start failed: %d", rc);
        lock_ble();
        s_ble_advertising_active = false;
        unlock_ble();
        return;
    }
    lock_ble();
    s_ble_advertising_active = true;
    unlock_ble();
    log_ble_state("BLE advertising started");
}

esp_err_t wirehid_ble_link_init(const char *device_name, wirehid_ble_link_rx_cb_t rx_cb, void *user_data)
{
    s_ble_mutex = xSemaphoreCreateMutex();
    if (!s_ble_mutex) {
        return ESP_ERR_NO_MEM;
    }

    if (device_name && device_name[0]) {
        snprintf(s_device_name, sizeof(s_device_name), "%s", device_name);
    }
    s_rx_callback = rx_cb;
    s_rx_user_data = user_data;

    ESP_ERROR_CHECK(nimble_port_init());
    ble_hs_cfg.reset_cb = wirehid_ble_link_on_reset;
    ble_hs_cfg.sync_cb = wirehid_ble_link_on_sync;
    ble_hs_cfg.gatts_register_cb = wirehid_ble_gatt_register_cb;
    ble_hs_cfg.store_status_cb = ble_store_util_status_rr;
    ble_hs_cfg.sm_io_cap = BLE_HS_IO_NO_INPUT_OUTPUT;
    ble_hs_cfg.sm_bonding = 0;
    ble_hs_cfg.sm_sc = 0;
    ble_hs_cfg.sm_mitm = 0;
    ble_hs_cfg.sm_our_key_dist = 0;
    ble_hs_cfg.sm_their_key_dist = 0;

    ble_svc_gap_init();
    ble_svc_gatt_init();
    ESP_ERROR_CHECK(ble_gatts_count_cfg(s_ble_gatt_svcs));
    ESP_ERROR_CHECK(ble_gatts_add_svcs(s_ble_gatt_svcs));
    ESP_ERROR_CHECK(ble_svc_gap_device_name_set(s_device_name));
    ble_store_config_init();

    nimble_port_freertos_init(wirehid_ble_link_host_task);
    ESP_LOGI(TAG, "BLE ready: %s (unpaired GATT mode)", s_device_name);
    return ESP_OK;
}

bool wirehid_ble_link_is_connected(void)
{
    bool value = false;
    lock_ble();
    value = s_ble_connected;
    unlock_ble();
    return value;
}

bool wirehid_ble_link_notify_enabled(void)
{
    bool value = false;
    lock_ble();
    value = s_ble_notify_enabled;
    unlock_ble();
    return value;
}

bool wirehid_ble_link_is_advertising(void)
{
    bool value = false;
    lock_ble();
    value = s_ble_advertising_active && s_ble_advertising_enabled;
    unlock_ble();
    return value;
}

esp_err_t wirehid_ble_link_set_advertising_enabled(bool enabled)
{
    bool connected = false;
    lock_ble();
    s_ble_advertising_enabled = enabled;
    connected = s_ble_connected;
    if (!enabled) {
        s_ble_advertising_active = false;
    }
    unlock_ble();

    if (!enabled) {
        int rc = ble_gap_adv_stop();
        ESP_LOGI(TAG, "BLE advertising disabled by runtime.");
        if (rc == 0 || rc == BLE_HS_EALREADY) {
            return ESP_OK;
        }
        return ESP_FAIL;
    }

    ESP_LOGI(TAG, "BLE advertising enabled by runtime.");
    if (!connected) {
        wirehid_ble_link_advertise();
    }
    return ESP_OK;
}

esp_err_t wirehid_ble_link_disconnect(void)
{
    uint16_t conn_handle = BLE_HS_CONN_HANDLE_NONE;
    lock_ble();
    conn_handle = s_ble_conn_handle;
    unlock_ble();
    if (conn_handle == BLE_HS_CONN_HANDLE_NONE) {
        return ESP_OK;
    }
    ESP_LOGI(TAG, "BLE terminate requested for conn_handle=%u", (unsigned int) conn_handle);
    return ble_gap_terminate(conn_handle, 0x13) == 0 ? ESP_OK : ESP_FAIL;
}

void wirehid_ble_link_get_peer(char *buffer, size_t buffer_size)
{
    if (!buffer || buffer_size == 0) {
        return;
    }
    lock_ble();
    snprintf(buffer, buffer_size, "%s", s_peer_text);
    unlock_ble();
}
