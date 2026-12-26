#pragma once

#include <cstddef>
#include <cstdint>

/// Decoder for BLE-MIDI packets ("MIDI over Bluetooth Low Energy" 1.0). One per connection: a system exclusive
/// message may run over several packets. No ESP-IDF in here: tools/audio_engine_parity/ble-midi-native.test.mjs
/// runs it on a computer.
namespace Feature::BLE {

class MidiParser {
public:
    /** @brief Data bytes after a status byte. 0 for real-time and for everything that is not decoded. */
    static uint8_t data_length(uint8_t status) {
        if (status < 0x80) return 0;
        if (status < 0xF0) return (status & 0xF0) == 0xC0 || (status & 0xF0) == 0xD0 ? 1 : 2;
        if (status == 0xF2) return 2;                   // song position
        if (status == 0xF1 || status == 0xF3) return 1; // time code quarter frame, song select
        return 0;
    }

    /**
     * @brief Decodes one packet: a notification, or what a central wrote.
     *
     * emit(status, data1, data2, time) is called for every complete channel, system common and real-time
     * message, `time` being the sender's clock in milliseconds (13 bits, wraps every 8.192 s). System exclusive
     * content is skipped. A message that the end of the packet cuts off is dropped.
     */
    template <typename Emit>
    void parse(const uint8_t *data, size_t length, Emit emit) {
        if (data == nullptr || length < 2 || (data[0] & 0x80) == 0) return; // no header byte
        uint8_t high = data[0] & 0x3F;
        int low = -1; // no timestamp byte so far
        uint8_t running = 0;
        size_t i = 1;
        const auto time = [&] { return static_cast<uint16_t>(high << 7 | (low < 0 ? 0 : low)); };
        // Reads the data bytes of a message. False: the packet ends inside it.
        const auto take = [&](uint8_t status, uint8_t count) {
            if (i + count > length) return false;
            if ((data[i] & 0x80) != 0) return true; // no data where it belongs: read on from here
            if (count > 1 && (data[i + 1] & 0x80) != 0) {
                ++i; // half a message
                return true;
            }
            const uint8_t first = data[i], second = count > 1 ? data[i + 1] : uint8_t{0};
            i += count;
            emit(status, first, second, time());
            return true;
        };
        while (i < length) {
            if ((data[i] & 0x80) != 0) { // a timestamp byte
                const int next = data[i] & 0x7F;
                if (next < low) high = (high + 1) & 0x3F; // its low part wrapped
                low = next;
                if (++i >= length) break;
                if ((data[i] & 0x80) == 0) continue; // data follows: running status with a time of its own
                const uint8_t status = data[i++];
                if (status >= 0xF8) { // real-time: one byte, touches neither running status nor a system exclusive
                    emit(status, uint8_t{0}, uint8_t{0}, time());
                    continue;
                }
                sysex_ = status == 0xF0;
                running = status < 0xF0 ? status : uint8_t{0};
                const uint8_t count = data_length(status);
                if (count == 0) continue; // start or end of a system exclusive, tune request, undefined
                if (!take(status, count)) break;
                continue;
            }
            // A data byte without a timestamp in front of it.
            if (sysex_ || running == 0) { // system exclusive content, or nothing it could belong to
                ++i;
                continue;
            }
            if (!take(running, data_length(running))) break;
        }
    }

    /** @brief Forgets a system exclusive message in progress, for a new connection. */
    void reset() { sysex_ = false; }

private:
    bool sysex_ = false; // inside a system exclusive message, also from one packet to the next
};

} // namespace Feature::BLE
