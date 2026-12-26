#pragma once

#include <atomic>
#include <cstdint>
#include <cstdlib>

namespace synth
{

// Soft takeover of a learned controller: it moves the value only once its position has reached or crossed it, so
// that the value never jumps. It has to do so again after the value was changed by anything else (a preset, the
// browser, the display) and after another controller was learned. Fed by one task, the rest may be read by any.
class SoftTakeover
{
public:
    static constexpr int kCatch = 3;            // close enough, also for controllers that skip positions
    static constexpr uint32_t kShownMs = 3000;  // how long direction() outlives the last movement

    // `raw` is the position and `target` the present value, both 0..127. True: the controller sets the value.
    bool feed(int controller, int raw, int target, uint32_t nowMs)
    {
        if (controller != controller_)
        {
            controller_ = controller;
            reset();
        }
        if (target != last_) engaged_ = false;
        if (!engaged_) engaged_ = std::abs(raw - target) <= kCatch || (last_ >= 0 && (last_ < target) != (raw < target));
        last_ = raw;
        movedMs_.store(nowMs, std::memory_order_relaxed);
        direction_.store(engaged_ ? 0 : target > raw ? 1 : -1, std::memory_order_relaxed);
        moves_.fetch_add(1, std::memory_order_release);
        return engaged_;
    }

    // The position is unknown from now on, for example because messages were ignored.
    void reset()
    {
        last_ = -1;
        engaged_ = false;
        direction_.store(0, std::memory_order_relaxed);
    }

    // Where the controller has to go: 1 up, -1 down, 0 = it has the value or was not moved lately.
    int direction(uint32_t nowMs) const
    {
        return nowMs - movedMs_.load(std::memory_order_relaxed) < kShownMs ? direction_.load(std::memory_order_relaxed) : 0;
    }

    uint32_t moves() const { return moves_.load(std::memory_order_acquire); }

private:
    int controller_ = -1, last_ = -1;
    bool engaged_ = false;
    std::atomic<int> direction_{0};
    std::atomic<uint32_t> movedMs_{0}, moves_{0};
};

} // namespace synth
