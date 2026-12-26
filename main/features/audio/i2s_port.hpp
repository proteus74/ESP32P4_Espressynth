#pragma once

#include <atomic>
#include <cstdint>
#include <cstring>

#include "driver/gpio.h"
#include "driver/i2s_std.h"
#include "esp_err.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "sdkconfig.h"

// One I2S port as SynthEngine uses it: a raw 16-bit stereo TX channel, an optional RX channel with a
// capture FIFO, and underrun counting. Shared by the CrowPanel's onboard amp (speaker_manager.hpp)
// and the add-on audio chip (external_audio.hpp).
namespace Feature::Audio {

constexpr uint32_t I2S_SAMPLE_RATE_HZ = 44100; // project-wide, see es8311_manager.hpp

struct I2sPinout {
    int bclk = -1;
    int lrck = -1;
    int dout = -1;
    int din = -1;  // -1 = playback only
    int mclk = -1; // -1 = not wired; otherwise 256 x sample rate = 11.2896 MHz
};

class I2sPort {
public:
    i2s_chan_handle_t tx() const { return tx_; }
    i2s_chan_handle_t rx() const { return rx_; }

    uint32_t underrunCount() const { return underruns_.load(std::memory_order_relaxed); }
    int64_t lastUnderrunUs() const { return last_underrun_us_.load(std::memory_order_relaxed); }
    void resetUnderrunCount() {
        underruns_.store(0, std::memory_order_relaxed);
        last_underrun_us_.store(0, std::memory_order_relaxed);
    }

    /**
     * @brief Creates and configures the channels. MCLK runs from here on; BCLK/LRCK start with the RX
     *        channel (enabled here) or with the first block the synth engine writes.
     * @param use_apll The default source (40 MHz XTAL) needs a fractional divider for 44.1 kHz, whose
     *        period jitter puts inharmonic sidebands on every tone - audible as a metallic ring on pure
     *        sines with a chip that takes its clock from us. The APLL hits 44.1 kHz * 512 exactly.
     */
    esp_err_t init(const char *tag, int port, const I2sPinout &pins, bool use_apll) {
        const bool with_rx = pins.din >= 0;
        if (with_rx && fifo_ == nullptr) {
            fifo_ = static_cast<int16_t *>(heap_caps_malloc(kFifoFrames * 2 * sizeof(int16_t),
                                                            MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT));
            if (fifo_ == nullptr) return ESP_ERR_NO_MEM;
        }

        i2s_chan_config_t chan_cfg = I2S_CHANNEL_DEFAULT_CONFIG(port, I2S_ROLE_MASTER);
        chan_cfg.auto_clear_after_cb = true; // an underrun plays silence instead of stale audio
        chan_cfg.dma_desc_num = CONFIG_AUDIO_I2S_DMA_DESC_NUM;
        chan_cfg.dma_frame_num = CONFIG_AUDIO_I2S_DMA_FRAME_NUM;
        // tx and rx in one call: a second i2s_new_channel() for the same port trips "already occupied".
        i2s_chan_handle_t tx = nullptr;
        i2s_chan_handle_t rx = nullptr;
        esp_err_t err = i2s_new_channel(&chan_cfg, &tx, with_rx ? &rx : nullptr);
        if (err != ESP_OK) {
            ESP_LOGE(tag, "Failed to create I2S channel on port %d: %s", port, esp_err_to_name(err));
            return err;
        }

        i2s_std_config_t std_cfg = {
            .clk_cfg  = I2S_STD_CLK_DEFAULT_CONFIG(I2S_SAMPLE_RATE_HZ),
            .slot_cfg = I2S_STD_PHILIPS_SLOT_DEFAULT_CONFIG(I2S_DATA_BIT_WIDTH_16BIT, I2S_SLOT_MODE_STEREO),
            .gpio_cfg = {
                .mclk = static_cast<gpio_num_t>(pins.mclk),
                .bclk = static_cast<gpio_num_t>(pins.bclk),
                .ws   = static_cast<gpio_num_t>(pins.lrck),
                .dout = static_cast<gpio_num_t>(pins.dout),
                .din  = static_cast<gpio_num_t>(pins.din),
                .invert_flags = {
                    .mclk_inv = false,
                    .bclk_inv = false,
                    .ws_inv   = false,
                },
            },
        };
        if (use_apll) {
            std_cfg.clk_cfg.clk_src = I2S_CLK_SRC_APLL;
            // Without an MCLK pin the ratio is free; 512 tunes the APLL to the frequency
            // pdm_mic_manager.hpp also asks for, so that they can share it.
            if (pins.mclk < 0) std_cfg.clk_cfg.mclk_multiple = I2S_MCLK_MULTIPLE_512;
        }

        // Underruns: on_send_q_ovf fires once the ring has genuinely run out of data. It must be
        // registered before the channel is enabled.
        i2s_event_callbacks_t callbacks = {};
        callbacks.on_send_q_ovf = &I2sPort::onSendQueueOverflow;
        if ((err = i2s_channel_init_std_mode(tx, &std_cfg)) != ESP_OK ||
            (with_rx && (err = i2s_channel_init_std_mode(rx, &std_cfg)) != ESP_OK) ||
            (err = i2s_channel_register_event_callback(tx, &callbacks, this)) != ESP_OK ||
#if !defined(CONFIG_APP_ENABLE_SYNTH)
            // With the synth engine, the engine is the only writer and enables TX together with its
            // first block (SynthEngine.h). Enabling it here would let the ring run dry until then.
            (err = i2s_channel_enable(tx)) != ESP_OK ||
#endif
            (with_rx && (err = i2s_channel_enable(rx)) != ESP_OK)) {
            ESP_LOGE(tag, "Failed to configure I2S%d: %s", port, esp_err_to_name(err));
            // Fails (harmlessly) for a channel that is already running; the handles stay private then.
            i2s_del_channel(tx);
            if (rx != nullptr) i2s_del_channel(rx);
            return err;
        }
        tx_ = tx;
        rx_ = rx;
        return ESP_OK;
    }

    /**
     * @brief Non-blocking read for the engine: fills `frames` samples into `left`/`right` (+/-1.0),
     *        zeros while less than a full block has arrived. Whatever the RX DMA delivered is parked in
     *        a FIFO so a short read never inserts a gap mid-stream. Render task only.
     */
    void read(float *left, float *right, size_t frames) {
        if (rx_ != nullptr && held_ < kFifoFrames) {
            size_t got_bytes = 0;
            i2s_channel_read(rx_, &fifo_[held_ * 2], (kFifoFrames - held_) * 2 * sizeof(int16_t), &got_bytes, 0);
            held_ += got_bytes / (2 * sizeof(int16_t));
        }
        if (frames > held_) {
            for (size_t i = 0; i < frames; ++i) left[i] = right[i] = 0.0f;
            return;
        }
        constexpr float kScale = 1.0f / 32768.0f;
        for (size_t i = 0; i < frames; ++i) {
            left[i]  = static_cast<float>(fifo_[i * 2]) * kScale;
            right[i] = static_cast<float>(fifo_[i * 2 + 1]) * kScale;
        }
        held_ -= frames;
        std::memmove(fifo_, &fifo_[frames * 2], held_ * 2 * sizeof(int16_t));
    }

private:
    static constexpr size_t kFifoFrames = 2048;

    static bool IRAM_ATTR onSendQueueOverflow(i2s_chan_handle_t, i2s_event_data_t *, void *self) {
        auto *port = static_cast<I2sPort *>(self);
        port->underruns_.fetch_add(1, std::memory_order_relaxed);
        port->last_underrun_us_.store(esp_timer_get_time(), std::memory_order_relaxed);
        return false;
    }

    i2s_chan_handle_t tx_ = nullptr;
    i2s_chan_handle_t rx_ = nullptr;
    int16_t *fifo_ = nullptr; // allocated only when the input is used
    size_t held_ = 0;
    std::atomic<uint32_t> underruns_{0};
    std::atomic<int64_t> last_underrun_us_{0};
};

} // namespace Feature::Audio
