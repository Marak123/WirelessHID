idf_component_register(
    SRCS
        "esp_lcd_st7735.c"
        "wirehid_ble_link.c"
        "wirehid_adb_bridge.c"
        "wirehid_config.c"
        "wirehid_display.c"
        "wirehid_led.c"
        "wirehid_runtime.c"
        "wirehid_storage.c"
    INCLUDE_DIRS "."
    REQUIRES bt cjson console driver esp_driver_gpio esp_driver_ledc esp_driver_sdmmc esp_event esp_lcd esp_netif esp_wifi fatfs nvs_flash sdmmc usb vfs
)
