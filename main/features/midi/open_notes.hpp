#pragma once

#include <cstdint>
#include <cstring>

namespace Feature::Midi {

/// Which notes and pitch bends receivers still hold, per origin, so that every one can be ended. No ESP-IDF in here:
/// tools/audio_engine_parity/open-notes-native.test.mjs runs it on a computer.
class OpenNotes {
public:
    /** @brief Remembers a message that goes to `ports`. A note-off is widened to where its note-on went. */
    uint8_t track(uint8_t ports, uint8_t status, uint8_t data1, uint8_t data2) {
        const uint8_t type = status & 0xF0, channel = status & 0x0F;
        if (type == 0x90 && data2 > 0) {
            notes_[channel][data1 & 0x7F] |= ports;
        } else if (type == 0x80 || type == 0x90) {
            uint8_t &open = notes_[channel][data1 & 0x7F];
            ports |= open;
            open = 0;
        } else if (type == 0xE0) {
            bent_[channel] = data1 == 0 && data2 == 64 ? 0 : static_cast<uint8_t>(bent_[channel] | ports);
        }
        return ports;
    }

    /** @brief Calls send(ports, status, data1, data2) for everything still open and forgets it. */
    template <typename Send>
    void release(Send send) {
        for (uint8_t channel = 0; channel < 16; ++channel) {
            for (uint8_t note = 0; note < 128; ++note)
                if (notes_[channel][note] != 0) send(notes_[channel][note], static_cast<uint8_t>(0x80 | channel), note, uint8_t{0});
            if (bent_[channel] != 0) send(bent_[channel], static_cast<uint8_t>(0xE0 | channel), uint8_t{0}, uint8_t{64});
        }
        std::memset(notes_, 0, sizeof(notes_));
        std::memset(bent_, 0, sizeof(bent_));
    }

private:
    uint8_t notes_[16][128] = {}; // the ports a note sounds at
    uint8_t bent_[16] = {};
};

} // namespace Feature::Midi
