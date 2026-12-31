set(embed "")
if(CONFIG_SHED_C6_UPDATE)
    set(embed "${CMAKE_CURRENT_LIST_DIR}/../c6_firmware/build/eh_cp_transport_sdcard.bin")
endif()

idf_component_register(SRCS "main.c" "sdcard.c" "net.c" "c6_update.c" "stress.c"
                            "audio_src.c" "clock.c" "recorder.c" "web.c" "live.c" "ota.c" "ota_confirm.c" "tls.c" "health.c" "enhance.c" "speech.c" "events.c" "crash.c"
                       INCLUDE_DIRS "."
                       REQUIRES fatfs esp_wifi esp_driver_gpio esp_psram nvs_flash esp_timer
                                app_update bootloader_support nvs_flash
                                esp_http_server esp_https_server esp_driver_tsens esp-sr mbedtls mdns esp_driver_i2s esp_rom lwip esp_netif espcoredump
                       EMBED_FILES ${embed}
                       EMBED_TXTFILES "www/index.html"
                       WHOLE_ARCHIVE)

# Speech library 2.6.2 ships its two-microphone neural beamformer for this chip
# (libnn_beamforming.a) but its own build file forgets to link it, so link it here.
# The folder must match the one the library itself picked for this chip revision.
idf_component_get_property(sr_dir espressif__esp-sr COMPONENT_DIR)
if(CONFIG_ESP32P4_SELECTS_REV_LESS_V3)
    set(nnbf_lib "${sr_dir}/lib/esp32p4_less_v3/libnn_beamforming.a")
else()
    set(nnbf_lib "${sr_dir}/lib/esp32p4/libnn_beamforming.a")
endif()
add_prebuilt_library(nn_beamforming "${nnbf_lib}" REQUIRES espressif__esp-sr)
target_link_libraries(${COMPONENT_LIB} PRIVATE nn_beamforming)
