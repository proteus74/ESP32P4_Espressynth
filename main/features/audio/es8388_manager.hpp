#pragma once

#include <cmath>

#include "boards/board_init.hpp"
#include "driver/i2c_master.h"
#include "es8388_codec.h"
#include "esp_codec_dev_defaults.h"
#include "esp_err.h"
#include "esp_log.h"
#include "features/audio/codec_controls.hpp"
#include "features/io/hardware_settings.hpp"

// ES8388 codec, register side only; the I2S port belongs to external_audio.hpp. esp_codec_dev's driver
// does the bring-up. Its interface has neither an input selector nor separate levels for the two
// output pairs, so those registers are written here through the same control interface.
//
// The chip has no oscillator: MCLK (256 x 44.1 kHz) must already run when begin() is called.
namespace Feature::Audio::ES8388 {

enum Control { kInput, kInputGain, kAdcVolume, kOut1Volume, kOut1On, kOut2Volume, kOut2On, kControlCount };

inline constexpr float kInputs[] = {1, 2};
inline constexpr CodecControl kControls[kControlCount] = {
    {.key = "input", .capture = true, .label = "Input", .kind = ControlKind::Choice, .fallback = 1, .choices = kInputs, .choice_count = 2},
    {.key = "inputGain", .capture = true, .label = "Input gain", .kind = ControlKind::Range, .fallback = 24, .unit = "dB", .min = 0, .max = 24, .step = 3},
    {.key = "adcVolume", .capture = true, .label = "ADC volume", .kind = ControlKind::Range, .fallback = 0, .unit = "dB", .min = -96, .max = 0, .step = 0.5f},
    {.key = "out1Volume", .label = "Output 1 (headphones) volume", .kind = ControlKind::Range, .fallback = 0, .unit = "dB", .min = -45, .max = 0, .step = 1.5f},
    {.key = "out1On", .label = "Output 1 (headphones)", .kind = ControlKind::Switch, .fallback = 1},
    {.key = "out2Volume", .label = "Output 2 (speaker) volume", .kind = ControlKind::Range, .fallback = 0, .unit = "dB", .min = -45, .max = 0, .step = 1.5f},
    {.key = "out2On", .label = "Output 2 (speaker)", .kind = ControlKind::Switch, .fallback = 1},
};

namespace detail {
inline const audio_codec_ctrl_if_t *s_ctrl = nullptr;

inline esp_err_t write(int reg, int value) {
    return s_ctrl->write_reg(s_ctrl, reg, 1, &value, 1) == ESP_CODEC_DEV_OK ? ESP_OK : ESP_FAIL;
}
inline esp_err_t write_pair(int left_reg, int value) {
    const esp_err_t left = write(left_reg, value);
    const esp_err_t right = write(left_reg + 1, value);
    return left != ESP_OK ? left : right;
}
} // namespace detail

/** @brief Writes control `index`; `v` holds the values of all controls. */
inline esp_err_t apply(int index, const float *v) {
    using namespace detail;
    if (s_ctrl == nullptr) return ESP_ERR_INVALID_STATE;
    switch (index) {
        case kInput: // ADCCONTROL2: LINSEL/RINSEL, 00 = L/RINPUT1, 01 = L/RINPUT2
            return write(0x0A, v[kInput] == 2.0f ? 0x50 : 0x00);
        case kInputGain: { // ADCCONTROL1: left and right PGA, 3 dB per step
            const int gain = static_cast<int>(std::lround(v[kInputGain] / 3.0f));
            return write(0x09, (gain << 4) | gain);
        }
        case kAdcVolume: // ADCCONTROL8/9: attenuation, 0.5 dB per step
            return write_pair(0x10, static_cast<int>(std::lround(v[kAdcVolume] * -2.0f)));
        case kOut1Volume: // DACCONTROL24/25: 0 = -45 dB, 1.5 dB per step, 0x1E = 0 dB
            return write_pair(0x2E, static_cast<int>(std::lround((v[kOut1Volume] + 45.0f) / 1.5f)));
        case kOut2Volume: // DACCONTROL26/27
            return write_pair(0x30, static_cast<int>(std::lround((v[kOut2Volume] + 45.0f) / 1.5f)));
        case kOut1On:
        case kOut2On: // DACPOWER: bits 5/4 = LOUT1/ROUT1, bits 3/2 = LOUT2/ROUT2, bits 7/6 = DACs off
            return write(0x04, (v[kOut1On] != 0.0f ? 0x30 : 0) | (v[kOut2On] != 0.0f ? 0x0C : 0));
        default:
            return ESP_ERR_INVALID_ARG;
    }
}

/** @brief Finds and starts the codec. Its controls are left at the driver's values, see apply(). */
inline esp_err_t begin(const Feature::Hardware::AudioChipSettings &cfg) {
    constexpr const char *TAG = "FeatureAudioES8388";
    i2c_master_bus_handle_t bus = Board::get_i2c_bus_handle(cfg.i2c_port);
    if (bus == nullptr) {
        ESP_LOGE(TAG, "I2C port %d is not running", cfg.i2c_port);
        return ESP_ERR_INVALID_STATE;
    }
    const esp_err_t err = i2c_master_probe(bus, static_cast<uint16_t>(cfg.address), 50);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "No answer from 0x%02X on I2C%d: %s", cfg.address, cfg.i2c_port, esp_err_to_name(err));
        return err;
    }

    audio_codec_i2c_cfg_t i2c_cfg = {};
    i2c_cfg.port           = static_cast<uint8_t>(cfg.i2c_port);
    i2c_cfg.addr           = static_cast<uint8_t>(cfg.address << 1); // esp_codec_dev takes 8-bit addresses
    i2c_cfg.bus_handle     = bus;
    i2c_cfg.clock_speed_hz = Board::i2c_bus_frequency_hz(cfg.i2c_port);
    const audio_codec_ctrl_if_t *ctrl = audio_codec_new_i2c_ctrl(&i2c_cfg);
    if (ctrl == nullptr) return ESP_ERR_NO_MEM;

    es8388_codec_cfg_t codec_cfg = {};
    codec_cfg.ctrl_if     = ctrl;
    codec_cfg.codec_mode  = ESP_CODEC_DEV_WORK_MODE_BOTH;
    codec_cfg.master_mode = false;
    codec_cfg.pa_pin      = -1; // the amp enable pin is handled in external_audio.hpp
    const audio_codec_if_t *codec = es8388_codec_new(&codec_cfg);
    if (codec == nullptr) return ESP_FAIL;

    esp_codec_dev_sample_info_t fs = {};
    fs.bits_per_sample = 16;
    fs.channel         = 2;
    fs.sample_rate     = 44100;
    if (codec->set_fs(codec, &fs) != ESP_CODEC_DEV_OK || codec->enable(codec, true) != ESP_CODEC_DEV_OK) {
        ESP_LOGE(TAG, "Failed to start the codec");
        return ESP_FAIL;
    }
    detail::s_ctrl = ctrl;
    ESP_LOGI(TAG, "ES8388 running on I2C%d 0x%02X", cfg.i2c_port, cfg.address);
    return ESP_OK;
}

} // namespace Feature::Audio::ES8388
