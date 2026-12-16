set(embed "")
if(CONFIG_SHED_C6_UPDATE)
    set(embed "${CMAKE_CURRENT_LIST_DIR}/../c6_firmware/build/eh_cp_transport_sdcard.bin")
endif()

idf_component_register(SRCS "main.c" "sdcard.c" "net.c" "c6_update.c" "stress.c"
                            "audio_src.c" "clock.c" "recorder.c" "web.c" "live.c" "ota.c" "tls.c" "health.c"
                       INCLUDE_DIRS "."
                       REQUIRES fatfs esp_wifi esp_driver_gpio esp_psram nvs_flash esp_timer
                                app_update bootloader_support nvs_flash
                                esp_http_server esp_https_server esp_driver_tsens mbedtls mdns esp_driver_i2s esp_rom lwip esp_netif
                       EMBED_FILES ${embed}
                       EMBED_TXTFILES "www/index.html"
                       WHOLE_ARCHIVE)
