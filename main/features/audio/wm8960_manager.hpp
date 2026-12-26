#pragma once

#include <cmath>

#include "boards/board_init.hpp"
#include "driver/i2c_master.h"
#include "esp_err.h"
#include "esp_log.h"
#include "features/audio/codec_controls.hpp"
#include "features/io/hardware_settings.hpp"

// jonlidgard/wm8960 v0.0.3's public header has no extern "C" guard, so its C-linkage
// wm8960_* functions (compiled as plain C in wm8960.c) would otherwise be looked up under
// C++-mangled names here and fail to link. Wrap the include ourselves instead of patching
// the vendored header (which a fresh component fetch would just overwrite).
extern "C" {
#include "wm8960.h"
}

// WM8960 codec (e.g. a Waveshare WM8960 Audio HAT, or any other WM8960 wiring), register side only;
// the I2S port belongs to external_audio.hpp. Not wrapped in esp_codec_dev: it has no WM8960 driver.
//
// The control interface is write-only. A write that did not land has no other symptom than its error
// code, so everything after the reset is checked and repeated; a jumper-wired board does miss writes.
namespace Feature::Audio::WM8960 {

enum Control {
    kInput, kPgaGain, kLineGain, kMicBoost, kMicBias, kAdcVolume,
    kHeadphoneVolume, kHeadphoneOn, kSpeakerVolume, kSpeakerOn, kControlCount
};

inline constexpr float kInputs[] = {1, 2, 3};
inline constexpr float kBoosts[] = {0, 13, 20, 29};
inline constexpr uint8_t kOnlyInput1 = 1 << 1;
inline constexpr uint8_t kOnlyInput23 = (1 << 2) | (1 << 3);
inline constexpr CodecControl kControls[kControlCount] = {
    {.key = "input", .capture = true, .label = "Input", .kind = ControlKind::Choice, .fallback = 1, .choices = kInputs, .choice_count = 3},
    {.key = "inputGain", .capture = true, .label = "Input gain (PGA)", .kind = ControlKind::Range, .fallback = 24, .unit = "dB", .min = -17.25f, .max = 30, .step = 0.75f, .inputs = kOnlyInput1},
    {.key = "lineGain", .capture = true, .label = "Input gain", .kind = ControlKind::Range, .fallback = 0, .unit = "dB", .min = -12, .max = 6, .step = 3, .inputs = kOnlyInput23},
    {.key = "micBoost", .capture = true, .label = "Mic boost", .kind = ControlKind::Choice, .fallback = 0, .unit = "dB", .choices = kBoosts, .choice_count = 4, .inputs = kOnlyInput1},
    {.key = "micBias", .capture = true, .label = "Mic bias", .kind = ControlKind::Switch, .fallback = 1, .inputs = kOnlyInput1},
    {.key = "adcVolume", .capture = true, .label = "ADC volume", .kind = ControlKind::Range, .fallback = 0, .unit = "dB", .min = -97, .max = 30, .step = 0.5f},
    {.key = "hpVolume", .label = "Headphone volume", .kind = ControlKind::Range, .fallback = 0, .unit = "dB", .min = -73, .max = 0, .step = 1},
    {.key = "hpOn", .label = "Headphones", .kind = ControlKind::Switch, .fallback = 1},
    {.key = "spkVolume", .label = "Speaker volume", .kind = ControlKind::Range, .fallback = 0, .unit = "dB", .min = -73, .max = 0, .step = 1},
    {.key = "spkOn", .label = "Speaker", .kind = ControlKind::Switch, .fallback = 1},
};

namespace detail {
inline wm8960_t s_chip = {};

// ESP_OK only when every one of the writes was acknowledged.
template <typename... Results>
inline esp_err_t all_ok(Results... results) {
    return ((results == ESP_OK) && ...) ? ESP_OK : ESP_FAIL;
}
} // namespace detail

/** @brief Writes control `index`; `v` holds the values of all controls. */
inline esp_err_t apply(int index, const float *v) {
    using detail::all_ok;
    wm8960_t *const chip = &detail::s_chip;
    if (chip->handle == nullptr) return ESP_ERR_INVALID_STATE;
    switch (index) {
        case kInput:
        case kLineGain: {
            // Input 1 runs through the PGA and the mic boost, inputs 2 and 3 go straight to the boost
            // mixer with a gain of their own (0 = off, 1 = -12 dB ... 7 = +6 dB).
            const int input = static_cast<int>(v[kInput]);
            const auto line = static_cast<int8_t>(std::lround((v[kLineGain] + 12.0f) / 3.0f) + 1);
            const int8_t in2 = input == 2 ? line : 0;
            const int8_t in3 = input == 3 ? line : 0;
            return all_ok(input == 1 ? wm8960_connectLMIC2B(chip) : wm8960_disconnectLMIC2B(chip),
                          input == 1 ? wm8960_connectRMIC2B(chip) : wm8960_disconnectRMIC2B(chip),
                          wm8960_setLIN2BOOST(chip, in2), wm8960_setRIN2BOOST(chip, in2),
                          wm8960_setLIN3BOOST(chip, in3), wm8960_setRIN3BOOST(chip, in3));
        }
        case kPgaGain:
            return all_ok(wm8960_setLINVOLDB(chip, v[kPgaGain]), wm8960_setRINVOLDB(chip, v[kPgaGain]));
        case kMicBoost: {
            int8_t step = 0; // the register value is the position in kBoosts
            while (step < 3 && kBoosts[step] < v[kMicBoost]) ++step;
            return all_ok(wm8960_setLMICBOOST(chip, step), wm8960_setRMICBOOST(chip, step));
        }
        case kMicBias:
            return v[kMicBias] != 0.0f ? wm8960_enableMicBias(chip) : wm8960_disableMicBias(chip);
        case kAdcVolume:
            return all_ok(wm8960_setAdcLeftDigitalVolumeDB(chip, v[kAdcVolume]),
                          wm8960_setAdcRightDigitalVolumeDB(chip, v[kAdcVolume]));
        case kHeadphoneVolume:
            return wm8960_setHeadphoneVolumeDB(chip, v[kHeadphoneVolume]);
        case kHeadphoneOn: // not enableHeadphones(): it can report success although one write failed
            return v[kHeadphoneOn] != 0.0f
                       ? all_ok(wm8960_enableLeftHeadphone(chip), wm8960_enableRightHeadphone(chip))
                       : all_ok(wm8960_disableLeftHeadphone(chip), wm8960_disableRightHeadphone(chip));
        case kSpeakerVolume:
            return wm8960_setSpeakerVolumeDB(chip, v[kSpeakerVolume]);
        case kSpeakerOn:
            return v[kSpeakerOn] != 0.0f
                       ? all_ok(wm8960_enableLeftSpeaker(chip), wm8960_enableRightSpeaker(chip))
                       : all_ok(wm8960_disableLeftSpeaker(chip), wm8960_disableRightSpeaker(chip));
        default:
            return ESP_ERR_INVALID_ARG;
    }
}

/**
 * @brief Resets and configures the codec. Its controls follow with apply(). Call this before the I2S
 *        clocks run: on a jumper-wired board they disturb the I2C lines next to them.
 */
inline esp_err_t begin(const Feature::Hardware::AudioChipSettings &cfg) {
    constexpr const char *TAG = "FeatureAudioWM8960";
    wm8960_t *const chip = &detail::s_chip;
    i2c_master_bus_handle_t bus = Board::get_i2c_bus_handle(cfg.i2c_port);
    if (bus == nullptr) {
        ESP_LOGE(TAG, "I2C port %d is not running", cfg.i2c_port);
        return ESP_ERR_INVALID_STATE;
    }
    chip->i2c_config.dev_addr_length = I2C_ADDR_BIT_LEN_7;
    chip->i2c_config.device_address  = WM8960_ADDR;
    chip->i2c_config.scl_speed_hz    = Board::i2c_bus_frequency_hz(cfg.i2c_port);
    const esp_err_t err = i2c_master_bus_add_device(bus, &chip->i2c_config, &chip->handle);
    if (err != ESP_OK) return err;

    // wm8960_init() is declared but not implemented by the vendored component, so the bring-up is done
    // call by call, matching its reference example. The reset must come first.
    if (wm8960_reset(chip) != ESP_OK) {
        ESP_LOGE(TAG, "No answer from 0x%02X on I2C%d - check wiring and power", WM8960_ADDR, cfg.i2c_port);
        return ESP_ERR_NOT_FOUND;
    }

    int failed = 0;
    const auto check = [&failed](const char *what, auto write) {
        for (int attempt = 0; attempt < 3; ++attempt) {
            if (write() == ESP_OK) return;
        }
        ++failed;
        ESP_LOGW(TAG, "%s: I2C write failed", what);
    };
    check("VREF", [=] { return wm8960_enableVREF(chip); });
    check("VMID", [=] { return wm8960_enableVMID(chip); });

    // Input 1 single-ended through the PGA (the Waveshare HAT's microphones).
    check("LMN1", [=] { return wm8960_connectLMN1(chip); });
    check("RMN1", [=] { return wm8960_connectRMN1(chip); });
    check("PGA left", [=] { return wm8960_pgaLeftNonInvSignalSelect(chip, WM8960_PGAL_VMID); });
    check("PGA right", [=] { return wm8960_pgaRightNonInvSignalSelect(chip, WM8960_PGAR_VMID); });
    check("PGA unmute left", [=] { return wm8960_disableLINMUTE(chip); });
    check("PGA unmute right", [=] { return wm8960_disableRINMUTE(chip); });
    check("LMIC", [=] { return wm8960_enableLMIC(chip); });
    check("RMIC", [=] { return wm8960_enableRMIC(chip); });
    check("AINL", [=] { return wm8960_enableAINL(chip); });
    check("AINR", [=] { return wm8960_enableAINR(chip); });
    check("ADC left", [=] { return wm8960_enableAdcLeft(chip); });
    check("ADC right", [=] { return wm8960_enableAdcRight(chip); });

    // Both DACs into the output mixers, feeding headphones and speaker.
    check("LD2LO", [=] { return wm8960_enableLD2LO(chip); });
    check("RD2RO", [=] { return wm8960_enableRD2RO(chip); });
    check("LOMIX", [=] { return wm8960_enableLOMIX(chip); });
    check("ROMIX", [=] { return wm8960_enableROMIX(chip); });
    check("DAC left", [=] { return wm8960_enableDacLeft(chip); });
    check("DAC right", [=] { return wm8960_enableDacRight(chip); });
    check("DAC unmute", [=] { return wm8960_disableDacMute(chip); });

    // SYSCLK must be 11.2896 MHz (256 x 44.1 kHz).
    if (cfg.mclk >= 0) {
        // The ESP32-P4 delivers exactly that on the MCLK pin; the PLL stays off (reset default).
        check("CLKSEL", [=] { return wm8960_setCLKSEL(chip, WM8960_CLKSEL_MCLK); });
        check("SYSCLKDIV", [=] { return wm8960_setSYSCLKDIV(chip, WM8960_SYSCLK_DIV_BY_1); });
    } else {
        // PLL values for a 24.0 MHz oscillator on the module.
        check("PLL", [=] { return wm8960_enablePLL(chip); });
        check("PLLPRESCALE", [=] { return wm8960_setPLLPRESCALE(chip, WM8960_PLLPRESCALE_DIV_2); });
        check("SMD", [=] { return wm8960_setSMD(chip, WM8960_PLL_MODE_FRACTIONAL); });
        check("CLKSEL", [=] { return wm8960_setCLKSEL(chip, WM8960_CLKSEL_PLL); });
        check("SYSCLKDIV", [=] { return wm8960_setSYSCLKDIV(chip, WM8960_SYSCLK_DIV_BY_2); });
        check("PLLN", [=] { return wm8960_setPLLN(chip, 7); });
        check("PLLK", [=] { return wm8960_setPLLK(chip, 0x86, 0xC2, 0x26); });
    }
    check("WL", [=] { return wm8960_setWL(chip, WM8960_WL_16BIT); });
    check("slave mode", [=] { return wm8960_enablePeripheralMode(chip); }); // the ESP32-P4 is the I2S master

    if (failed > 0) {
        ESP_LOGE(TAG, "%d I2C writes failed, the codec is not fully configured", failed);
    }
    ESP_LOGI(TAG, "WM8960 running on I2C%d, clock from %s", cfg.i2c_port, cfg.mclk >= 0 ? "MCLK" : "the module");
    return ESP_OK;
}

} // namespace Feature::Audio::WM8960
