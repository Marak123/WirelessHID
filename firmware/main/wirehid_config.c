#include "wirehid_config.h"

#include <stdio.h>
#include <string.h>

#include "cJSON.h"
#include "esp_check.h"
#include "nvs.h"


static void set_error(char *buffer, size_t buffer_size, const char *text)
{
    if (!buffer || buffer_size == 0) {
        return;
    }
    snprintf(buffer, buffer_size, "%s", text ? text : "unknown error");
}

void wirehid_config_set_defaults(wirehid_config_t *config)
{
    if (!config) {
        return;
    }

    memset(config, 0, sizeof(*config));
    config->tcp_port = 39891;
    config->wifi_channel = 6;
    config->wifi_enabled = true;
    config->ble_enabled = true;
    snprintf(config->wifi_password, sizeof(config->wifi_password), "%s", "wirehid123");
}

static void copy_string_field(cJSON *object, const char *name, char *target, size_t target_size)
{
    cJSON *item = cJSON_GetObjectItemCaseSensitive(object, name);
    if (cJSON_IsString(item) && item->valuestring != NULL && item->valuestring[0] != '\0') {
        snprintf(target, target_size, "%s", item->valuestring);
    }
}

static void copy_bool_field(cJSON *object, const char *name, bool *target)
{
    cJSON *item = cJSON_GetObjectItemCaseSensitive(object, name);
    if (cJSON_IsBool(item)) {
        *target = cJSON_IsTrue(item);
    }
}

static void copy_uint_field(cJSON *object, const char *name, uint32_t *target)
{
    cJSON *item = cJSON_GetObjectItemCaseSensitive(object, name);
    if (cJSON_IsNumber(item) && item->valuedouble >= 0) {
        *target = (uint32_t) item->valueint;
    }
}

void wirehid_config_finalize_defaults(wirehid_config_t *config, const char *fallback_device_name)
{
    if (!config) {
        return;
    }

    const char *fallback = (fallback_device_name && fallback_device_name[0] != '\0') ? fallback_device_name : "WireHID";
    if (config->device_name[0] == '\0') {
        snprintf(config->device_name, sizeof(config->device_name), "%s", fallback);
    }
    if (config->ble_name[0] == '\0') {
        snprintf(config->ble_name, sizeof(config->ble_name), "%s", config->device_name);
    }
    if (config->wifi_ssid[0] == '\0') {
        snprintf(config->wifi_ssid, sizeof(config->wifi_ssid), "%s", config->device_name);
    }
    if (config->wifi_password[0] == '\0') {
        snprintf(config->wifi_password, sizeof(config->wifi_password), "%s", "wirehid123");
    }
    if (config->tcp_port == 0) {
        config->tcp_port = 39891;
    }
    if (config->wifi_channel == 0) {
        config->wifi_channel = 6;
    }
}

esp_err_t wirehid_config_load(wirehid_config_t *config)
{
    if (!config) {
        return ESP_ERR_INVALID_ARG;
    }

    wirehid_config_set_defaults(config);

    nvs_handle_t handle = 0;
    esp_err_t err = nvs_open(WIREHID_CONFIG_NAMESPACE, NVS_READONLY, &handle);
    if (err == ESP_ERR_NVS_NOT_FOUND) {
        return ESP_OK;
    }
    if (err != ESP_OK) {
        return err;
    }

    size_t size = sizeof(config->device_name);
    nvs_get_str(handle, "device_name", config->device_name, &size);
    size = sizeof(config->ble_name);
    nvs_get_str(handle, "ble_name", config->ble_name, &size);
    size = sizeof(config->wifi_ssid);
    nvs_get_str(handle, "wifi_ssid", config->wifi_ssid, &size);
    size = sizeof(config->wifi_password);
    nvs_get_str(handle, "wifi_pass", config->wifi_password, &size);

    uint16_t port = config->tcp_port;
    if (nvs_get_u16(handle, "tcp_port", &port) == ESP_OK) {
        config->tcp_port = port;
    }

    uint8_t channel = config->wifi_channel;
    if (nvs_get_u8(handle, "wifi_chan", &channel) == ESP_OK) {
        config->wifi_channel = channel;
    }

    uint8_t wifi_enabled = config->wifi_enabled ? 1 : 0;
    if (nvs_get_u8(handle, "wifi_en", &wifi_enabled) == ESP_OK) {
        config->wifi_enabled = wifi_enabled != 0;
    }

    uint8_t ble_enabled = config->ble_enabled ? 1 : 0;
    if (nvs_get_u8(handle, "ble_en", &ble_enabled) == ESP_OK) {
        config->ble_enabled = ble_enabled != 0;
    }

    nvs_close(handle);
    return ESP_OK;
}

esp_err_t wirehid_config_save(const wirehid_config_t *config)
{
    if (!config) {
        return ESP_ERR_INVALID_ARG;
    }

    nvs_handle_t handle = 0;
    esp_err_t ret = nvs_open(WIREHID_CONFIG_NAMESPACE, NVS_READWRITE, &handle);
    esp_err_t err = ret;
    if (err != ESP_OK) {
        return err;
    }

    ESP_GOTO_ON_ERROR(nvs_set_str(handle, "device_name", config->device_name), exit, "cfg", "save device_name failed");
    ESP_GOTO_ON_ERROR(nvs_set_str(handle, "ble_name", config->ble_name), exit, "cfg", "save ble_name failed");
    ESP_GOTO_ON_ERROR(nvs_set_str(handle, "wifi_ssid", config->wifi_ssid), exit, "cfg", "save wifi_ssid failed");
    ESP_GOTO_ON_ERROR(nvs_set_str(handle, "wifi_pass", config->wifi_password), exit, "cfg", "save wifi_pass failed");
    ESP_GOTO_ON_ERROR(nvs_set_u16(handle, "tcp_port", config->tcp_port), exit, "cfg", "save tcp_port failed");
    ESP_GOTO_ON_ERROR(nvs_set_u8(handle, "wifi_chan", config->wifi_channel), exit, "cfg", "save wifi_channel failed");
    ESP_GOTO_ON_ERROR(nvs_set_u8(handle, "wifi_en", config->wifi_enabled ? 1 : 0), exit, "cfg", "save wifi_en failed");
    ESP_GOTO_ON_ERROR(nvs_set_u8(handle, "ble_en", config->ble_enabled ? 1 : 0), exit, "cfg", "save ble_en failed");
    err = nvs_commit(handle);

exit:
    nvs_close(handle);
    return err;
}

esp_err_t wirehid_config_import_json(const char *json_text, wirehid_config_t *config, char *error_text, size_t error_text_size)
{
    if (!json_text || !config) {
        set_error(error_text, error_text_size, "missing config json");
        return ESP_ERR_INVALID_ARG;
    }

    wirehid_config_t next = *config;
    cJSON *root = cJSON_Parse(json_text);
    if (!root) {
        set_error(error_text, error_text_size, "config.json is not valid JSON");
        return ESP_ERR_INVALID_ARG;
    }

    copy_string_field(root, "device_name", next.device_name, sizeof(next.device_name));
    copy_string_field(root, "ble_name", next.ble_name, sizeof(next.ble_name));
    copy_string_field(root, "wifi_ssid", next.wifi_ssid, sizeof(next.wifi_ssid));
    copy_string_field(root, "wifi_password", next.wifi_password, sizeof(next.wifi_password));
    copy_bool_field(root, "wifi_enabled", &next.wifi_enabled);
    copy_bool_field(root, "ble_enabled", &next.ble_enabled);

    uint32_t temp = next.tcp_port;
    copy_uint_field(root, "tcp_port", &temp);
    next.tcp_port = (uint16_t) temp;
    temp = next.wifi_channel;
    copy_uint_field(root, "wifi_channel", &temp);
    next.wifi_channel = (uint8_t) temp;

    cJSON *wifi = cJSON_GetObjectItemCaseSensitive(root, "wifi");
    if (cJSON_IsObject(wifi)) {
        copy_string_field(wifi, "ssid", next.wifi_ssid, sizeof(next.wifi_ssid));
        copy_string_field(wifi, "password", next.wifi_password, sizeof(next.wifi_password));
        copy_bool_field(wifi, "enabled", &next.wifi_enabled);
        temp = next.wifi_channel;
        copy_uint_field(wifi, "channel", &temp);
        next.wifi_channel = (uint8_t) temp;
        temp = next.tcp_port;
        copy_uint_field(wifi, "port", &temp);
        next.tcp_port = (uint16_t) temp;
    }

    cJSON *bluetooth = cJSON_GetObjectItemCaseSensitive(root, "bluetooth");
    if (cJSON_IsObject(bluetooth)) {
        copy_string_field(bluetooth, "name", next.ble_name, sizeof(next.ble_name));
        copy_bool_field(bluetooth, "enabled", &next.ble_enabled);
    }

    wirehid_config_finalize_defaults(&next, next.device_name);

    if (next.tcp_port == 0) {
        cJSON_Delete(root);
        set_error(error_text, error_text_size, "tcp_port must be greater than 0");
        return ESP_ERR_INVALID_ARG;
    }
    if (next.wifi_channel < 1 || next.wifi_channel > 13) {
        cJSON_Delete(root);
        set_error(error_text, error_text_size, "wifi_channel must be between 1 and 13");
        return ESP_ERR_INVALID_ARG;
    }
    if (next.wifi_enabled && strlen(next.wifi_password) < 8) {
        cJSON_Delete(root);
        set_error(error_text, error_text_size, "wifi password must contain at least 8 characters");
        return ESP_ERR_INVALID_ARG;
    }

    *config = next;
    cJSON_Delete(root);
    set_error(error_text, error_text_size, "ok");
    return ESP_OK;
}
