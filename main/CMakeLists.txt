set(COMPONENT_SRCS
    "main.cpp"
    "startup_entry.c"
    "app_core.cpp"
    "esp_hosted_dma.cpp"
    "wifi_remote_compat.c"
    "boards/board_init.cpp"
    "features/display/jd9365_init.c"
    "features/display/jd9165_panel_init.c"
    "features/display/touch/esp_lcd_touch.c"
    "features/display/touch/esp_lcd_gsl3680.c"
    "features/display/touch/gsl_point_id.c"
    "features/display/touch/esp_lcd_touch_gt911.c"
    "features/display/touch/esp_lcd_jd9365.c"
    "features/display/touch/esp_lcd_jd9165.c"
    "features/synth/PresetPaths.cpp"
    "features/synth/SafeStart.cpp"
    "features/synth/SamplePaths.cpp"
    "features/synth/MemoryDiagnostics.cpp"
    "features/io/i2c_device_registry.cpp"
)

# The touch UI (built at run time from the display resolution) needs LVGL, which is only part of
# the build when APP_ENABLE_LVGL is set. eezstudio/ is the former EEZ Studio layout, kept as a
# reference only - nothing in there is compiled.
if(CONFIG_APP_ENABLE_LVGL)
    list(APPEND COMPONENT_SRCS "features/display/touch_ui.cpp")
endif()

set(COMPONENT_ADD_INCLUDEDIRS
    "."
    "boards"
    "features"
    "features/display/touch"
    "cli"
    "audio/engine"
    "features/synth"
)

# NOTE: REQUIRES is resolved before Kconfig, so it cannot depend on CONFIG_ options
# (unlike SRCS above) -- esp_driver_i2s, espressif__esp_codec_dev and jonlidgard__wm8960 are
# listed unconditionally for that reason. Managed components (idf_component.yml) are NOT
# auto-linked just by being listed there - without an explicit REQUIRES entry here, their
# library never ends up in the final link and every one of their functions comes back as an
# "undefined reference" at link time even though the component itself compiles fine.
idf_component_register(
    SRCS ${COMPONENT_SRCS}
    INCLUDE_DIRS ${COMPONENT_ADD_INCLUDEDIRS}
    REQUIRES tinyusb driver esp_driver_gpio esp_driver_i2c esp_driver_i2s esp_driver_ppa esp_driver_jpeg esp_lcd esp_mm crow_rgb_lcd esp_timer esp_adc esp_driver_gptimer freertos log esp_netif esp_eth fatfs sdmmc esp_wifi nvs_flash bt nimble_central_utils esp_partition app_update mbedtls esp_app_format bootloader_support console spi_flash esp_hw_support lwip esp_http_server dns_server joltwallet__littlefs espressif__esp_codec_dev jonlidgard__wm8960 waveshare__esp_lcd_jd9365_10_1 espressif__cjson tiny_soundfont msfa espressif__led_strip espressif__mdns espcoredump esp_driver_ledc esp_driver_uart
    WHOLE_ARCHIVE
)

# The app starts in startup_entry.c, which empties the instruction cache before ESP-IDF's startup code.
target_link_options(${COMPONENT_LIB} INTERFACE "-Wl,-e,app_start_cpu0")

# lvgl / esp_lvgl_port are excluded from the build when no display pipeline is enabled (root CMakeLists.txt).
idf_component_optional_requires(PUBLIC lvgl__lvgl espressif__esp_lvgl_port)

# The whole audio engine (main/audio/engine/*.h, header-only) is compiled through main.cpp.
# -fno-math-errno lets sqrtf/floorf/fabsf become single FPU instructions instead of libm
# calls (errno is never read here).
# Deliberately NOT -ffast-math: NaN-aware clamps (noderender::clampToRange) rely on IEEE
# comparison semantics. And not -fno-trapping-math: with it GCC turns every !(a < b) into an
# "unordered" compare that saves and restores the FPU status register around the comparison.
set_source_files_properties(main.cpp PROPERTIES COMPILE_OPTIONS "-fno-math-errno")

# Keep dependency task and SDIO buffer policies in project-owned wrappers.
target_link_options(${COMPONENT_LIB} INTERFACE
    "-Wl,--wrap=xTaskCreatePinnedToCore"
    "-Wl,--wrap=xTaskCreateStaticPinnedToCore"
    "-Wl,--wrap=eh_host_port_dma_alloc_aligned"
)
