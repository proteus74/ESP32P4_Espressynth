#pragma once

#include <atomic>
#include <cmath>
#include <cstddef>
#include <cstdint>

// Play/stop and musical position of the whole device, and the follower for incoming MIDI clock. The render task
// calls beginBlock() once per block; nodes read grid(), everything else reads the atomics. No ESP-IDF in here, so
// tools/audio_engine_parity/transport-native.test.mjs can run it on a computer.
namespace synth
{

constexpr int kMidiTicksPerBeat = 24;
constexpr int kMidiTicksPerStep = 6; // a step is a sixteenth note

// The sixteenth-note grid of the block being rendered. While it is not active, nodes count on their own.
struct ClockGrid
{
    bool active = false;
    bool running = false;    // the "Run" output of the Clock node
    int32_t lineSample = -1; // where in this block the next step begins, -1 = not in this block
    float phase = 0.0f;      // position within the step at the start of the block, 0..1
    float phasePerSample = 0.0f;
};

class Transport
{
public:
    // Clock bytes to send, in order, with their sample within the block.
    struct Output
    {
        uint8_t status;
        uint16_t sample;
    };
    static constexpr size_t kMaxOutputs = 8;

    explicit Transport(float sampleRate) : sampleRate_(sampleRate) {}

    // From any task. The last request before a block wins.
    void requestRun(bool run) { request_.store(run ? 1 : 0, std::memory_order_relaxed); }
    bool running() const { return runningShared_.load(std::memory_order_relaxed); }
    bool clockPresent() const { return presentShared_.load(std::memory_order_relaxed); }
    bool external() const { return externalShared_.load(std::memory_order_relaxed); }
    // Tempo of the incoming clock, 0 before the first one.
    float externalBpm() const { return externalBpmShared_.load(std::memory_order_relaxed); }

    // The rest belongs to the render task.
    const ClockGrid &grid() const { return grid_; }
    int64_t blockUs() const { return static_cast<int64_t>(blockUs_); }
    const Output *outputs() const { return outputs_; }
    size_t outputCount() const { return outputCount_; }

    // Advances to the block that starts now. `internalBpm` counts while `external` is off.
    void beginBlock(int64_t nowUs, size_t frames, bool external, float internalBpm)
    {
        smoothBlockTime(nowUs, previousFrames_);
        pos_ += rate_ * static_cast<double>(previousFrames_);
        previousFrames_ = frames;
        outputCount_ = 0;
        restarting_ = false;

        if (external != external_)
        {
            external_ = external;
            startOnTick_ = false;
            present_ = false;
            acquiring_ = false;
            everTicked_ = false;
        }
        if (!external_ || !everTicked_) rate_ = ticksPerSample(internalBpm);
        if (present_ && blockUs_ - static_cast<double>(lastTickUs_) > kLostUs) present_ = false;
        if (external_ && startOnTick_ && blockUs_ - static_cast<double>(startUs_) > kStartWaitUs)
        {
            startOnTick_ = false; // a sender without clock
            start();
        }

        const int request = request_.exchange(-1, std::memory_order_relaxed);
        if (request == 1) start();
        else if (request == 0) stop();
        if (startPending_ && !restarting_)
        {
            startPending_ = false;
            begin(external_ ? pos_ : 0.0);
        }
    }

    // Incoming clock (0xF8), start, continue or stop, between beginBlock() and finishBlock().
    void clockIn(uint8_t status, int64_t us)
    {
        if (!external_) return;
        if (status == 0xFA || status == 0xFB)
        {
            startOnTick_ = true; // step one is the next clock, not the start message
            startUs_ = us;
        }
        else if (status == 0xFC)
        {
            startOnTick_ = false;
            stop();
        }
        else if (status == 0xF8)
            tick(us);
    }

    void finishBlock()
    {
        const double end = pos_ + rate_ * static_cast<double>(previousFrames_);
        const bool counting = running_ || (external_ && everTicked_);

        // A line that lies far back was jumped over; a line just missed still counts.
        if (static_cast<double>(nextStep_ * kMidiTicksPerStep) < pos_ - kMidiTicksPerStep * 0.5)
            nextStep_ = static_cast<int64_t>(std::ceil(pos_ / kMidiTicksPerStep));
        const double line = static_cast<double>(nextStep_ * kMidiTicksPerStep);
        grid_.lineSample = -1;
        if (rate_ > 0.0 && line < end && !startPending_)
        {
            if (counting) grid_.lineSample = sampleOf(line);
            ++nextStep_;
        }
        const double steps = pos_ / kMidiTicksPerStep;
        grid_.phase = static_cast<float>(steps - std::floor(steps));
        if (rate_ != phaseRate_)
        {
            phaseRate_ = rate_;
            grid_.phasePerSample = static_cast<float>(rate_ / kMidiTicksPerStep);
        }
        grid_.active = counting;
        grid_.running = running_;

        if (static_cast<double>(nextTick_) < pos_ - 1.0) nextTick_ = static_cast<int64_t>(std::ceil(pos_));
        while (rate_ > 0.0 && static_cast<double>(nextTick_) < end)
        {
            if (!external_) push(0xF8, sampleOf(static_cast<double>(nextTick_)));
            ++nextTick_;
        }

        runningShared_.store(running_ || startPending_, std::memory_order_relaxed);
        presentShared_.store(external_ && present_, std::memory_order_relaxed);
        externalShared_.store(external_, std::memory_order_relaxed);
        if (external_ && present_ && !acquiring_) publishBpm();
    }

private:
    static constexpr double kLostUs = 500000.0;      // 20 BPM still sends a clock every 125 ms
    static constexpr double kStartWaitUs = 300000.0; // for the first clock after a start
    static constexpr int kAcquireTicks = 24;
    // Loop filter for the arrival jitter of the clock: critically damped, settles within about a beat.
    static constexpr double kPhaseGain = 0.15, kRateGain = 0.005;

    // The FPU has no double, so a division takes about a microsecond: the ones whose operands
    // hardly ever change keep their last result.
    double ticksPerSample(double bpm)
    {
        if (bpm != ratedBpm_)
        {
            ratedBpm_ = bpm;
            bpmRate_ = std::isfinite(bpm) && bpm > 0.0 ? bpm * kMidiTicksPerBeat / 60.0 / sampleRate_ : 0.0;
        }
        return bpmRate_;
    }

    int32_t sampleOf(double position) const
    {
        const double sample = (position - pos_) / rate_;
        return sample <= 0.0 ? 0 : static_cast<int32_t>(sample);
    }

    void push(uint8_t status, int32_t sample)
    {
        if (outputCount_ < kMaxOutputs) outputs_[outputCount_++] = {status, static_cast<uint16_t>(sample)};
    }

    // Blocks are rendered whenever the output buffer has room. This is the even time behind it.
    void smoothBlockTime(int64_t nowUs, size_t frames)
    {
        if (frames != timedFrames_)
        {
            timedFrames_ = frames;
            framesUs_ = static_cast<double>(frames) * 1e6 / sampleRate_;
        }
        blockUs_ += framesUs_;
        const double error = static_cast<double>(nowUs) - blockUs_;
        if (error > 20000.0 || error < -20000.0) blockUs_ = static_cast<double>(nowUs);
        else blockUs_ += error * 0.02;
    }

    void start()
    {
        if (running_)
        {
            // Sequencers restart on a rising "Run", so it has to fall for one block.
            running_ = false;
            startPending_ = restarting_ = true;
            return;
        }
        begin(0.0);
    }

    // Step one at `position`. A start by hand keeps the count of an incoming clock and joins its grid.
    void begin(double position, bool byClock = false)
    {
        running_ = true;
        if (external_ && present_ && !byClock) return;
        pos_ = position;
        nextStep_ = nextTick_ = 0;
        tickCount_ = 0;
        if (!external_) push(0xFA, 0);
    }

    void stop()
    {
        if ((running_ || startPending_) && !external_) push(0xFC, 0);
        running_ = startPending_ = false;
    }

    void tick(int64_t us)
    {
        const double age = (blockUs_ - static_cast<double>(us)) * sampleRate_ / 1e6; // in samples
        if (!present_)
        {
            // First clock, or back after a gap: go on from where the own count is.
            present_ = acquiring_ = true;
            acquired_ = 0;
            acquireUs_ = us;
            tickCount_ = std::llround(pos_ - age * rate_);
            everTicked_ = true;
        }
        else
        {
            ++tickCount_;
            ++acquired_;
        }
        lastTickUs_ = us;

        if (startOnTick_)
        {
            startOnTick_ = false;
            const double position = std::fmax(0.0, age * rate_);
            if (running_)
            {
                running_ = false;
                startPending_ = restarting_ = true;
                pos_ = position;
                nextStep_ = 0;
                tickCount_ = 0;
            }
            else
                begin(position, true);
            return;
        }

        if (acquiring_)
        {
            const double samples = static_cast<double>(us - acquireUs_) * sampleRate_ / 1e6;
            if (acquired_ > 0 && samples > 0.0) rate_ = acquired_ / samples;
            pos_ = static_cast<double>(tickCount_) + age * rate_;
            if (acquired_ >= kAcquireTicks) acquiring_ = false;
            return;
        }
        const double error = static_cast<double>(tickCount_) - (pos_ - age * rate_);
        if (error > 1.0 || error < -1.0)
        {
            acquiring_ = true; // the tempo jumped
            acquired_ = 0;
            acquireUs_ = us;
            pos_ = static_cast<double>(tickCount_) + age * rate_;
            return;
        }
        pos_ += kPhaseGain * error;
        rate_ += kRateGain * error * rate_;
    }

    void publishBpm()
    {
        const float bpm = static_cast<float>(rate_ * sampleRate_ * 60.0 / kMidiTicksPerBeat);
        const float shown = externalBpmShared_.load(std::memory_order_relaxed);
        // One decimal, and a change has to be clearer than the rest of the jitter.
        if (std::fabs(bpm - shown) > 0.08f)
            externalBpmShared_.store(std::round(bpm * 10.0f) / 10.0f, std::memory_order_relaxed);
    }

    const double sampleRate_;
    double blockUs_ = 0.0;
    double ratedBpm_ = 0.0, bpmRate_ = 0.0; // see ticksPerSample()
    double framesUs_ = 0.0;                 // length of timedFrames_ samples
    size_t timedFrames_ = 0;
    double phaseRate_ = 0.0; // the rate behind grid_.phasePerSample
    size_t previousFrames_ = 0;
    double pos_ = 0.0;  // in MIDI clocks since step one
    double rate_ = 0.0; // MIDI clocks per sample
    int64_t nextStep_ = 0, nextTick_ = 0, tickCount_ = 0;
    int64_t lastTickUs_ = 0, startUs_ = 0, acquireUs_ = 0;
    int acquired_ = 0;
    bool external_ = false, running_ = false, present_ = false, acquiring_ = false, everTicked_ = false;
    bool startOnTick_ = false, startPending_ = false, restarting_ = false;
    ClockGrid grid_;
    Output outputs_[kMaxOutputs] = {};
    size_t outputCount_ = 0;

    std::atomic<int8_t> request_{-1};
    std::atomic<bool> runningShared_{false}, presentShared_{false}, externalShared_{false};
    std::atomic<float> externalBpmShared_{0.0f};
};

} // namespace synth
