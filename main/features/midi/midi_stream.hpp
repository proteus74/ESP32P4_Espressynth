#pragma once

#include <cstdint>

namespace Feature::Midi {

/// Decoder for a MIDI byte stream as a DIN or TRS socket delivers it: running status, real-time bytes anywhere,
/// system exclusive skipped. No ESP-IDF in here: tools/audio_engine_parity/ble-midi-native.test.mjs runs it.
class StreamParser {
public:
    /** @brief Data bytes after a status byte. 0 for real-time and for everything that is not decoded. */
    static uint8_t data_length(uint8_t status) {
        if (status < 0x80) return 0;
        if (status < 0xF0) return (status & 0xF0) == 0xC0 || (status & 0xF0) == 0xD0 ? 1 : 2;
        if (status == 0xF2) return 2;
        if (status == 0xF1 || status == 0xF3) return 1;
        return 0;
    }

    /** @brief Takes the next byte; emit(status, data1, data2) is called when it completes a message. */
    template <typename Emit>
    void feed(uint8_t byte, Emit emit) {
        if (byte >= 0xF8) { // real-time: may come between the bytes of any other message
            emit(byte, uint8_t{0}, uint8_t{0});
            return;
        }
        if ((byte & 0x80) != 0) {
            sysex_ = byte == 0xF0;
            status_ = data_length(byte) != 0 ? byte : uint8_t{0}; // nothing follows F6, F7 and the undefined ones
            count_ = 0;
            return;
        }
        if (sysex_ || status_ == 0) return;
        data_[count_++] = byte;
        if (count_ < data_length(status_)) return;
        emit(status_, data_[0], count_ > 1 ? data_[1] : uint8_t{0});
        count_ = 0;
        if (status_ >= 0xF0) status_ = 0; // only channel messages have a running status
    }

private:
    uint8_t status_ = 0; // the message that data bytes belong to, 0 = none
    uint8_t data_[2] = {};
    uint8_t count_ = 0;
    bool sysex_ = false;
};

} // namespace Feature::Midi
