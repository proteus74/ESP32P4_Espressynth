#pragma once

#include <cstdint>

// Description of the settings an audio chip offers over I2C. Each chip driver has a table of these;
// external_audio.hpp stores the values and the web UI draws its "Codec controls" from the table.
namespace Feature::Audio {

enum class ControlKind : uint8_t {
    Range,  // min..max in steps
    Switch, // 0 or 1
    Choice, // one of choices[]
};

struct CodecControl {
    const char *key;      // JSON and NVS key
    bool capture = false; // belongs to the input, pointless without a DIN pin
    const char *label;
    ControlKind kind;
    float fallback; // default value
    const char *unit = "";
    float min = 0.0f;
    float max = 1.0f;
    float step = 1.0f;
    const float *choices = nullptr;
    uint8_t choice_count = 0;
    uint8_t inputs = 0; // bit n set: only has an effect while input n is selected; 0 = always
};

constexpr int kMaxCodecControls = 12;

} // namespace Feature::Audio
