#pragma once

// UI-facing data published by the CHARM engine (no module dependencies, safe to include from UI code).

#include <array>
#include <atomic>
#include <algorithm>
#include <cstdint>

namespace charm
{
/** Wait-free visualisation tap: the audio thread writes, the UI reads the most recent samples (torn reads are harmless). */
struct VisTap
{
    static constexpr int kSize = 4096;
    std::array<std::atomic<float>, kSize> dry {}, wet {};
    std::atomic<int> write { 0 };

    void push (float d, float w) noexcept
    {
        const int i = write.load (std::memory_order_relaxed);
        dry[(size_t) i].store (d, std::memory_order_relaxed);
        wet[(size_t) i].store (w, std::memory_order_relaxed);
        write.store ((i + 1) & (kSize - 1), std::memory_order_release);
    }
    /** Copies the latest n samples (oldest first). */
    void read (float* d, float* w, int n) const noexcept
    {
        n = std::min (n, kSize);
        const int end = write.load (std::memory_order_acquire);
        for (int k = 0; k < n; ++k)
        {
            const int i = (end - n + k) & (kSize - 1);
            if (d) d[k] = dry[(size_t) i].load (std::memory_order_relaxed);
            if (w) w[k] = wet[(size_t) i].load (std::memory_order_relaxed);
        }
    }
};

struct CharmTelemetry
{
    float inDb = -100, outDb = -100, wetDb = -100;   // block RMS (dBFS)
    float inLufs = -70, outLufs = -70;               // short-term loudness
    float autoGainDb = 0;                            // make-up gain applied
    float duckDb = 0;                                // wet reduction by Mix-Ready (broadband estimate, <= 0)
    float drive = 0, echo = 0, space = 0, motion = 0, width = 0; // 0..1 module activity for the UI
    float echoMsL = 0, echoMsR = 0;
    float bpm = 120;
    float motionPhase = 0;                           // 0..1, for pulsing the UI in time
    float magic = 0;                                 // smoothed knob value actually in use
    float throwAmount = 0;                           // 0..1 THROW envelope
    int   flavour = 0;
    bool  hostTempo = false;
    uint32_t serial = 0;
};

} // namespace charm
