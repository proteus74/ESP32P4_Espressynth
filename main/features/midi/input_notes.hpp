#pragma once

#include <cstdint>

namespace Feature::Midi {

/// What MIDI inputs hold in the synth - notes, sustain pedals, pitch bends - per source, so that a source that
/// goes away (unplugged, Bluetooth lost, messages lost) ends what it started. A source is one device of one
/// connection, 0..14. What two sources hold ends with the last of them. No ESP-IDF in here:
/// tools/audio_engine_parity/input-notes-native.test.mjs runs it on a computer.
class InputNotes {
public:
    static constexpr int kSources = 16;
    static constexpr uint8_t kLost = 15; // holds what a message that did not arrive should have ended

    /** @brief Remembers a channel message that `source` sent to the synth. */
    void track(uint8_t source, uint8_t status, uint8_t data1, uint8_t data2) {
        if (source >= kSources) return;
        const auto bit = static_cast<uint16_t>(1u << source);
        const uint8_t type = status & 0xF0, channel = status & 0x0F;
        if (type == 0x90 && data2 > 0) {
            notes_[channel][data1 & 0x7F] |= bit;
        } else if (type == 0x80 || type == 0x90) {
            notes_[channel][data1 & 0x7F] &= static_cast<uint16_t>(~bit);
        } else if (type == 0xE0) {
            set(bent_[channel], bit, data1 != 0 || data2 != 64);
        } else if (type == 0xB0 && data1 == 64) {
            set(sustain_[channel], bit, data2 >= 64);
        } else if (type == 0xB0 && (data1 == 120 || data1 == 123)) { // all sound off, all notes off: for everybody
            for (uint16_t &note : notes_[channel]) note = 0;
        }
    }

    /**
     * @brief A message of `source` did not reach the synth. What it should have ended is still held there:
     *        it moves to the source kLost, to be ended with release(1 << kLost, ...).
     * @return true if something is held by kLost now.
     */
    bool lost(uint8_t source, uint8_t status, uint8_t data1, uint8_t data2) {
        if (source >= kSources) return false;
        const uint8_t type = status & 0xF0, channel = status & 0x0F;
        uint16_t *held = nullptr;
        if (type == 0x80 || (type == 0x90 && data2 == 0)) held = &notes_[channel][data1 & 0x7F];
        else if (type == 0xB0 && data1 == 64 && data2 < 64) held = &sustain_[channel];
        else if (type == 0xE0 && data1 == 0 && data2 == 64) held = &bent_[channel];
        if (held == nullptr) return false;
        *held = static_cast<uint16_t>((*held & ~(1u << source)) | 1u << kLost);
        return true;
    }

    /**
     * @brief Ends what the sources in `sources` (bit mask) hold and nobody else does: calls
     *        send(source, status, data1, data2) with the lowest of the sources that held it.
     * @param limit Stops after this many messages; the rest stays for the next call.
     * @return Number of messages.
     */
    template <typename Send>
    int release(uint16_t sources, int limit, Send send) {
        int sent = 0;
        const auto end = [&](uint16_t &held, uint8_t status, uint8_t data1, uint8_t data2) {
            const auto mine = static_cast<uint16_t>(held & sources);
            if (mine == 0 || sent >= limit) return;
            held &= static_cast<uint16_t>(~sources);
            if (held != 0) return; // somebody else still holds it
            uint8_t source = 0;
            while ((mine >> source & 1u) == 0) ++source;
            send(source, status, data1, data2);
            ++sent;
        };
        for (uint8_t channel = 0; channel < 16 && sent < limit; ++channel) {
            for (uint8_t note = 0; note < 128; ++note) {
                end(notes_[channel][note], static_cast<uint8_t>(0x80 | channel), note, uint8_t{0});
            }
            end(sustain_[channel], static_cast<uint8_t>(0xB0 | channel), uint8_t{64}, uint8_t{0});
            end(bent_[channel], static_cast<uint8_t>(0xE0 | channel), uint8_t{0}, uint8_t{64});
        }
        return sent;
    }

private:
    static void set(uint16_t &held, uint16_t bit, bool on) {
        held = static_cast<uint16_t>(on ? held | bit : held & ~bit);
    }

    uint16_t notes_[16][128] = {}; // the sources that hold a note
    uint16_t sustain_[16] = {};
    uint16_t bent_[16] = {};
};

} // namespace Feature::Midi
