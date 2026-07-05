#pragma once

#include <stdbool.h>
#include <stddef.h>

#include "esp_err.h"
#include "wirehid_config.h"


#define WIREHID_STORAGE_MOUNT_PATH "/sdcard"

esp_err_t wirehid_storage_mount_runtime_sd(void);
void wirehid_storage_unmount_runtime_sd(void);
bool wirehid_storage_is_ready(void);
bool wirehid_storage_is_usb_exposed(void);
const char *wirehid_storage_log_path(void);

esp_err_t wirehid_storage_prepare_runtime_files(const wirehid_config_t *config);
esp_err_t wirehid_storage_try_apply_config_file(wirehid_config_t *config, bool *applied, char *message, size_t message_size);
void wirehid_storage_install_log_sink(void);

esp_err_t wirehid_storage_init_maintenance_usb(const wirehid_config_t *config);
esp_err_t wirehid_storage_set_usb_exposed(bool exposed);
