#include "wirehid_led.h"

#include <stdbool.h>

#include "driver/gpio.h"
#include "esp_rom_sys.h"


#define WIREHID_LED_DATA_PIN 40
#define WIREHID_LED_CLOCK_PIN 39


static bool s_ready = false;

static void clock_out_byte(uint8_t value)
{
    for (int bit = 7; bit >= 0; --bit) {
        gpio_set_level(WIREHID_LED_CLOCK_PIN, 0);
        gpio_set_level(WIREHID_LED_DATA_PIN, (value >> bit) & 0x01);
        esp_rom_delay_us(1);
        gpio_set_level(WIREHID_LED_CLOCK_PIN, 1);
        esp_rom_delay_us(1);
    }
}

esp_err_t wirehid_led_init(void)
{
    const gpio_config_t config = {
        .pin_bit_mask = (1ULL << WIREHID_LED_DATA_PIN) | (1ULL << WIREHID_LED_CLOCK_PIN),
        .mode = GPIO_MODE_OUTPUT,
        .pull_up_en = GPIO_PULLUP_DISABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type = GPIO_INTR_DISABLE,
    };

    esp_err_t err = gpio_config(&config);
    if (err != ESP_OK) {
        return err;
    }

    s_ready = true;
    wirehid_led_set_rgb(0, 0, 0, 4);
    return ESP_OK;
}

void wirehid_led_set_rgb(uint8_t red, uint8_t green, uint8_t blue, uint8_t brightness)
{
    if (!s_ready) {
        return;
    }

    if (brightness > 31) {
        brightness = 31;
    }
    if (brightness == 0) {
        brightness = 1;
    }

    for (int i = 0; i < 4; ++i) {
        clock_out_byte(0x00);
    }

    clock_out_byte((uint8_t) (0xE0 | brightness));
    clock_out_byte(blue);
    clock_out_byte(green);
    clock_out_byte(red);

    for (int i = 0; i < 4; ++i) {
        clock_out_byte(0xFF);
    }
}

void wirehid_led_boot_animation(void)
{
    static const uint8_t frames[][3] = {
        {255, 32, 32},
        {255, 140, 32},
        {255, 220, 32},
        {64, 255, 64},
        {64, 180, 255},
        {180, 96, 255},
        {255, 32, 120},
        {0, 0, 0},
    };

    for (size_t i = 0; i < sizeof(frames) / sizeof(frames[0]); ++i) {
        wirehid_led_set_rgb(frames[i][0], frames[i][1], frames[i][2], 12);
        esp_rom_delay_us(90000);
    }
}
