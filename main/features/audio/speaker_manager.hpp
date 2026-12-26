#pragma once

#include "boards/board_config.hpp"
#include "boards/board_init.hpp"
#include "esp_err.h"
#include "esp_log.h"
#include "features/audio/i2s_port.hpp"
#include "features/io/hardware_settings.hpp"

// Speaker amp soldered to the board: the CrowPanel's NS4168 (I2S only, no registers). Played by the
// "Speaker-Out" widget (type "ns4168-out"), volume and mute are applied in software by the engine.
// An amp or DAC wired by the user is the add-on audio chip instead, see external_audio.hpp.
namespace Feature::Audio::Speaker {

namespace detail {
inline I2sPort s_port;
}

/** @brief Raw I2S TX channel SynthEngine writes to; nullptr without an onboard amp. */
inline i2s_chan_handle_t get_tx_handle() { return detail::s_port.tx(); }
inline uint32_t underrunCount() { return detail::s_port.underrunCount(); }
inline int64_t lastUnderrunUs() { return detail::s_port.lastUnderrunUs(); }
inline void resetUnderrunCount() { detail::s_port.resetUnderrunCount(); }

/** @brief Starts the onboard amp. ESP_ERR_NOT_SUPPORTED on boards without one. */
inline esp_err_t init() {
#if defined(CONFIG_BOARD_CROWPANEL_5INCH)
    constexpr const char *TAG = "FeatureAudioSpeaker";
    const int i2s_port = Feature::Hardware::i2s_ports().speaker;
    const I2sPinout pins = {CurrentBoard::PIN_I2S_BCLK, CurrentBoard::PIN_I2S_LRCK, CurrentBoard::PIN_I2S_DOUT};
    esp_err_t err = detail::s_port.init(TAG, i2s_port, pins, true);
    if (err != ESP_OK) return err;

    // The amp's shutdown line hangs on the STC8 co-MCU, not on a GPIO.
#if defined(CONFIG_CROWPANEL_AUDIO_SD_ACTIVE_HIGH)
    constexpr bool kAmpOnLevel = true;
#else
    constexpr bool kAmpOnLevel = false;
#endif
    err = Board::stc8_set_gpio(CurrentBoard::STC8_GPIO_OUT_AUDIO_SD, kAmpOnLevel);
    if (err != ESP_OK) ESP_LOGW(TAG, "Failed to enable the amp: %s", esp_err_to_name(err));
    ESP_LOGI(TAG, "NS4168 speaker amp running on I2S%d", i2s_port);
    return ESP_OK;
#else
    return ESP_ERR_NOT_SUPPORTED;
#endif
}

} // namespace Feature::Audio::Speaker
