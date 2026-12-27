#pragma once

#include <cmath>
#include <cstddef>
#include <cstring>
#include <initializer_list>

#include "DspPrimitives.h"
#include "NodeTypes.h"
#include "SynthConfig.h"

// One equalizer band for a stereo signal: an RBJ cookbook biquad (Direct Form II transposed), the
// same curves as the browser's BiquadFilterNode. Used by both equalizer widgets.
struct EqBand
{
    float b0 = 1.0f, b1 = 0.0f, b2 = 0.0f, a1 = 0.0f, a2 = 0.0f;
    float z1[2] = {}, z2[2] = {}; // left, right
    bool flat = true;             // 0 dB: passes everything through unchanged

    // Out of range values are limited like in the widgets.
    void set(EqFilterKind kind, float frequencyHz, float q, float gainDb)
    {
        auto limit = [](float value, float lo, float hi) { return !(value >= lo) ? lo : (value > hi ? hi : value); };
        constexpr float kSampleRate = static_cast<float>(synth::kSampleRate);
        const float w0 = 2.0f * kDspPi * limit(frequencyHz, 20.0f, kSampleRate * 0.5f - 1.0f) / kSampleRate;
        const float sine = sinf(w0), cosine = cosf(w0);
        const float alpha = sine / (2.0f * limit(q, 0.1f, 20.0f));
        const float db = limit(gainDb, -15.0f, 15.0f);
        const float a = powf(10.0f, db / 40.0f);
        const bool boosts = kind != EqFilterKind::HighPass && kind != EqFilterKind::LowPass;
        flat = boosts && db == 0.0f;
        float n0, n1, n2, d0, d1, d2;
        switch (kind)
        {
        case EqFilterKind::HighPass:
        case EqFilterKind::LowPass:
        {
            const float edge = kind == EqFilterKind::LowPass ? 1.0f - cosine : -(1.0f + cosine);
            n1 = edge;
            n0 = n2 = 0.5f * fabsf(edge);
            d0 = 1.0f + alpha;
            d1 = -2.0f * cosine;
            d2 = 1.0f - alpha;
            break;
        }
        case EqFilterKind::HighShelf:
        case EqFilterKind::LowShelf:
        {
            const float sign = kind == EqFilterKind::LowShelf ? 1.0f : -1.0f;
            // Q 1 is the browser's shelf, the steepest one that does not overshoot.
            const float slope = 2.0f * sqrtf(a) * alpha * 1.41421356f;
            const float up = a + 1.0f, down = (a - 1.0f) * sign;
            n0 = a * (up - down * cosine + slope);
            n1 = 2.0f * a * (down - up * cosine);
            n2 = a * (up - down * cosine - slope);
            d0 = up + down * cosine + slope;
            d1 = -2.0f * (down + up * cosine);
            d2 = up + down * cosine - slope;
            break;
        }
        default:
            n0 = 1.0f + alpha * a;
            d1 = n1 = -2.0f * cosine;
            n2 = 1.0f - alpha * a;
            d0 = 1.0f + alpha / a;
            d2 = 1.0f - alpha / a;
            break;
        }
        const float scale = 1.0f / d0;
        b0 = n0 * scale;
        b1 = n1 * scale;
        b2 = n2 * scale;
        a1 = d1 * scale;
        a2 = d2 * scale;
    }

    void reset() { z1[0] = z1[1] = z2[0] = z2[1] = 0.0f; }

    // What is left inside is far below anything audible (more than 190 dB below 5 V).
    bool decayed() const
    {
        constexpr float kQuiet = 1e-9f;
        return fabsf(z1[0]) < kQuiet && fabsf(z1[1]) < kQuiet && fabsf(z2[0]) < kQuiet && fabsf(z2[1]) < kQuiet;
    }

    void flushDenorms()
    {
        for (float *z : {&z1[0], &z1[1], &z2[0], &z2[1]}) *z = dsp::flushDenorm(*z);
    }
};

namespace dsp
{
// Two bands in a row over both channels, or one (`second` == nullptr). Four filters at a time keep
// the FPU busy while each waits for its own last result. in == out is fine.
inline void processEqBands(EqBand &first, EqBand *second, const float *inL, const float *inR, float *outL, float *outR,
                           size_t frames)
{
    struct Memory
    {
        float z1, z2;
    };
    auto step = [](const EqBand &band, Memory &m, float x)
    {
        const float y = band.b0 * x + m.z1;
        m.z1 = band.b1 * x - band.a1 * y + m.z2;
        m.z2 = band.b2 * x - band.a2 * y;
        return y;
    };
    const EqBand a = first; // copies: the coefficients stay in registers
    Memory aL{a.z1[0], a.z2[0]}, aR{a.z1[1], a.z2[1]};
    if (second == nullptr)
    {
        for (size_t i = 0; i < frames; ++i)
        {
            const float l = inL[i], r = inR[i];
            outL[i] = step(a, aL, l);
            outR[i] = step(a, aR, r);
        }
    }
    else
    {
        const EqBand b = *second;
        Memory bL{b.z1[0], b.z2[0]}, bR{b.z1[1], b.z2[1]};
        for (size_t i = 0; i < frames; ++i)
        {
            const float l = step(a, aL, inL[i]), r = step(a, aR, inR[i]);
            outL[i] = step(b, bL, l);
            outR[i] = step(b, bR, r);
        }
        second->z1[0] = bL.z1;
        second->z2[0] = bL.z2;
        second->z1[1] = bR.z1;
        second->z2[1] = bR.z2;
        second->flushDenorms();
    }
    first.z1[0] = aL.z1;
    first.z2[0] = aL.z2;
    first.z1[1] = aR.z1;
    first.z2[1] = aR.z2;
    first.flushDenorms();
}

// `bands` in a row, without those that change nothing. True if the output is silent.
inline bool processEq(EqBand *bands, int count, const float *inL, const float *inR, float *outL, float *outR,
                      size_t frames, bool silentInput)
{
    EqBand *waiting = nullptr;
    bool untouched = true;
    auto run = [&](EqBand &first, EqBand *second)
    {
        processEqBands(first, second, inL, inR, outL, outR, frames);
        inL = outL;
        inR = outR;
        untouched = false;
    };
    for (int i = 0; i < count; ++i)
    {
        if ((bands[i].flat || (silentInput && untouched && waiting == nullptr)) && bands[i].decayed())
        {
            bands[i].reset();
            continue;
        }
        if (waiting == nullptr)
        {
            waiting = &bands[i];
            continue;
        }
        run(*waiting, &bands[i]);
        waiting = nullptr;
    }
    if (waiting != nullptr) run(*waiting, nullptr);
    if (!untouched) return false;
    if (inL != outL) memcpy(outL, inL, frames * sizeof(float));
    if (inR != outR) memcpy(outR, inR, frames * sizeof(float));
    return silentInput;
}
} // namespace dsp
