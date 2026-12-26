#pragma once
#include <atomic>
#include <cstring>

#include "app_core.hpp"
#include "boards/board_config.hpp"
#include "boards/board_init.hpp"
#include "features/io/hardware_settings.hpp"
#include "features/io/i2c_device_scan.hpp"
#include "features/io/i2c_bus_manager.hpp"
#include "esp_log.h"
#include "features/synth/PresetPaths.h"
#include "features/synth/SafeStart.h"

#if defined(CONFIG_APP_ENABLE_WIFI) || defined(CONFIG_APP_ENABLE_ETHERNET)
    #include "esp_event.h"
    #include "esp_netif.h"
    #include "features/net/mdns_name.hpp"
#endif

#if defined(CONFIG_APP_ENABLE_WIFI) || defined(CONFIG_APP_ENABLE_BLUETOOTH)
    #include "esp_hosted.h"
    extern "C" {
    #include "esp_hosted_transport_config.h"  // no C++ guard of its own
    }
#endif

#if defined(CONFIG_APP_ENABLE_LVGL)
    #include "features/display/display_lvgl.hpp"
#endif

#if defined(CONFIG_APP_ENABLE_SSD1306)
    #include "features/display/display_ssd1306.hpp"
#endif

#if defined(CONFIG_APP_ENABLE_WIFI)
    #include "features/wifi/wifi_manager.hpp"
#endif

#if defined(CONFIG_APP_ENABLE_BLUETOOTH)
    #include "features/ble/ble_manager.hpp"
#endif

#if defined(CONFIG_APP_ENABLE_COPROCESSOR_OTA)
    #include "features/hosted/hosted_ota.hpp"
#endif

#if defined(CONFIG_APP_ENABLE_ETHERNET)
    #include "features/ethernet/ethernet_manager.hpp"
#endif

#if defined(CONFIG_APP_ENABLE_USB_HOST)
    #include "features/usb/host/usb_host_manager.hpp"
#endif

#if defined(CONFIG_APP_ENABLE_USB_DEVICE)
    #include "features/usb/device/usb_device_manager.hpp"
#endif

#include "features/midi/midi_router.hpp"
#include "features/system/crash_report.hpp"

#if defined(CONFIG_ONBOARD_AUDIO_ES8311)
    #include "features/audio/es8311_manager.hpp"
#endif

#if defined(CONFIG_APP_ENABLE_AUDIO)
    #include "features/audio/external_audio.hpp"
    #include "features/audio/speaker_manager.hpp"
    #include "features/audio/pdm_mic_manager.hpp"
#endif

#if defined(CONFIG_APP_ENABLE_SYNTH)
    #include "features/synth/synth_manager.hpp"
#if defined(CONFIG_APP_ENABLE_WEBSERVER)
    #include "features/synth/synth_web_api.hpp"
#endif
#endif

#if defined(CONFIG_APP_ENABLE_SDCARD)
    #include "features/sd_card/sd_card_manager.hpp"
#endif

#if defined(CONFIG_APP_ENABLE_WEBSERVER)
    #include "features/web/web_server.hpp"
#endif

#if defined(CONFIG_APP_ENABLE_LITTLEFS)
    #include "features/filesystem/littlefs_manager.hpp"
#endif

#if defined(CONFIG_APP_ENABLE_CLI)
    #include "cli/cli.hpp"
#endif

namespace App {

#if defined(CONFIG_APP_ENABLE_SDCARD)
inline void sd_card_init_task(void*) {
    // Feature::SDCard::init() already logs whatever went wrong (or didn't) at the
    // appropriate level itself -- no need to log again here.
    Feature::SDCard::init();
    vTaskDelete(nullptr);
}
#endif

#if defined(CONFIG_APP_ENABLE_ETHERNET) || defined(CONFIG_APP_ENABLE_WIFI) || defined(CONFIG_APP_ENABLE_BLUETOOTH)
// All network bring-up (Ethernet PHY/EMAC, and Wi-Fi/BLE via the ESP-Hosted co-processor)
// runs here, off the main init task, since none of it needs to finish before the rest of
// App::init() (USB, audio, CLI, ...) proceeds.
inline void network_init_task(void*) {
#if defined(CONFIG_APP_ENABLE_ETHERNET)
    const esp_err_t ethernet_err = Feature::Ethernet::init();
    if (ethernet_err != ESP_OK) {
        ESP_LOGW("MainApp", "Ethernet unavailable: %s", esp_err_to_name(ethernet_err));
    }
#endif

#if defined(CONFIG_APP_ENABLE_WIFI) || defined(CONFIG_APP_ENABLE_BLUETOOTH)
#if !defined(CONFIG_BOARD_CUSTOM_P4)
    // The C6 SDIO pins come from the board header, not from the esp_hosted Kconfig values
    // (CONFIG_ESP_HOSTED_HOST_SDIO_PIN_*), so switching boards in menuconfig cannot leave
    // stale pins behind. Custom boards keep the Kconfig values.
    {
        esp_hosted_sdio_config sdio_cfg = esp_hosted_get_default_sdio_config();
        sdio_cfg.pin_clk.pin   = CurrentBoard::PIN_SDIO_CLK;
        sdio_cfg.pin_cmd.pin   = CurrentBoard::PIN_SDIO_CMD;
        sdio_cfg.pin_d0.pin    = CurrentBoard::PIN_SDIO_D0;
        sdio_cfg.pin_d1.pin    = CurrentBoard::PIN_SDIO_D1;
        sdio_cfg.pin_d2.pin    = CurrentBoard::PIN_SDIO_D2;
        sdio_cfg.pin_d3.pin    = CurrentBoard::PIN_SDIO_D3;
        sdio_cfg.pin_reset.pin = CurrentBoard::HOSTED_RESET_GPIO;
        const esp_err_t sdio_cfg_err = static_cast<esp_err_t>(esp_hosted_sdio_set_config(&sdio_cfg));
        if (sdio_cfg_err != ESP_OK) {
            ESP_LOGW("MainApp", "ESP-Hosted SDIO pin config failed: %s", esp_err_to_name(sdio_cfg_err));
        } else {
            // The esp_hosted "transport[host]" log line still prints the Kconfig values.
            ESP_LOGI("MainApp", "ESP-Hosted SDIO pins from board: CLK=%d CMD=%d D0=%d D1=%d D2=%d D3=%d RESET=%d",
                     sdio_cfg.pin_clk.pin, sdio_cfg.pin_cmd.pin, sdio_cfg.pin_d0.pin, sdio_cfg.pin_d1.pin,
                     sdio_cfg.pin_d2.pin, sdio_cfg.pin_d3.pin, sdio_cfg.pin_reset.pin);
        }
    }
#endif
    const esp_err_t hosted_init_err = static_cast<esp_err_t>(esp_hosted_init());
    if (hosted_init_err != ESP_OK) {
        ESP_LOGW("MainApp", "ESP-Hosted initialization failed: %s", esp_err_to_name(hosted_init_err));
        safestart::markNetwork(false);
        vTaskDelete(nullptr);
        return;
    }

#if defined(CONFIG_APP_ENABLE_BLUETOOTH)
    const esp_err_t ble_err = Feature::BLE::init();
    if (ble_err != ESP_OK) {
        ESP_LOGW("MainApp", "Bluetooth LE unavailable: %s", esp_err_to_name(ble_err));
    }
#else
    // Feature::BLE::init() normally performs this handshake; with BLE off nothing else would
    // reset the C6 and open the SDIO link, so Wi-Fi init would time out.
    if (esp_hosted_connect_to_slave() != 0) {
        ESP_LOGW("MainApp", "ESP-Hosted co-processor link failed");
    }
#endif

#if defined(CONFIG_APP_ENABLE_COPROCESSOR_OTA)
    const esp_err_t coprocessor_ota_err = Feature::Hosted::OTA::update_coprocessor_if_needed();
    if (coprocessor_ota_err != ESP_OK) {
        ESP_LOGW("MainApp", "Co-processor OTA check skipped: %s", esp_err_to_name(coprocessor_ota_err));
    }
#endif

#if defined(CONFIG_APP_ENABLE_WIFI)
    const esp_err_t wifi_err = Feature::WiFi::init();
    if (wifi_err != ESP_OK) {
        ESP_LOGW("MainApp", "Wi-Fi unavailable: %s", esp_err_to_name(wifi_err));
    }
    // The co-processor did not answer: with a preset loaded this restarts once into a safe start.
    safestart::markNetwork(wifi_err == ESP_OK);
#endif
#if defined(CONFIG_APP_ENABLE_LVGL) && defined(CONFIG_APP_DISPLAY_OUTPUT_RGB)
    Feature::LVGL::resync_display();
#endif
#endif

    vTaskDelete(nullptr);
}
#endif

inline void init() {
    constexpr const char* TAG = "MainApp";

    ESP_LOGI(TAG, "===========================================");
    ESP_LOGI(TAG, "Starting Application on Board: %s", CurrentBoard::BOARD_NAME);
    ESP_LOGI(TAG, "===========================================");

    // These two tags are vendored esp_hosted logging (main/idf_component.yml), not this
    // project's code, so their wording can't be trimmed - just dial them down to warnings
    // and errors only.
    esp_log_level_set("eh_init_evt", ESP_LOG_WARN);
    esp_log_level_set("eh_sdio", ESP_LOG_WARN);

#if defined(CONFIG_APP_ENABLE_SDCARD)
    // A card with no (or an unrecognized) FAT filesystem is an expected, routine case
    // here (see Feature::SDCard::init(), which already logs one clean INFO line for it),
    // not a fault -- silence this ESP-IDF component's own warning/error pair for that
    // same mount attempt so it doesn't look like something actually broke.
    esp_log_level_set("vfs_fat_sdmmc", ESP_LOG_NONE);
#endif

    const esp_err_t nvs_err = Board::init_nvs();
    if (nvs_err != ESP_OK) ESP_LOGW(TAG, "NVS unavailable: %s", esp_err_to_name(nvs_err));

    Feature::Crash::init();
    Feature::Midi::load();
    // From here on nothing stops the start: every part that fails is reported (Feature::Hardware::status(), shown in
    // the browser) and the rest carries on. A restart would not repair it, and it would hide the browser as well.
    auto &board_status = Feature::Hardware::status();
    board_status.i2c0 = Board::init();
    if (board_status.i2c0 != ESP_OK) {
        ESP_LOGE(TAG, "I2C0 unavailable (%s): the parts on it stay off", esp_err_to_name(board_status.i2c0));
    }

#if defined(CONFIG_APP_ENABLE_USB_DEVICE)
#if defined(CONFIG_USB_DEV_ENABLE_UAC2)
    constexpr bool kUsbAudio = true; // built for USB audio: the port is always the device
#else
    constexpr bool kUsbAudio = false;
#endif
    if (kUsbAudio || Feature::Midi::computer_port_active()) {
        ESP_LOGI(TAG, "Feature: USB device (TinyUSB) -> Initializing...");
        const esp_err_t usb_err = Feature::USBDevice::init();
        if (usb_err != ESP_OK) ESP_LOGE(TAG, "USB device unavailable: %s", esp_err_to_name(usb_err));
    } else {
        Feature::USBDevice::release_port(); // a crash in MIDI mode leaves it switched
    }
#endif

#if defined(CONFIG_APP_ENABLE_LITTLEFS)
    // Mounted ahead of LVGL so UI code that reads presets/settings during init finds it. (The
    // boot splash no longer lives here - it is /www/static/img/splash.jpg, mounted below.)
    ESP_LOGI(TAG, "Feature: LittleFS enabled -> Initializing...");
    const esp_err_t littlefs_err = Feature::LittleFS::init();
    if (littlefs_err != ESP_OK) {
        ESP_LOGW(TAG, "LittleFS unavailable: %s", esp_err_to_name(littlefs_err));
    }
#endif

#if defined(CONFIG_APP_ENABLE_WEBSERVER) && defined(CONFIG_APP_ENABLE_LVGL)
    // The boot splash is /www/static/img/splash.jpg (display_lvgl.hpp), so the www partition
    // must be mounted before LVGL. Feature::Web::begin() below reuses this mount.
    if (Feature::Web::mount() != ESP_OK) {
        ESP_LOGW(TAG, "www partition unavailable - no boot splash");
    }
#endif

#if defined(CONFIG_APP_ENABLE_LVGL)
    ESP_LOGI(TAG, "Feature: LVGL enabled -> Initializing...");
    const esp_err_t lvgl_err = Feature::LVGL::init();
    board_status.display = lvgl_err;
    if (lvgl_err == ESP_ERR_NOT_FOUND) {
        ESP_LOGW(TAG, "No display connected: running without display and UI tasks");
    } else if (lvgl_err != ESP_OK) {
        ESP_LOGE(TAG, "Display unavailable (%s): running without it", esp_err_to_name(lvgl_err));
    } else {
        board_status.touch = Feature::LVGL::touch_status();
        board_status.backlight = Feature::LVGL::backlight_status();
    }
#endif

#if defined(CONFIG_APP_ENABLE_WIFI) || defined(CONFIG_APP_ENABLE_ETHERNET)
    // esp_netif_init() blocks until the lwip tcpip task is up and its mbox created, and is
    // safe to call redundantly (Feature::WiFi::init()/Feature::Ethernet::init() each call it
    // again and just get ESP_ERR_INVALID_STATE back). Doing it here, synchronously, before
    // network_init_task is even created avoids a race with Feature::Web::init() below: that
    // one runs on this task right after network_init_task is kicked off, and httpd_start()
    // needs a live tcpip task to open its listening socket -- without this, a Web Server
    // enabled on a board with no Ethernet PHY (only Wi-Fi, brought up asynchronously) could
    // call httpd_start() before esp_netif_init() ran on the network task, hitting
    // "assert failed: tcpip_send_msg_wait_sem ... (Invalid mbox)".
    const esp_err_t netif_err = esp_netif_init();
    if (netif_err != ESP_OK && netif_err != ESP_ERR_INVALID_STATE) {
        ESP_LOGW(TAG, "esp_netif_init() failed: %s", esp_err_to_name(netif_err));
    }
    const esp_err_t event_loop_err = esp_event_loop_create_default();
    if (event_loop_err != ESP_OK && event_loop_err != ESP_ERR_INVALID_STATE) {
        ESP_LOGW(TAG, "esp_event_loop_create_default() failed: %s", esp_err_to_name(event_loop_err));
    }
    synth::loadDeviceSettingsFromFs(); // the name; the synth engine loads the rest again
    Feature::Net::init();
#endif

#if defined(CONFIG_APP_ENABLE_SYNTH)
    {
        // Before the network task and the synth engine: both report to it (SafeStart.h).
        char boot_preset[presetpaths::kMaxNameLen] = {};
        presetpaths::readLastMarker(boot_preset, sizeof(boot_preset));
#if defined(CONFIG_APP_ENABLE_LVGL)
        const bool touch_held = Feature::LVGL::touch_pressed();
#else
        const bool touch_held = false;
#endif
        safestart::begin(touch_held, boot_preset);
    }
#endif

    // Add-on hardware from the web UI. A safe start leaves it off, so wrong pins cannot lock the user
    // out - except when only the network was missing, which has nothing to do with the wiring.
    // Nothing in here may stop the boot: the pins are user input.
    {
#if defined(CONFIG_APP_ENABLE_SYNTH)
        const bool use_addons = !safestart::active() || strcmp(safestart::reason(), "network") == 0;
#else
        const bool use_addons = true;
#endif
        Feature::Panel::load();
        Feature::Hardware::load(use_addons);
        const auto &hw = Feature::Hardware::active();
        if (hw.i2c1.enabled) {
            Feature::Hardware::status().i2c1 = Board::init_i2c1(hw.i2c1.sda, hw.i2c1.scl, hw.i2c1.hz);
        }
        if (hw.ads1115 || hw.gp8413) {
            Feature::IO::scan_configured_devices();
            const esp_err_t cv_err = Feature::IO::i2c_bus_manager_init();
            if (cv_err != ESP_OK) ESP_LOGW(TAG, "I2C CV modules unavailable: %s", esp_err_to_name(cv_err));
        }
    }

#if defined(CONFIG_APP_ENABLE_SSD1306)
    const esp_err_t oled_err = Feature::SSD1306::init();
    if (oled_err != ESP_OK) {
        ESP_LOGW(TAG, "SSD1306 unavailable: %s", esp_err_to_name(oled_err));
    }
#endif

#if defined(CONFIG_APP_ENABLE_ETHERNET) || defined(CONFIG_APP_ENABLE_WIFI) || defined(CONFIG_APP_ENABLE_BLUETOOTH)
    ESP_LOGI(TAG, "Feature: Networking enabled -> Starting network init task...");
    if (xTaskCreatePinnedToCore(network_init_task, "network_init", 12288, nullptr, 6, nullptr,
                                 MAIN_CORE) != pdPASS) {
        ESP_LOGW(TAG, "Failed to start network initialization task");
    }
#endif

#if defined(CONFIG_APP_ENABLE_SDCARD)
    ESP_LOGI(TAG, "Feature: SD Card enabled -> Initializing...");
    if (xTaskCreatePinnedToCore(sd_card_init_task, "sd_card_init", 6144, nullptr, 5, nullptr,
                                 MAIN_CORE) != pdPASS) {
        ESP_LOGW(TAG, "Failed to start SD card initialization task");
    }
#endif

#if defined(CONFIG_APP_ENABLE_WEBSERVER)
    ESP_LOGI(TAG, "Feature: Web Server enabled -> Initializing...");
    const esp_err_t web_err = Feature::Web::begin();
    if (web_err != ESP_OK) {
        ESP_LOGW(TAG, "Web server unavailable: %s", esp_err_to_name(web_err));
    } else {
#if defined(CONFIG_APP_ENABLE_SYNTH)
        // Registers the synth engine's WS + REST routes on Feature::Web's server. Must run
        // between begin() and register_catch_all() - see both their comments.
        Feature::Synth::register_web_routes();
#endif
        Feature::Web::register_catch_all();
    }
#endif

#if defined(CONFIG_APP_ENABLE_USB_HOST)
    ESP_LOGI(TAG, "Feature: TinyUSB Host enabled -> Initializing...");
    board_status.usb_host = Feature::USBHost::init();
    if (board_status.usb_host != ESP_OK) {
        ESP_LOGE(TAG, "USB host unavailable: %s", esp_err_to_name(board_status.usb_host));
    }
#endif

#if defined(CONFIG_ONBOARD_AUDIO_ES8311)
    ESP_LOGI(TAG, "Feature: ES8311 Audio Codec enabled -> Initializing...");
    const esp_err_t audio_err = Feature::Audio::ES8311::init();
    board_status.onboard_codec = audio_err;
    if (audio_err != ESP_OK) {
        ESP_LOGW(TAG, "Audio codec unavailable: %s", esp_err_to_name(audio_err));
    }
#endif

#if defined(CONFIG_APP_ENABLE_AUDIO)
    {
        // Each init() returns ESP_ERR_NOT_SUPPORTED right away when its device is switched off.
        auto &status = Feature::Hardware::status();
        const auto report = [](const char *name, esp_err_t err) {
            if (err != ESP_OK && err != ESP_ERR_NOT_SUPPORTED) {
                ESP_LOGW("MainApp", "%s unavailable: %s", name, esp_err_to_name(err));
            }
            return err;
        };
        status.speaker = report("Onboard speaker", Feature::Audio::Speaker::init());
        status.pdm_mic = report("PDM microphone", Feature::Audio::PdmMic::init());
        // After the two above: they tune the shared APLL to the frequency every device can divide down.
        status.audio_chip = report("Audio chip", Feature::Audio::External::init());
    }
#endif

#if defined(CONFIG_APP_ENABLE_SYNTH)
    if (Feature::Midi::init() != ESP_OK) ESP_LOGE(TAG, "MIDI output unavailable");
    {
        // MIDI sockets wired by the user (add-on hardware; off in a safe start). NOT_SUPPORTED = switched off.
        const auto &sockets = Feature::Hardware::active().uart_midi;
        auto &status = Feature::Hardware::status();
        status.uart_midi = sockets.enabled ? Feature::Midi::Uart::init(sockets.rx, sockets.tx) : ESP_ERR_NOT_SUPPORTED;
        if (sockets.enabled && status.uart_midi != ESP_OK) {
            ESP_LOGW(TAG, "MIDI sockets unavailable: %s", esp_err_to_name(status.uart_midi));
        }
    }
    // After the onboard codec(s) above (an open ES8311 handle and/or raw I2S TX
    // handles) and LittleFS earlier (needs /littlefs mounted for presets/samples/soundfonts).
    ESP_LOGI(TAG, "Feature: Synth Engine enabled -> Initializing...");
    const esp_err_t synth_err = Feature::Synth::init();
    if (synth_err != ESP_OK) {
        ESP_LOGW(TAG, "Synth engine unavailable: %s", esp_err_to_name(synth_err));
    } else if (!Feature::Hardware::skipped()) { // a safe start leaves everything wired by the user alone
        Feature::Panel::init();
    }
#endif

#if defined(CONFIG_APP_ENABLE_CLI)
    ESP_LOGI(TAG, "Feature: CLI enabled -> Initializing...");
    board_status.console = ESP_OK;
#if defined(CONFIG_APP_ENABLE_USB_DEVICE) && defined(CONFIG_USB_DEV_ENABLE_CDC)
    if (tud_inited())
        Feature::USBDevice::Console::on_first_terminal([] { Feature::CLI::init(); });
    else
#endif
    board_status.console = Feature::CLI::init();
    if (board_status.console != ESP_OK) {
        ESP_LOGE(TAG, "Console unavailable: %s", esp_err_to_name(board_status.console));
    }
#endif

#if defined(CONFIG_APP_ENABLE_LVGL)
    Feature::LVGL::finish_startup_screen();
#endif
#if defined(CONFIG_APP_ENABLE_SSD1306)
    Feature::SSD1306::finish_startup_screen();
#endif

    ESP_LOGI(TAG, "Application initialization complete. Running main loop...");
}

} // namespace App
