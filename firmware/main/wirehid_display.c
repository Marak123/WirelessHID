#include "wirehid_display.h"

#include <stdio.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#include "driver/gpio.h"
#include "driver/ledc.h"
#include "driver/spi_master.h"
#include "esp_check.h"
#include "esp_heap_caps.h"
#include "esp_lcd_panel_io.h"
#include "esp_lcd_panel_ops.h"
#include "esp_lcd_panel_vendor.h"
#include "esp_log.h"
#include "esp_lcd_st7735.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"


#define WIREHID_LCD_HOST SPI2_HOST
// Seller schematic for Pocket-Dongle-S3 0.96" ST7735S:
// MOSI=GPIO11, SCLK=GPIO10, CS=GPIO12, DC=GPIO13, RST=GPIO14, LEDK=GPIO38.
#define WIREHID_LCD_PIN_MOSI 11
#define WIREHID_LCD_PIN_CLK 10
#define WIREHID_LCD_PIN_CS 12
#define WIREHID_LCD_PIN_DC 13
#define WIREHID_LCD_PIN_RST 14
#define WIREHID_LCD_PIN_BCKL 38

#define WIREHID_LCD_WIDTH 160
#define WIREHID_LCD_HEIGHT 80
#define WIREHID_LCD_BACKLIGHT_FREQ_HZ 1000
#define WIREHID_LCD_BACKLIGHT_DUTY_MAX 255
#define WIREHID_LCD_BACKLIGHT_TIMER LEDC_TIMER_3
#define WIREHID_LCD_BACKLIGHT_MODE LEDC_LOW_SPEED_MODE
#define WIREHID_LCD_BACKLIGHT_CHANNEL LEDC_CHANNEL_3

static const char *TAG = "wirehid_display";

static esp_lcd_panel_handle_t s_panel = NULL;
static esp_lcd_panel_io_handle_t s_io = NULL;
static uint16_t *s_framebuffer = NULL;
static bool s_ready = false;

static esp_err_t set_backlight_level(uint32_t duty)
{
    ESP_RETURN_ON_ERROR(
        ledc_set_duty(WIREHID_LCD_BACKLIGHT_MODE, WIREHID_LCD_BACKLIGHT_CHANNEL, duty),
        TAG,
        "backlight duty failed"
    );
    ESP_RETURN_ON_ERROR(
        ledc_update_duty(WIREHID_LCD_BACKLIGHT_MODE, WIREHID_LCD_BACKLIGHT_CHANNEL),
        TAG,
        "backlight update failed"
    );
    return ESP_OK;
}

static esp_err_t init_backlight_pwm(void)
{
    const gpio_config_t off_config = {
        .pin_bit_mask = 1ULL << WIREHID_LCD_PIN_BCKL,
        .mode = GPIO_MODE_OUTPUT,
        .pull_up_en = GPIO_PULLUP_DISABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type = GPIO_INTR_DISABLE,
    };
    ESP_RETURN_ON_ERROR(gpio_config(&off_config), TAG, "backlight gpio init failed");
    ESP_RETURN_ON_ERROR(gpio_set_level(WIREHID_LCD_PIN_BCKL, 1), TAG, "backlight precharge failed");

    const ledc_timer_config_t timer_config = {
        .speed_mode = WIREHID_LCD_BACKLIGHT_MODE,
        .timer_num = WIREHID_LCD_BACKLIGHT_TIMER,
        .duty_resolution = LEDC_TIMER_8_BIT,
        .freq_hz = WIREHID_LCD_BACKLIGHT_FREQ_HZ,
        .clk_cfg = LEDC_AUTO_CLK,
    };
    ESP_RETURN_ON_ERROR(ledc_timer_config(&timer_config), TAG, "backlight timer init failed");

    const ledc_channel_config_t channel_config = {
        .gpio_num = WIREHID_LCD_PIN_BCKL,
        .speed_mode = WIREHID_LCD_BACKLIGHT_MODE,
        .channel = WIREHID_LCD_BACKLIGHT_CHANNEL,
        .intr_type = LEDC_INTR_DISABLE,
        .timer_sel = WIREHID_LCD_BACKLIGHT_TIMER,
        .duty = WIREHID_LCD_BACKLIGHT_DUTY_MAX,
        .hpoint = 0,
        .sleep_mode = LEDC_SLEEP_MODE_NO_ALIVE_NO_PD,
        .flags.output_invert = 0,
    };
    ESP_RETURN_ON_ERROR(ledc_channel_config(&channel_config), TAG, "backlight channel init failed");
    return ESP_OK;
}

static const uint8_t font8x8_basic[96][8] = {
    {0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00},{0x18,0x3C,0x3C,0x18,0x18,0x00,0x18,0x00},
    {0x36,0x36,0x24,0x00,0x00,0x00,0x00,0x00},{0x36,0x36,0x7F,0x36,0x7F,0x36,0x36,0x00},
    {0x18,0x3E,0x03,0x1E,0x30,0x1F,0x18,0x00},{0x00,0x63,0x33,0x18,0x0C,0x66,0x63,0x00},
    {0x1C,0x36,0x1C,0x6E,0x3B,0x33,0x6E,0x00},{0x06,0x06,0x03,0x00,0x00,0x00,0x00,0x00},
    {0x18,0x0C,0x06,0x06,0x06,0x0C,0x18,0x00},{0x06,0x0C,0x18,0x18,0x18,0x0C,0x06,0x00},
    {0x00,0x66,0x3C,0x7E,0x3C,0x66,0x00,0x00},{0x00,0x0C,0x0C,0x3F,0x0C,0x0C,0x00,0x00},
    {0x00,0x00,0x00,0x00,0x0C,0x0C,0x06,0x00},{0x00,0x00,0x00,0x3F,0x00,0x00,0x00,0x00},
    {0x00,0x00,0x00,0x00,0x0C,0x0C,0x00,0x00},{0x60,0x30,0x18,0x0C,0x06,0x03,0x01,0x00},
    {0x3E,0x63,0x73,0x7B,0x6F,0x67,0x3E,0x00},{0x0C,0x0E,0x0C,0x0C,0x0C,0x0C,0x3F,0x00},
    {0x1E,0x33,0x30,0x1C,0x06,0x33,0x3F,0x00},{0x1E,0x33,0x30,0x1C,0x30,0x33,0x1E,0x00},
    {0x38,0x3C,0x36,0x33,0x7F,0x30,0x78,0x00},{0x3F,0x03,0x1F,0x30,0x30,0x33,0x1E,0x00},
    {0x1C,0x06,0x03,0x1F,0x33,0x33,0x1E,0x00},{0x3F,0x33,0x30,0x18,0x0C,0x0C,0x0C,0x00},
    {0x1E,0x33,0x33,0x1E,0x33,0x33,0x1E,0x00},{0x1E,0x33,0x33,0x3E,0x30,0x18,0x0E,0x00},
    {0x00,0x0C,0x0C,0x00,0x0C,0x0C,0x00,0x00},{0x00,0x0C,0x0C,0x00,0x0C,0x0C,0x06,0x00},
    {0x18,0x0C,0x06,0x03,0x06,0x0C,0x18,0x00},{0x00,0x00,0x3F,0x00,0x3F,0x00,0x00,0x00},
    {0x06,0x0C,0x18,0x30,0x18,0x0C,0x06,0x00},{0x1E,0x33,0x30,0x18,0x0C,0x00,0x0C,0x00},
    {0x3E,0x63,0x7B,0x7B,0x7B,0x03,0x1E,0x00},{0x0C,0x1E,0x33,0x33,0x3F,0x33,0x33,0x00},
    {0x3F,0x66,0x66,0x3E,0x66,0x66,0x3F,0x00},{0x3C,0x66,0x03,0x03,0x03,0x66,0x3C,0x00},
    {0x1F,0x36,0x66,0x66,0x66,0x36,0x1F,0x00},{0x7F,0x46,0x16,0x1E,0x16,0x46,0x7F,0x00},
    {0x7F,0x46,0x16,0x1E,0x16,0x06,0x0F,0x00},{0x3C,0x66,0x03,0x03,0x73,0x66,0x7C,0x00},
    {0x33,0x33,0x33,0x3F,0x33,0x33,0x33,0x00},{0x1E,0x0C,0x0C,0x0C,0x0C,0x0C,0x1E,0x00},
    {0x78,0x30,0x30,0x30,0x33,0x33,0x1E,0x00},{0x67,0x66,0x36,0x1E,0x36,0x66,0x67,0x00},
    {0x0F,0x06,0x06,0x06,0x46,0x66,0x7F,0x00},{0x63,0x77,0x7F,0x7F,0x6B,0x63,0x63,0x00},
    {0x63,0x67,0x6F,0x7B,0x73,0x63,0x63,0x00},{0x1C,0x36,0x63,0x63,0x63,0x36,0x1C,0x00},
    {0x3F,0x66,0x66,0x3E,0x06,0x06,0x0F,0x00},{0x1E,0x33,0x33,0x33,0x3B,0x1E,0x38,0x00},
    {0x3F,0x66,0x66,0x3E,0x36,0x66,0x67,0x00},{0x1E,0x33,0x07,0x0E,0x38,0x33,0x1E,0x00},
    {0x3F,0x2D,0x0C,0x0C,0x0C,0x0C,0x1E,0x00},{0x33,0x33,0x33,0x33,0x33,0x33,0x3F,0x00},
    {0x33,0x33,0x33,0x33,0x33,0x1E,0x0C,0x00},{0x63,0x63,0x63,0x6B,0x7F,0x77,0x63,0x00},
    {0x63,0x63,0x36,0x1C,0x1C,0x36,0x63,0x00},{0x33,0x33,0x33,0x1E,0x0C,0x0C,0x1E,0x00},
    {0x7F,0x63,0x31,0x18,0x4C,0x66,0x7F,0x00},{0x1E,0x06,0x06,0x06,0x06,0x06,0x1E,0x00},
    {0x03,0x06,0x0C,0x18,0x30,0x60,0x40,0x00},{0x1E,0x18,0x18,0x18,0x18,0x18,0x1E,0x00},
    {0x08,0x1C,0x36,0x63,0x00,0x00,0x00,0x00},{0x00,0x00,0x00,0x00,0x00,0x00,0x00,0xFF},
    {0x0C,0x0C,0x18,0x00,0x00,0x00,0x00,0x00},{0x00,0x00,0x1E,0x30,0x3E,0x33,0x6E,0x00},
    {0x07,0x06,0x06,0x3E,0x66,0x66,0x3B,0x00},{0x00,0x00,0x1E,0x33,0x03,0x33,0x1E,0x00},
    {0x38,0x30,0x30,0x3E,0x33,0x33,0x6E,0x00},{0x00,0x00,0x1E,0x33,0x3F,0x03,0x1E,0x00},
    {0x1C,0x36,0x06,0x0F,0x06,0x06,0x0F,0x00},{0x00,0x00,0x6E,0x33,0x33,0x3E,0x30,0x1F},
    {0x07,0x06,0x36,0x6E,0x66,0x66,0x67,0x00},{0x0C,0x00,0x0E,0x0C,0x0C,0x0C,0x1E,0x00},
    {0x30,0x00,0x30,0x30,0x30,0x33,0x33,0x1E},{0x07,0x06,0x66,0x36,0x1E,0x36,0x67,0x00},
    {0x0E,0x0C,0x0C,0x0C,0x0C,0x0C,0x1E,0x00},{0x00,0x00,0x33,0x7F,0x7F,0x6B,0x63,0x00},
    {0x00,0x00,0x1F,0x33,0x33,0x33,0x33,0x00},{0x00,0x00,0x1E,0x33,0x33,0x33,0x1E,0x00},
    {0x00,0x00,0x3B,0x66,0x66,0x3E,0x06,0x0F},{0x00,0x00,0x6E,0x33,0x33,0x3E,0x30,0x78},
    {0x00,0x00,0x3B,0x6E,0x66,0x06,0x0F,0x00},{0x00,0x00,0x3E,0x03,0x1E,0x30,0x1F,0x00},
    {0x08,0x0C,0x3E,0x0C,0x0C,0x2C,0x18,0x00},{0x00,0x00,0x33,0x33,0x33,0x33,0x6E,0x00},
    {0x00,0x00,0x33,0x33,0x33,0x1E,0x0C,0x00},{0x00,0x00,0x63,0x63,0x6B,0x7F,0x36,0x00},
    {0x00,0x00,0x63,0x36,0x1C,0x36,0x63,0x00},{0x00,0x00,0x33,0x33,0x33,0x3E,0x30,0x1F},
    {0x00,0x00,0x3F,0x19,0x0C,0x26,0x3F,0x00},{0x38,0x0C,0x0C,0x07,0x0C,0x0C,0x38,0x00},
    {0x18,0x18,0x18,0x00,0x18,0x18,0x18,0x00},{0x07,0x0C,0x0C,0x38,0x0C,0x0C,0x07,0x00},
    {0x6E,0x3B,0x00,0x00,0x00,0x00,0x00,0x00},{0x00,0x08,0x1C,0x36,0x63,0x63,0x7F,0x00},
};

static inline uint16_t rgb565(uint8_t r, uint8_t g, uint8_t b)
{
    return (uint16_t)(((r & 0xF8) << 8) | ((g & 0xFC) << 3) | (b >> 3));
}

static void draw_pixel(int x, int y, uint16_t color)
{
    if (!s_framebuffer || x < 0 || x >= WIREHID_LCD_WIDTH || y < 0 || y >= WIREHID_LCD_HEIGHT) {
        return;
    }
    s_framebuffer[(y * WIREHID_LCD_WIDTH) + x] = color;
}

static void fill_rect(int x, int y, int width, int height, uint16_t color)
{
    if (!s_framebuffer) {
        return;
    }

    if (x < 0) {
        width += x;
        x = 0;
    }
    if (y < 0) {
        height += y;
        y = 0;
    }
    if (x + width > WIREHID_LCD_WIDTH) {
        width = WIREHID_LCD_WIDTH - x;
    }
    if (y + height > WIREHID_LCD_HEIGHT) {
        height = WIREHID_LCD_HEIGHT - y;
    }
    if (width <= 0 || height <= 0) {
        return;
    }

    for (int row = y; row < y + height; ++row) {
        uint16_t *dst = s_framebuffer + (row * WIREHID_LCD_WIDTH) + x;
        for (int col = 0; col < width; ++col) {
            dst[col] = color;
        }
    }
}

static void clear_screen(uint16_t color)
{
    fill_rect(0, 0, WIREHID_LCD_WIDTH, WIREHID_LCD_HEIGHT, color);
}

static void draw_char(int x, int y, char ch, uint16_t fg, uint16_t bg)
{
    if (ch < 32 || ch > 127) {
        ch = '?';
    }
    const uint8_t *glyph = font8x8_basic[(int) ch - 32];
    for (int row = 0; row < 8; ++row) {
        uint8_t bits = glyph[row];
        for (int col = 0; col < 8; ++col) {
            draw_pixel(x + col, y + row, (bits & (1U << col)) ? fg : bg);
        }
    }
}

static void draw_text(int x, int y, const char *text, uint16_t fg, uint16_t bg)
{
    if (!text) {
        return;
    }
    for (int i = 0; text[i] != '\0'; ++i) {
        draw_char(x + (i * 8), y, text[i], fg, bg);
    }
}

static void draw_text_trimmed(int x, int y, const char *text, uint16_t fg, uint16_t bg, size_t max_chars)
{
    char buffer[32];
    if (!text || max_chars == 0) {
        return;
    }
    snprintf(buffer, sizeof(buffer), "%s", text);
    if (strlen(buffer) > max_chars) {
        buffer[max_chars - 1] = '~';
        buffer[max_chars] = '\0';
    }
    draw_text(x, y, buffer, fg, bg);
}

static void draw_linef(int x, int y, uint16_t fg, uint16_t bg, const char *fmt, ...)
{
    char buffer[32];
    va_list args;
    va_start(args, fmt);
    vsnprintf(buffer, sizeof(buffer), fmt, args);
    va_end(args);
    draw_text_trimmed(x, y, buffer, fg, bg, 19);
}

static void present_framebuffer(void)
{
    if (s_ready && s_panel && s_framebuffer) {
        esp_lcd_panel_draw_bitmap(s_panel, 0, 0, WIREHID_LCD_WIDTH, WIREHID_LCD_HEIGHT, s_framebuffer);
    }
}

esp_err_t wirehid_display_init(void)
{
    ESP_RETURN_ON_ERROR(init_backlight_pwm(), TAG, "backlight init failed");

    spi_bus_config_t bus_config = ST7735_PANEL_BUS_SPI_CONFIG(
        WIREHID_LCD_PIN_CLK,
        WIREHID_LCD_PIN_MOSI,
        WIREHID_LCD_WIDTH * WIREHID_LCD_HEIGHT * sizeof(uint16_t)
    );
    ESP_RETURN_ON_ERROR(spi_bus_initialize(WIREHID_LCD_HOST, &bus_config, SPI_DMA_CH_AUTO), TAG, "spi init failed");

    esp_lcd_panel_io_spi_config_t io_config = ST7735_PANEL_IO_SPI_CONFIG(
        WIREHID_LCD_PIN_CS,
        WIREHID_LCD_PIN_DC,
        NULL,
        NULL
    );
    ESP_RETURN_ON_ERROR(
        esp_lcd_new_panel_io_spi((esp_lcd_spi_bus_handle_t) WIREHID_LCD_HOST, &io_config, &s_io),
        TAG,
        "panel io init failed"
    );

    esp_lcd_panel_dev_config_t panel_config = {
        .reset_gpio_num = WIREHID_LCD_PIN_RST,
        .rgb_ele_order = LCD_RGB_ELEMENT_ORDER_BGR,
        .data_endian = LCD_RGB_DATA_ENDIAN_LITTLE,
        .bits_per_pixel = 16,
    };
    ESP_RETURN_ON_ERROR(esp_lcd_new_panel_st7735(s_io, &panel_config, &s_panel), TAG, "panel create failed");
    ESP_RETURN_ON_ERROR(esp_lcd_panel_reset(s_panel), TAG, "panel reset failed");
    ESP_RETURN_ON_ERROR(esp_lcd_panel_init(s_panel), TAG, "panel init failed");
    ESP_RETURN_ON_ERROR(esp_lcd_panel_invert_color(s_panel, true), TAG, "panel invert failed");
    ESP_RETURN_ON_ERROR(esp_lcd_panel_set_gap(s_panel, 1, 26), TAG, "panel gap failed");
    ESP_RETURN_ON_ERROR(esp_lcd_panel_swap_xy(s_panel, true), TAG, "panel swap failed");
    ESP_RETURN_ON_ERROR(esp_lcd_panel_mirror(s_panel, false, true), TAG, "panel mirror failed");
    ESP_RETURN_ON_ERROR(esp_lcd_panel_disp_on_off(s_panel, true), TAG, "panel on failed");

    s_framebuffer = heap_caps_calloc(WIREHID_LCD_WIDTH * WIREHID_LCD_HEIGHT, sizeof(uint16_t), MALLOC_CAP_DMA | MALLOC_CAP_INTERNAL);
    if (!s_framebuffer) {
        return ESP_ERR_NO_MEM;
    }

    s_ready = true;
    clear_screen(rgb565(10, 14, 18));
    ESP_RETURN_ON_ERROR(set_backlight_level(0), TAG, "backlight enable failed");
    present_framebuffer();
    ESP_LOGI(TAG, "Display ready.");
    return ESP_OK;
}

void wirehid_display_show_message(const char *title, const char *line1, const char *line2, bool warning)
{
    if (!s_ready || !s_panel || !s_framebuffer) {
        return;
    }

    const uint16_t background = rgb565(10, 14, 18);
    const uint16_t accent = warning ? rgb565(210, 56, 56) : rgb565(28, 124, 204);
    const uint16_t white = rgb565(245, 246, 247);
    const uint16_t faint = rgb565(180, 188, 196);

    clear_screen(background);
    fill_rect(0, 0, WIREHID_LCD_WIDTH, 12, accent);
    draw_text(8, 2, title ? title : "WIREHID", white, accent);
    if (line1) {
        draw_text(8, 26, line1, white, background);
    }
    if (line2) {
        draw_text(8, 42, line2, faint, background);
    }
    present_framebuffer();
}

void wirehid_display_boot_animation(const char *title, const char *subtitle)
{
    if (!s_ready || !s_panel || !s_framebuffer) {
        return;
    }

    const uint16_t background = rgb565(10, 14, 18);
    const uint16_t white = rgb565(245, 246, 247);
    const uint16_t faint = rgb565(180, 188, 196);
    const uint16_t accents[] = {
        rgb565(210, 56, 56),
        rgb565(225, 167, 44),
        rgb565(54, 179, 126),
        rgb565(72, 183, 220),
        rgb565(180, 96, 255),
    };

    for (int frame = 0; frame < 10; ++frame) {
        uint16_t accent = accents[frame % (sizeof(accents) / sizeof(accents[0]))];
        clear_screen(background);
        fill_rect(0, 0, WIREHID_LCD_WIDTH, 12, accent);
        draw_text(8, 2, title ? title : "WIREHID", white, accent);
        fill_rect(10, 56, 140, 10, rgb565(28, 34, 40));
        fill_rect(10, 56, 14 * (frame + 1), 10, accent);
        draw_text(8, 24, subtitle ? subtitle : "Pocket Dongle S3", white, background);
        draw_text(8, 40, "initializing...", faint, background);
        present_framebuffer();
        vTaskDelay(pdMS_TO_TICKS(55));
    }
}

void wirehid_display_render(const wirehid_display_status_t *status)
{
    if (!s_ready || !s_panel || !s_framebuffer || !status) {
        return;
    }

    const uint16_t background = rgb565(10, 14, 18);
    const uint16_t white = rgb565(245, 246, 247);
    const uint16_t red = rgb565(210, 56, 56);
    const uint16_t green = rgb565(54, 179, 126);
    const uint16_t amber = rgb565(225, 167, 44);
    const uint16_t cyan = rgb565(72, 183, 220);
    const uint16_t blue = rgb565(42, 92, 196);
    const uint16_t faint = rgb565(180, 188, 196);
    const uint16_t panel = status->session_stale ? red :
        (status->maintenance_mode ? blue :
            (status->active_transport == WIREHID_DISPLAY_TRANSPORT_TCP ? green :
                (status->active_transport == WIREHID_DISPLAY_TRANSPORT_BLE ? cyan : rgb565(88, 36, 108))));

    clear_screen(background);
    fill_rect(0, 0, WIREHID_LCD_WIDTH, 10, panel);
    draw_text_trimmed(4, 1, status->maintenance_mode ? "WIREHID MAINT" : (status->adb_mode ? "WIREHID ADB" : status->device_name), white, panel, 18);

    if (status->maintenance_mode) {
        draw_linef(0, 12, white, background, "USB %s", status->usb_mode[0] ? status->usb_mode : "MSC+CDC");
        draw_linef(0, 20, status->sd_ready ? green : red, background, "SD %s", status->sd_ready ? "READY" : "ERROR");
        draw_linef(
            0,
            28,
            status->usb_storage_exposed ? green : amber,
            background,
            "DISK %s",
            status->usb_storage_exposed ? "EXPOSED" : "APP"
        );
        draw_linef(0, 36, faint, background, "FILES config + logs");
        draw_linef(0, 44, faint, background, "BOOT normal start");
        draw_linef(0, 60, white, background, "EVT %s", status->last_event[0] ? status->last_event : "-");
        present_framebuffer();
        return;
    }

    if (status->adb_mode) {
        draw_linef(
            0,
            12,
            status->adb_usb_host_ready ? green : amber,
            background,
            "USBH %s",
            status->adb_usb_host_ready ? "READY" : "START"
        );
        draw_linef(
            0,
            20,
            status->adb_phone_connected ? green : amber,
            background,
            "PHONE %s",
            status->adb_phone_connected ? "SEEN" : "WAIT"
        );
        draw_linef(
            0,
            28,
            status->adb_interface_ready ? green : red,
            background,
            "ADB %s",
            status->adb_interface_ready ? "IFACE" : "MISSING"
        );
        draw_linef(
            0,
            36,
            status->wifi_ready ? blue : red,
            background,
            "WIFI %s %u",
            status->wifi_ready ? (status->wifi_hidden ? "HIDDEN" : "AP") : "OFF",
            (unsigned int) status->adb_tcp_port
        );
        draw_linef(
            0,
            44,
            status->adb_client_connected ? cyan : amber,
            background,
            "PROXY %s",
            status->adb_client_connected ? "LINK" : "WAIT"
        );
        draw_linef(0, 52, faint, background, "RX %luK TX %luK", (unsigned long) status->adb_rx_kb, (unsigned long) status->adb_tx_kb);
        draw_linef(0, 60, status->sd_ready ? green : amber, background, "SD %s", status->sd_ready ? "LOG" : "NOLOG");
        draw_linef(0, 68, white, background, "EVT %s", status->last_event[0] ? status->last_event : "-");
        present_framebuffer();
        return;
    }

    const char *link_text = status->active_transport == WIREHID_DISPLAY_TRANSPORT_BLE ? "BLE LIVE" :
        (status->active_transport == WIREHID_DISPLAY_TRANSPORT_TCP ? "TCP LIVE" :
            (status->session_stale ? "SESSION STALE" : "WAITING"));
    draw_linef(0, 12, status->session_stale ? red : white, background, "LINK %s", link_text);
    draw_linef(0, 20, white, background, "PEER %s", status->peer[0] ? status->peer : "-");
    draw_linef(
        0,
        28,
        status->ble_connected ? cyan : (status->ble_advertising ? amber : red),
        background,
        "BLE %s",
        status->ble_connected ? (status->ble_notify_enabled ? "READY" : "LINK") :
            (status->ble_advertising ? "ADVERT" : "OFF")
    );
    draw_linef(
        0,
        36,
        status->wifi_ready ? blue : red,
        background,
        "WIFI %s %u",
        status->wifi_ready ? (status->wifi_hidden ? "HIDDEN" : "AP") : "OFF",
        (unsigned int) status->tcp_port
    );
    draw_linef(0, 44, status->wifi_ready ? faint : red, background, "STA %d", status->wifi_clients);
    draw_linef(0, 52, status->sd_ready ? green : red, background, "SD %s", status->sd_ready ? "LOGGING" : "MISSING");
    draw_linef(
        0,
        60,
        status->usb_mounted ? green : amber,
        background,
        "USB %s",
        status->usb_mode[0] ? status->usb_mode : "INIT"
    );
    draw_linef(0, 68, white, background, "EVT %s", status->last_event[0] ? status->last_event : "-");

    present_framebuffer();
}
