#pragma once

#include <cstddef>
#include <cstdint>

#include "SynthConfig.h"
#include "esp_heap_caps.h"

// Fast memory for the audio blocks that the widgets of a graph write and read one after the other
// (GraphBuilder's shareOutputBuffers). Reserved once at start-up, before the network takes its
// share, and used by every graph: nothing in these blocks outlives the render call that wrote it,
// and only the render task calls render.
namespace blockpool
{
constexpr size_t kBlockBytes = synth::kBlockSize * sizeof(float);
constexpr uint16_t kRamBlocks = 36;                 // 18 KB, enough for a 12-voice preset together with the TCM
constexpr size_t kLeaveForOthers = 48 * 1024;       // DMA-capable RAM that Wi-Fi, USB and the display still need

struct Pool
{
    float *tcm = nullptr, *ram = nullptr;
    uint16_t tcmBlocks = 0, ramBlocks = 0;

    uint16_t count() const { return static_cast<uint16_t>(tcmBlocks + ramBlocks); }
    float *block(uint16_t i) const
    {
        return i < tcmBlocks ? tcm + static_cast<size_t>(i) * synth::kBlockSize
                             : ram + static_cast<size_t>(i - tcmBlocks) * synth::kBlockSize;
    }
    bool owns(const float *p) const
    {
        return (p >= tcm && p < tcm + static_cast<size_t>(tcmBlocks) * synth::kBlockSize) ||
               (p >= ram && p < ram + static_cast<size_t>(ramBlocks) * synth::kBlockSize);
    }
};

// MALLOC_CAP_INTERNAL alone would also offer the LP RAM, which is about ten times slower than PSRAM
// behind its cache. DMA-capable memory never is LP RAM.
inline Pool reserve()
{
    Pool pool;
    for (uint16_t blocks = 15; blocks > 0 && pool.tcm == nullptr; --blocks)
    {
        pool.tcm = static_cast<float *>(heap_caps_aligned_calloc(64, blocks, kBlockBytes, MALLOC_CAP_SPM | MALLOC_CAP_8BIT));
        if (pool.tcm != nullptr) pool.tcmBlocks = blocks;
    }
    constexpr uint32_t kRamCaps = MALLOC_CAP_INTERNAL | MALLOC_CAP_DMA | MALLOC_CAP_8BIT;
    if (heap_caps_get_free_size(kRamCaps) >= kRamBlocks * kBlockBytes + kLeaveForOthers)
    {
        pool.ram = static_cast<float *>(heap_caps_aligned_calloc(64, kRamBlocks, kBlockBytes, kRamCaps));
        if (pool.ram != nullptr) pool.ramBlocks = kRamBlocks;
    }
    return pool;
}

inline const Pool &pool()
{
    static const Pool instance = reserve();
    return instance;
}
} // namespace blockpool
