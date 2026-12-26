#pragma once

#include "app_core.hpp"
#include "features/midi/midi_router.hpp"
#include "esp_timer.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include <atomic>

#if defined(CONFIG_APP_ENABLE_USB_HOST) && defined(CONFIG_USB_HOST_CLASS_HID)
    #include "features/usb/host/usb_hid_keyboard.hpp"
    #include "features/usb/host/usb_hid_mouse.hpp"
#endif

// LVGL's mouse cursor and keyboard/group input need feeding from whichever HID
// transport(s) are enabled -- USB, BLE, or both.
#if defined(CONFIG_APP_ENABLE_LVGL) && \
    ((defined(CONFIG_APP_ENABLE_USB_HOST) && defined(CONFIG_USB_HOST_CLASS_HID)) || \
     (defined(CONFIG_APP_ENABLE_BLUETOOTH) && defined(CONFIG_BLE_ENABLE_HID_HOST)))
    #include "features/display/display_lvgl.hpp"
#endif

#if defined(CONFIG_APP_ENABLE_USB_HOST) && defined(CONFIG_USB_HOST_CLASS_MIDI)
    #include "features/usb/host/usb_midi_host.hpp"
#endif

#if defined(CONFIG_APP_ENABLE_BLUETOOTH) && defined(CONFIG_BLE_ENABLE_HID_HOST)
    #include "features/ble/ble_hid_host.hpp"
#endif

#if defined(CONFIG_APP_ENABLE_BLUETOOTH) && defined(CONFIG_BLE_ENABLE_MIDI_HOST)
    #include "features/ble/ble_midi_host.hpp"
#endif

#if defined(CONFIG_APP_ENABLE_USB_DEVICE) && defined(CONFIG_USB_DEV_ENABLE_MIDI)
    #include "features/usb/device/usb_device_midi.hpp"
#endif

#if defined(CONFIG_APP_ENABLE_USB_DEVICE) && defined(CONFIG_USB_DEV_ENABLE_UAC2)
    #include "features/usb/device/usb_device_audio.hpp"
#endif

#if defined(CONFIG_ONBOARD_AUDIO_ES8311)
    #include "features/audio/es8311_manager.hpp"
#endif

#if defined(CONFIG_APP_ENABLE_AUDIO)
    #include "features/audio/external_audio.hpp"
#endif

#if defined(CONFIG_APP_ENABLE_SYNTH)
    #include "features/synth/synth_manager.hpp"
#if defined(CONFIG_APP_ENABLE_WEBSERVER)
    #include "features/synth/synth_web_api.hpp"
#endif
#endif

// Wires the feature modules together (USB/BLE keyboard and mouse to the display, every MIDI
// input to the synth, USB audio), so that app_main() itself stays limited to App::init()
// and the main loop.
namespace App {

namespace {

constexpr const char* TAG = "MainApp";

#if defined(CONFIG_APP_ENABLE_LVGL) && \
    ((defined(CONFIG_APP_ENABLE_USB_HOST) && defined(CONFIG_USB_HOST_CLASS_HID)) || \
     (defined(CONFIG_APP_ENABLE_BLUETOOTH) && defined(CONFIG_BLE_ENABLE_HID_HOST)))
// Maps a HID keyboard usage keycode + decoded ascii to an LVGL key code (LV_KEY_* or a
// printable character). Shared by the USB and BLE keyboard handlers below -- both hand
// over the same USB HID usage keycodes, since BLE Boot Keyboard reuses that format.
// Returns 0 for keys LVGL has no use for here.
uint32_t hid_keycode_to_lv_key(uint8_t keycode, char ascii, bool shift) {
    if (ascii != '\0') {
        // Tab already lines up with LV_KEY_NEXT ('\t' == 9 == LV_KEY_NEXT); Shift+Tab is
        // the conventional "previous field" shortcut, so remap it to LV_KEY_PREV.
        if (ascii == '\t' && shift) return LV_KEY_PREV;
        return static_cast<uint32_t>(static_cast<unsigned char>(ascii));
    }
    switch (keycode) {
        case 0x4A: return LV_KEY_HOME;
        case 0x4C: return LV_KEY_DEL;
        case 0x4D: return LV_KEY_END;
        case 0x4F: return LV_KEY_RIGHT;
        case 0x50: return LV_KEY_LEFT;
        case 0x51: return LV_KEY_DOWN;
        case 0x52: return LV_KEY_UP;
        default:   return 0;
    }
}

// Shows the LVGL mouse cursor while at least one USB or BLE mouse is connected.
// Registered as the connection callback for whichever source(s) are enabled below.
void update_mouse_cursor_visibility(bool /*connected*/) {
    bool any_connected = false;
#if defined(CONFIG_APP_ENABLE_USB_HOST) && defined(CONFIG_USB_HOST_CLASS_HID)
    any_connected = any_connected || Feature::Mouse::is_connected();
#endif
#if defined(CONFIG_APP_ENABLE_BLUETOOTH) && defined(CONFIG_BLE_ENABLE_HID_HOST)
    any_connected = any_connected || Feature::BLE::Mouse::is_connected();
#endif
    Feature::LVGL::set_mouse_cursor_visible(any_connected);
}
#endif

// A MIDI message from a connection. `source` is the device it came from (Feature::Midi::InputSource), `us` the
// time it was played. With Feature::Midi::kSourceLost it is a release the synth did not take the first time: only
// the synth gets it again, everybody else has it already.
void on_midi_input(uint8_t source, uint8_t status, uint8_t data1, uint8_t data2, int64_t us) {
#if defined(CONFIG_APP_ENABLE_SYNTH)
    const bool again = source == Feature::Midi::kSourceLost;
    if (!again) {
        const bool for_synth = Feature::Midi::received(Feature::Midi::port_of(source), status, data1, data2, us,
            [](uint8_t clock, int64_t at_us) { Feature::Synth::engine().postClock(clock, at_us); });
        if (!for_synth) return;
    }
    // The synth's queue is full when the render task is held up. A release that got lost there would sound forever.
    const uint32_t drops = Feature::Synth::engine().midiDropCount();
    Feature::Synth::dispatch_midi(status, data1, data2);
    Feature::Midi::input_sent(source, status, data1, data2, Feature::Synth::engine().midiDropCount() != drops);
#if defined(CONFIG_APP_ENABLE_WEBSERVER)
    if (!again) Feature::Synth::broadcast_midi_event(status, data1, data2);
#endif
#endif
}

// A device is gone, or messages of it were lost: what it holds in the synth ends.
void on_midi_input_gone(uint8_t source) { Feature::Midi::input_gone(static_cast<uint16_t>(1u << source)); }

#if defined(CONFIG_APP_ENABLE_USB_HOST) && defined(CONFIG_USB_HOST_CLASS_HID)

void on_keyboard_event(const Feature::Keyboard::Event& event) {
    if (event.is_modifier) {
        ESP_LOGI(TAG, "Keyboard modifier: %s %s", Feature::Keyboard::modifier_name(event.keycode),
                 event.pressed ? "pressed" : "released");
        return;
    }
    ESP_LOGI(TAG, "Keyboard key: code=0x%02x char=%c", event.keycode, event.ascii ? event.ascii : '?');

#if defined(CONFIG_APP_ENABLE_LVGL)
    const uint32_t lv_key = hid_keycode_to_lv_key(event.keycode, event.ascii, event.shift);
    if (lv_key != 0) Feature::LVGL::feed_keyboard_event(lv_key, event.pressed);
#endif
}

void on_mouse_event(const Feature::Mouse::Event& event) {
    // ESP_LOGI(TAG, "Mouse: buttons=0x%02x dx=%d dy=%d wheel=%d",
    //          event.buttons, event.dx, event.dy, event.wheel);
#if defined(CONFIG_APP_ENABLE_LVGL)
    Feature::LVGL::feed_mouse_event(event.dx, event.dy, event.buttons);
#endif
}

#endif // CONFIG_USB_HOST_CLASS_HID

#if defined(CONFIG_APP_ENABLE_USB_HOST) && defined(CONFIG_USB_HOST_CLASS_MIDI)
void on_midi_event(const Feature::MIDI::Event& event) {
    const auto source = static_cast<uint8_t>(Feature::Midi::kSourceUsb + event.device);
    if (event.status == 0) on_midi_input_gone(source);
    else on_midi_input(source, event.status, event.data1, event.data2, esp_timer_get_time());
}
#endif

#if defined(CONFIG_APP_ENABLE_BLUETOOTH) && defined(CONFIG_BLE_ENABLE_HID_HOST)
void on_ble_keyboard_event(const Feature::BLE::Keyboard::Event& event) {
    if (event.is_modifier) {
        ESP_LOGI(TAG, "BLE keyboard modifier: %s %s", Feature::BLE::Keyboard::modifier_name(event.keycode),
                 event.pressed ? "pressed" : "released");
        return;
    }
    ESP_LOGI(TAG, "BLE keyboard key: conn=%u code=0x%02x char=%c",
             event.conn_handle, event.keycode, event.ascii ? event.ascii : '?');
#if defined(CONFIG_APP_ENABLE_LVGL)
    const uint32_t lv_key = hid_keycode_to_lv_key(event.keycode, event.ascii, event.shift);
    if (lv_key != 0) Feature::LVGL::feed_keyboard_event(lv_key, event.pressed);
#endif
}

void on_ble_mouse_event(const Feature::BLE::Mouse::Event& event) {
    // ESP_LOGI(TAG, "BLE mouse: conn=%u buttons=0x%02x dx=%d dy=%d wheel=%d",
    //          event.conn_handle, event.buttons, event.dx, event.dy, event.wheel);
#if defined(CONFIG_APP_ENABLE_LVGL)
    Feature::LVGL::feed_mouse_event(event.dx, event.dy, event.buttons);
#endif
}

void on_ble_hid_report(const Feature::BLE::HID::Event& event) {
    ESP_LOGI(TAG, "BLE HID report: conn=%u %u bytes", event.conn_handle, event.length);
}
#endif

#if defined(CONFIG_APP_ENABLE_BLUETOOTH) && defined(CONFIG_BLE_ENABLE_MIDI_HOST)
void on_ble_midi_event(const Feature::BLE::MIDI::Event& event) {
    const auto source = static_cast<uint8_t>(event.slot == Feature::BLE::MIDI::kPeripheralSlot
                                                 ? Feature::Midi::kSourcePeripheral
                                                 : Feature::Midi::kSourceBluetooth + event.slot);
    if (event.status == 0) on_midi_input_gone(source);
    else on_midi_input(source, event.status, event.data1, event.data2, event.us);
}
#endif

#if defined(CONFIG_APP_ENABLE_USB_DEVICE) && defined(CONFIG_USB_DEV_ENABLE_MIDI)
void on_device_midi_event(const Feature::USBDevice::MIDI::Event& event) {
    on_midi_input(Feature::Midi::kSourceComputer, event.status, event.data1, event.data2, esp_timer_get_time());
}
#endif

void on_uart_midi_event(const Feature::Midi::Uart::Event& event) {
    on_midi_input(Feature::Midi::kSourceDin, event.status, event.data1, event.data2, esp_timer_get_time());
}

#if defined(CONFIG_APP_ENABLE_USB_DEVICE) && defined(CONFIG_USB_DEV_ENABLE_UAC2)
// Demo: loop whatever the host plays on the "speaker" straight back out on the "microphone",
// so a PC-side recorder shows exactly what was played - proof audio flows both ways.
// Test wiring: also play it out on the onboard ES8311 codec, if enabled, for a quick listen.
#if defined(CONFIG_APP_ENABLE_AUDIO)
struct ExternalPlaybackStatistics {
    std::atomic<uint32_t> callback_calls{0};
    std::atomic<uint32_t> nonzero_frames{0};
    std::atomic<uint32_t> bytes_requested{0};
    std::atomic<uint32_t> bytes_written{0};
    std::atomic<uint32_t> write_errors{0};
    std::atomic<uint16_t> peak_sample{0};
};

inline ExternalPlaybackStatistics external_playback_stats;
#endif

void on_device_speaker_audio(const int16_t* samples, size_t frame_count) {
#if defined(CONFIG_APP_ENABLE_SYNTH)
    // Once the synth engine is running it owns both the UAC2 mic-in tap (setUsbAudioTap,
    // see synth_manager.hpp) and the codec write path (its own render task) - a second writer
    // here would tear the output. Just hand the host's speaker audio to the engine's mix-in
    // ring instead; the engine mixes it into the render block and writes once, itself.
    Feature::Synth::usb_speaker_submit(samples, frame_count);
#else
    Feature::USBDevice::Audio::write_mic(samples, frame_count);
#if defined(CONFIG_ONBOARD_AUDIO_ES8311)
    esp_codec_dev_handle_t codec = Feature::Audio::ES8311::get_handle();
    if (codec != nullptr) {
        esp_codec_dev_write(codec, const_cast<int16_t*>(samples),
                             static_cast<int>(frame_count * 2 * sizeof(int16_t)));
    }
#endif
#if defined(CONFIG_APP_ENABLE_AUDIO)
    const size_t sample_count = frame_count * 2;
    uint16_t block_peak = 0;
    for (size_t i = 0; i < sample_count; ++i) {
        const int32_t magnitude = samples[i] < 0 ? -static_cast<int32_t>(samples[i]) : samples[i];
        if (magnitude > block_peak) block_peak = static_cast<uint16_t>(magnitude);
    }
    external_playback_stats.callback_calls.fetch_add(1, std::memory_order_relaxed);
    if (block_peak != 0) {
        external_playback_stats.nonzero_frames.fetch_add(frame_count, std::memory_order_relaxed);
        uint16_t peak = external_playback_stats.peak_sample.load(std::memory_order_relaxed);
        while (peak < block_peak &&
               !external_playback_stats.peak_sample.compare_exchange_weak(
                   peak, block_peak, std::memory_order_relaxed)) {}
    }

    i2s_chan_handle_t tx = Feature::Audio::External::get_tx_handle();
    if (tx != nullptr) {
        const size_t bytes_requested = sample_count * sizeof(int16_t);
        size_t bytes_written = 0;
        const esp_err_t result = i2s_channel_write(
            tx, samples, bytes_requested, &bytes_written, portMAX_DELAY);
        external_playback_stats.bytes_requested.fetch_add(bytes_requested, std::memory_order_relaxed);
        external_playback_stats.bytes_written.fetch_add(bytes_written, std::memory_order_relaxed);
        if (result != ESP_OK || bytes_written != bytes_requested) {
            external_playback_stats.write_errors.fetch_add(1, std::memory_order_relaxed);
        }
    }
#endif
#endif // CONFIG_APP_ENABLE_SYNTH
}
#endif

#if defined(CONFIG_ONBOARD_AUDIO_ES8311) && defined(CONFIG_APP_ENABLE_USB_DEVICE) && defined(CONFIG_USB_DEV_ENABLE_UAC2) && !defined(CONFIG_APP_ENABLE_SYNTH)
// Demo (only without the synth engine, which owns the UAC2 mic-in tap: a second writer would
// interleave into the same TinyUSB FIFO and garble the stream): stream the onboard ES8311
// microphone straight to the USB microphone (device -> host),
// so a PC-side recorder captures whatever the onboard mic picks up.
void es8311_mic_to_usb_task(void* arg) {
    (void)arg;
    constexpr size_t FRAME_COUNT = 128; // stereo frames per block, keeps latency low
    static int16_t buffer[FRAME_COUNT * 2];

    while (true) {
        if (!Feature::USBDevice::Audio::is_microphone_streaming()) {
            vTaskDelay(pdMS_TO_TICKS(10));
            continue;
        }
        esp_codec_dev_handle_t codec = Feature::Audio::ES8311::get_handle();
        if (codec == nullptr) {
            vTaskDelay(pdMS_TO_TICKS(100));
            continue;
        }
        if (esp_codec_dev_read(codec, buffer, sizeof(buffer)) == ESP_CODEC_DEV_OK) {
            Feature::USBDevice::Audio::write_mic(buffer, FRAME_COUNT);
        }
    }
}
#endif

#if defined(CONFIG_APP_ENABLE_AUDIO) && defined(CONFIG_APP_ENABLE_USB_DEVICE) && defined(CONFIG_USB_DEV_ENABLE_UAC2) && !defined(CONFIG_APP_ENABLE_SYNTH)
// Demo (only without the synth engine, see above): stream the add-on audio chip's
// microphones straight to the USB microphone (device -> host),
// so a PC-side recorder captures whatever the HAT's onboard mics pick up.
void external_mic_to_usb_task(void* arg) {
    (void)arg;
    constexpr size_t FRAME_COUNT = 128; // stereo frames per block, keeps latency low
    static int16_t buffer[FRAME_COUNT * 2];

    while (true) {
        if (!Feature::USBDevice::Audio::is_microphone_streaming()) {
            vTaskDelay(pdMS_TO_TICKS(10));
            continue;
        }
        i2s_chan_handle_t rx = Feature::Audio::External::get_rx_handle();
        if (rx == nullptr) {
            vTaskDelay(pdMS_TO_TICKS(100));
            continue;
        }
        size_t bytes_read = 0;
        if (i2s_channel_read(rx, buffer, sizeof(buffer), &bytes_read, portMAX_DELAY) == ESP_OK) {
            Feature::USBDevice::Audio::write_mic(buffer, bytes_read / (2 * sizeof(int16_t)));
        }
    }
}
#endif

#if defined(CONFIG_APP_ENABLE_AUDIO)
// Hook for the button of the add-on audio board. Fill in the desired action here.
void on_audio_button_event(const Feature::Audio::ChipButton::Event& /*event*/) {
    ESP_LOGI(TAG, "Audio board button pressed");
}
#endif

} // namespace

// Wires the optional feature modules' callbacks. Call before App::init(), since
// some features (BLE/USB Host reports) can fire as soon as init brings them up.
inline void register_callbacks() {
    Feature::Midi::set_input_sink([](uint8_t source, uint8_t status, uint8_t data1, uint8_t data2) {
        on_midi_input(source, status, data1, data2, esp_timer_get_time());
    });
    Feature::Midi::Uart::set_callback(on_uart_midi_event);

#if defined(CONFIG_APP_ENABLE_USB_HOST) && defined(CONFIG_USB_HOST_CLASS_HID)
    Feature::Keyboard::set_callback(on_keyboard_event);
    Feature::Mouse::set_callback(on_mouse_event);
#if defined(CONFIG_APP_ENABLE_LVGL)
    Feature::Mouse::set_connection_callback(update_mouse_cursor_visibility);
#endif
#endif

#if defined(CONFIG_APP_ENABLE_USB_HOST) && defined(CONFIG_USB_HOST_CLASS_MIDI)
    Feature::MIDI::set_callback(on_midi_event);
#endif

#if defined(CONFIG_APP_ENABLE_BLUETOOTH) && defined(CONFIG_BLE_ENABLE_HID_HOST)
    Feature::BLE::Keyboard::set_callback(on_ble_keyboard_event);
    Feature::BLE::Mouse::set_callback(on_ble_mouse_event);
    Feature::BLE::HID::set_callback(on_ble_hid_report);
#if defined(CONFIG_APP_ENABLE_LVGL)
    Feature::BLE::Mouse::set_connection_callback(update_mouse_cursor_visibility);
#endif
#endif

#if defined(CONFIG_APP_ENABLE_BLUETOOTH) && defined(CONFIG_BLE_ENABLE_MIDI_HOST)
    Feature::BLE::MIDI::set_callback(on_ble_midi_event);
#endif

#if defined(CONFIG_APP_ENABLE_USB_DEVICE) && defined(CONFIG_USB_DEV_ENABLE_MIDI)
    Feature::USBDevice::MIDI::set_callback(on_device_midi_event);
#endif

#if defined(CONFIG_APP_ENABLE_USB_DEVICE) && defined(CONFIG_USB_DEV_ENABLE_UAC2)
    Feature::USBDevice::Audio::set_speaker_callback(on_device_speaker_audio);
#endif

#if defined(CONFIG_APP_ENABLE_AUDIO)
    Feature::Audio::ChipButton::set_callback(on_audio_button_event);
#endif
}

// Starts the demo background tasks that bridge onboard codecs into the USB
// Audio microphone path. Call after App::init(), once the codecs are up.
inline void start_background_tasks() {
#if defined(CONFIG_ONBOARD_AUDIO_ES8311) && defined(CONFIG_APP_ENABLE_USB_DEVICE) && defined(CONFIG_USB_DEV_ENABLE_UAC2) && !defined(CONFIG_APP_ENABLE_SYNTH)
    xTaskCreatePinnedToCore(es8311_mic_to_usb_task, "es8311_mic_usb", 4096, nullptr, 5, nullptr,
                            AUDIO_CORE);
#endif

#if defined(CONFIG_APP_ENABLE_AUDIO) && defined(CONFIG_APP_ENABLE_USB_DEVICE) && defined(CONFIG_USB_DEV_ENABLE_UAC2) && !defined(CONFIG_APP_ENABLE_SYNTH)
    xTaskCreatePinnedToCore(external_mic_to_usb_task, "ext_mic_usb", 4096, nullptr, 5, nullptr,
                            AUDIO_CORE);
#endif
}

#if defined(CONFIG_APP_ENABLE_USB_DEVICE) && defined(CONFIG_USB_DEV_ENABLE_UAC2)
// Periodic USB Audio statistics log, meant to be called from app_main()'s main loop.
inline void log_usb_audio_stats_tick() {
    const auto stats = Feature::USBDevice::Audio::get_statistics();
    if (!Feature::USBDevice::Audio::is_streaming() && stats.speaker_frames_received == 0) {
        return;
    }
    ESP_LOGI(TAG, "USB Audio: speaker=%s mic=%s rx=%u requested=%u tx=%u dropped=%u frames",
             Feature::USBDevice::Audio::is_speaker_streaming() ? "active" : "idle",
             Feature::USBDevice::Audio::is_microphone_streaming() ? "active" : "idle",
             static_cast<unsigned>(stats.speaker_frames_received),
             static_cast<unsigned>(stats.microphone_frames_requested),
             static_cast<unsigned>(stats.microphone_frames_queued),
             static_cast<unsigned>(stats.microphone_frames_dropped));
#if defined(CONFIG_APP_ENABLE_AUDIO)
    ESP_LOGI(TAG, "Audio chip USB playback: callbacks=%u nonzero=%u peak=%u requested=%u written=%u errors=%u",
             static_cast<unsigned>(external_playback_stats.callback_calls.load(std::memory_order_relaxed)),
             static_cast<unsigned>(external_playback_stats.nonzero_frames.load(std::memory_order_relaxed)),
             static_cast<unsigned>(external_playback_stats.peak_sample.exchange(0, std::memory_order_relaxed)),
             static_cast<unsigned>(external_playback_stats.bytes_requested.load(std::memory_order_relaxed)),
             static_cast<unsigned>(external_playback_stats.bytes_written.load(std::memory_order_relaxed)),
             static_cast<unsigned>(external_playback_stats.write_errors.load(std::memory_order_relaxed)));
#endif
}
#endif

} // namespace App
