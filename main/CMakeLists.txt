set(MAIN_SRCS
    "app_main.c"
    "bsp_display.c"
    "csi_camera.c"
    "ov02c10/ov02c10.c"
    "sd_recorder.c"
    "video_pipeline.c"
    "vehicle_hooks.c"
)

set(MAIN_REQUIRES
    esp_cam_sensor
    esp_driver_gpio
    esp_driver_i2c
    esp_driver_jpeg
    esp_driver_ppa
    esp_driver_ledc
    esp_driver_sdmmc
    esp_lcd
    esp_mm
    esp_psram
    esp_timer
    esp_video
    fatfs
    nvs_flash
    sdmmc
    usb
    usb_host_uvc
    esp_lcd_jd9165
)

if(CONFIG_NAV_MIRROR_ENABLE)
    list(APPEND MAIN_SRCS
        "nav_wifi.c"
        "nav_stream.c"
        "nav_touch_tx.c"
    )
    list(APPEND MAIN_REQUIRES
        esp_wifi
        esp_wifi_remote
        esp_hosted
        esp_netif
        esp_event
        lwip
    )
endif()

idf_component_register(
    SRCS ${MAIN_SRCS}
    INCLUDE_DIRS
        "."
        "ov02c10"
    REQUIRES ${MAIN_REQUIRES}
)

target_link_libraries(${COMPONENT_LIB} INTERFACE "-u ov02c10_detect")
