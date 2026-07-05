#include "wirehid_storage.h"

#include <dirent.h>
#include <errno.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

#include "esp_check.h"
#include "esp_log.h"
#include "esp_vfs_fat.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "sdmmc_cmd.h"
#include "tinyusb_msc.h"


// Seller schematic for Pocket-Dongle-S3 0.96" microSD slot:
// D0=GPIO16, D1=GPIO15, D2=GPIO48, D3/CS=GPIO47, CLK=GPIO17, CMD/MOSI=GPIO18.
#define WIREHID_SD_D0_PIN 16
#define WIREHID_SD_D1_PIN 15
#define WIREHID_SD_D2_PIN 48
#define WIREHID_SD_D3_PIN 47
#define WIREHID_SD_CLK_PIN 17
#define WIREHID_SD_CMD_PIN 18
#define WIREHID_LOG_LINE_MAX 384
#define WIREHID_LOG_QUEUE_LENGTH 64

static const char *TAG = "wirehid_storage";
static sdmmc_card_t *s_runtime_card = NULL;
static tinyusb_msc_storage_handle_t s_msc_handle = NULL;
static bool s_msc_driver_ready = false;
static bool s_runtime_sd_ready = false;
static bool s_usb_exposed = false;
static SemaphoreHandle_t s_log_mutex = NULL;
static QueueHandle_t s_log_queue = NULL;
static TaskHandle_t s_log_task = NULL;
static int (*s_previous_vprintf)(const char *fmt, va_list args) = NULL;
static bool s_log_sink_installed = false;
static char s_log_file_path[96] = WIREHID_STORAGE_MOUNT_PATH "/logs/wirehid.log";

typedef struct {
    size_t length;
    char text[WIREHID_LOG_LINE_MAX];
} wirehid_log_entry_t;

static void log_writer_task(void *arg)
{
    (void) arg;

    wirehid_log_entry_t entry = {0};
    while (true) {
        if (xQueueReceive(s_log_queue, &entry, portMAX_DELAY) != pdTRUE) {
            continue;
        }
        if (!s_runtime_sd_ready || s_usb_exposed || !s_log_mutex) {
            continue;
        }
        if (xSemaphoreTake(s_log_mutex, pdMS_TO_TICKS(50)) != pdTRUE) {
            continue;
        }
        FILE *file = fopen(s_log_file_path, "a");
        if (file) {
            fwrite(entry.text, 1, entry.length, file);
            fclose(file);
        }
        xSemaphoreGive(s_log_mutex);
    }
}

static void storage_usb_event_callback(tinyusb_msc_storage_handle_t handle, tinyusb_msc_event_t *event, void *arg)
{
    (void) handle;
    (void) arg;
    if (!event) {
        return;
    }
    ESP_LOGI(TAG, "MSC event id=%d mount_point=%d", (int) event->id, (int) event->mount_point);
}

static void fill_sdmmc_host_and_slot(sdmmc_host_t *host, sdmmc_slot_config_t *slot_config, int width)
{
    sdmmc_host_t host_default = SDMMC_HOST_DEFAULT();
    sdmmc_slot_config_t slot_default = SDMMC_SLOT_CONFIG_DEFAULT();
    *host = host_default;
    *slot_config = slot_default;
    slot_config->width = width;
    slot_config->clk = WIREHID_SD_CLK_PIN;
    slot_config->cmd = WIREHID_SD_CMD_PIN;
    slot_config->d0 = WIREHID_SD_D0_PIN;
    slot_config->d1 = WIREHID_SD_D1_PIN;
    slot_config->d2 = WIREHID_SD_D2_PIN;
    slot_config->d3 = WIREHID_SD_D3_PIN;
    slot_config->flags |= SDMMC_SLOT_FLAG_INTERNAL_PULLUP;
}

static esp_err_t ensure_dir(const char *path)
{
    struct stat st = {0};
    if (stat(path, &st) == 0) {
        return ESP_OK;
    }
    if (mkdir(path, 0775) == 0 || errno == EEXIST) {
        return ESP_OK;
    }
    return ESP_FAIL;
}

static void write_text_file_if_missing(const char *path, const char *contents)
{
    struct stat st = {0};
    if (stat(path, &st) == 0) {
        return;
    }

    FILE *file = fopen(path, "w");
    if (!file) {
        return;
    }
    fputs(contents, file);
    fclose(file);
}

static esp_err_t init_sdmmc_card_width(int width, sdmmc_card_t **card)
{
    if (!card) {
        return ESP_ERR_INVALID_ARG;
    }

    sdmmc_host_t host;
    sdmmc_slot_config_t slot_config;
    fill_sdmmc_host_and_slot(&host, &slot_config, width);

    sdmmc_card_t *sd_card = calloc(1, sizeof(sdmmc_card_t));
    ESP_RETURN_ON_FALSE(sd_card != NULL, ESP_ERR_NO_MEM, TAG, "sdmmc card alloc failed");

    esp_err_t err = host.init();
    if (err != ESP_OK) {
        free(sd_card);
        return err;
    }

    err = sdmmc_host_init_slot(host.slot, &slot_config);
    if (err != ESP_OK) {
        if (host.flags & SDMMC_HOST_FLAG_DEINIT_ARG) {
            host.deinit_p(host.slot);
        } else {
            host.deinit();
        }
        free(sd_card);
        return err;
    }

    err = sdmmc_card_init(&host, sd_card);
    if (err != ESP_OK) {
        if (host.flags & SDMMC_HOST_FLAG_DEINIT_ARG) {
            host.deinit_p(host.slot);
        } else {
            host.deinit();
        }
        free(sd_card);
        return err;
    }

    *card = sd_card;
    ESP_LOGI(TAG, "SD card initialized in %d-bit mode", width);
    return ESP_OK;
}

static esp_err_t init_sdmmc_card(sdmmc_card_t **card)
{
    esp_err_t err = init_sdmmc_card_width(4, card);
    if (err == ESP_OK) {
        return ESP_OK;
    }

    ESP_LOGW(TAG, "4-bit SD init failed: %s. Retrying in 1-bit mode.", esp_err_to_name(err));
    return init_sdmmc_card_width(1, card);
}

esp_err_t wirehid_storage_mount_runtime_sd(void)
{
    if (s_runtime_sd_ready) {
        return ESP_OK;
    }

    esp_vfs_fat_sdmmc_mount_config_t mount_config = {
        .format_if_mount_failed = false,
        .max_files = 8,
        .allocation_unit_size = 16 * 1024,
        .disk_status_check_enable = false,
        .use_one_fat = false,
    };

    sdmmc_host_t host;
    sdmmc_slot_config_t slot_config;
    fill_sdmmc_host_and_slot(&host, &slot_config, 4);

    esp_err_t err = esp_vfs_fat_sdmmc_mount(WIREHID_STORAGE_MOUNT_PATH, &host, &slot_config, &mount_config, &s_runtime_card);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "4-bit runtime SD mount failed: %s. Retrying in 1-bit mode.", esp_err_to_name(err));
        fill_sdmmc_host_and_slot(&host, &slot_config, 1);
        err = esp_vfs_fat_sdmmc_mount(WIREHID_STORAGE_MOUNT_PATH, &host, &slot_config, &mount_config, &s_runtime_card);
    }
    if (err != ESP_OK) {
        s_runtime_card = NULL;
        return err;
    }

    s_runtime_sd_ready = true;
    if (!s_log_mutex) {
        s_log_mutex = xSemaphoreCreateMutex();
    }
    sdmmc_card_print_info(stdout, s_runtime_card);
    return ESP_OK;
}

void wirehid_storage_unmount_runtime_sd(void)
{
    if (!s_runtime_sd_ready || !s_runtime_card) {
        return;
    }
    esp_vfs_fat_sdcard_unmount(WIREHID_STORAGE_MOUNT_PATH, s_runtime_card);
    s_runtime_card = NULL;
    s_runtime_sd_ready = false;
}

bool wirehid_storage_is_ready(void)
{
    return s_runtime_sd_ready || s_msc_handle != NULL;
}

bool wirehid_storage_is_usb_exposed(void)
{
    return s_usb_exposed;
}

const char *wirehid_storage_log_path(void)
{
    return s_log_file_path;
}

static int log_vprintf_sink(const char *fmt, va_list args)
{
    va_list console_args;
    va_copy(console_args, args);
    int written = s_previous_vprintf ? s_previous_vprintf(fmt, console_args) : vprintf(fmt, console_args);
    va_end(console_args);

    if (!s_runtime_sd_ready || s_usb_exposed || !s_log_queue) {
        return written;
    }

    wirehid_log_entry_t entry = {0};
    va_list file_args;
    va_copy(file_args, args);
    int length = vsnprintf(entry.text, sizeof(entry.text), fmt, file_args);
    va_end(file_args);
    if (length <= 0) {
        return written;
    }
    entry.length = (size_t) ((length < (int) sizeof(entry.text)) ? length : (int) sizeof(entry.text) - 1);

    (void) xQueueSend(s_log_queue, &entry, 0);

    return written;
}

void wirehid_storage_install_log_sink(void)
{
    if (s_log_sink_installed) {
        return;
    }
    if (!s_log_mutex) {
        s_log_mutex = xSemaphoreCreateMutex();
    }
    if (!s_log_queue) {
        s_log_queue = xQueueCreate(WIREHID_LOG_QUEUE_LENGTH, sizeof(wirehid_log_entry_t));
    }
    if (s_log_queue && s_log_task == NULL) {
        xTaskCreate(log_writer_task, "wirehid_log", 4096, NULL, 2, &s_log_task);
    }
    s_previous_vprintf = esp_log_set_vprintf(log_vprintf_sink);
    s_log_sink_installed = true;
}

static void write_example_files(const wirehid_config_t *config)
{
    (void) ensure_dir(WIREHID_STORAGE_MOUNT_PATH "/logs");
    write_text_file_if_missing(
        WIREHID_STORAGE_MOUNT_PATH "/README.txt",
        "WireHID Pocket Dongle S3\n"
        "1. Skopiuj config.json na ten dysk.\n"
        "2. Zrestartuj dongle bez trzymania BOOT.\n"
        "3. Firmware wczyta konfiguracje, zapisze do NVS i usunie config.json.\n"
        "4. Logi runtime znajdziesz w katalogu logs po kolejnym wejsciu w tryb storage.\n"
    );

    char config_example[512];
    snprintf(
        config_example,
        sizeof(config_example),
        "{\n"
        "  \"device_name\": \"%s\",\n"
        "  \"wifi\": {\n"
        "    \"enabled\": true,\n"
        "    \"ssid\": \"%s\",\n"
        "    \"password\": \"%s\",\n"
        "    \"channel\": %u,\n"
        "    \"port\": %u\n"
        "  },\n"
        "  \"bluetooth\": {\n"
        "    \"enabled\": true,\n"
        "    \"name\": \"%s\"\n"
        "  }\n"
        "}\n",
        config ? config->device_name : "WireHID",
        config ? config->wifi_ssid : "WireHID",
        config ? config->wifi_password : "wirehid123",
        config ? config->wifi_channel : 6,
        config ? config->tcp_port : 39891,
        config ? config->ble_name : "WireHID"
    );
    write_text_file_if_missing(WIREHID_STORAGE_MOUNT_PATH "/config.example.json", config_example);
}

esp_err_t wirehid_storage_prepare_runtime_files(const wirehid_config_t *config)
{
    if (!s_runtime_sd_ready) {
        return ESP_ERR_INVALID_STATE;
    }

    (void) ensure_dir(WIREHID_STORAGE_MOUNT_PATH "/logs");
    write_example_files(config);
    return ESP_OK;
}

esp_err_t wirehid_storage_try_apply_config_file(wirehid_config_t *config, bool *applied, char *message, size_t message_size)
{
    if (applied) {
        *applied = false;
    }
    if (!config || !s_runtime_sd_ready) {
        snprintf(message, message_size, "%s", "sd not mounted");
        return ESP_ERR_INVALID_STATE;
    }

    FILE *file = fopen(WIREHID_STORAGE_MOUNT_PATH "/config.json", "r");
    if (!file) {
        snprintf(message, message_size, "%s", "config.json not found");
        return ESP_ERR_NOT_FOUND;
    }

    fseek(file, 0, SEEK_END);
    long length = ftell(file);
    fseek(file, 0, SEEK_SET);
    if (length <= 0 || length > 8192) {
        fclose(file);
        snprintf(message, message_size, "%s", "config.json size is invalid");
        return ESP_ERR_INVALID_SIZE;
    }

    char *buffer = calloc((size_t) length + 1, 1);
    if (!buffer) {
        fclose(file);
        snprintf(message, message_size, "%s", "config buffer alloc failed");
        return ESP_ERR_NO_MEM;
    }

    fread(buffer, 1, (size_t) length, file);
    fclose(file);

    wirehid_config_t next = *config;
    esp_err_t err = wirehid_config_import_json(buffer, &next, message, message_size);
    free(buffer);
    if (err != ESP_OK) {
        FILE *log_file = fopen(WIREHID_STORAGE_MOUNT_PATH "/logs/config-error.log", "a");
        if (log_file) {
            fprintf(log_file, "config import failed: %s\n", message);
            fclose(log_file);
        }
        return err;
    }

    err = wirehid_config_save(&next);
    if (err != ESP_OK) {
        snprintf(message, message_size, "nvs save failed: %s", esp_err_to_name(err));
        return err;
    }

    *config = next;
    remove(WIREHID_STORAGE_MOUNT_PATH "/config.json");
    if (applied) {
        *applied = true;
    }
    snprintf(message, message_size, "%s", "config applied");
    return ESP_OK;
}

esp_err_t wirehid_storage_init_maintenance_usb(const wirehid_config_t *config)
{
    static sdmmc_card_t *card = NULL;
    if (s_msc_handle != NULL) {
        return ESP_OK;
    }

    if (!s_msc_driver_ready) {
        tinyusb_msc_driver_config_t driver_cfg = {
            .callback = storage_usb_event_callback,
            .callback_arg = NULL,
        };
        ESP_RETURN_ON_ERROR(tinyusb_msc_install_driver(&driver_cfg), TAG, "msc driver install failed");
        s_msc_driver_ready = true;
    }

    ESP_RETURN_ON_ERROR(init_sdmmc_card(&card), TAG, "sd init failed");

    tinyusb_msc_storage_config_t storage_cfg = {
        .mount_point = TINYUSB_MSC_STORAGE_MOUNT_APP,
        .medium.card = card,
        .fat_fs = {
            .base_path = WIREHID_STORAGE_MOUNT_PATH,
            .config.max_files = 8,
            .format_flags = 0,
            .do_not_format = false,
        },
    };

    ESP_RETURN_ON_ERROR(tinyusb_msc_new_storage_sdmmc(&storage_cfg, &s_msc_handle), TAG, "msc storage init failed");
    s_runtime_sd_ready = true;
    s_usb_exposed = false;
    write_example_files(config);
    sdmmc_card_print_info(stdout, card);
    ESP_LOGI(TAG, "Maintenance storage ready at %s", WIREHID_STORAGE_MOUNT_PATH);
    return ESP_OK;
}

esp_err_t wirehid_storage_set_usb_exposed(bool exposed)
{
    if (!s_msc_handle) {
        return ESP_ERR_INVALID_STATE;
    }
    ESP_RETURN_ON_ERROR(
        tinyusb_msc_set_storage_mount_point(
            s_msc_handle,
            exposed ? TINYUSB_MSC_STORAGE_MOUNT_USB : TINYUSB_MSC_STORAGE_MOUNT_APP
        ),
        TAG,
        "msc mount switch failed"
    );
    s_usb_exposed = exposed;
    ESP_LOGI(TAG, "MSC storage mount -> %s", exposed ? "USB host" : "firmware app");
    return ESP_OK;
}
