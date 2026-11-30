#pragma once

// UI-facing data published by the CHARM engine (no module dependencies, safe to include from UI code).

#include <array>
#include <atomic>
#include <algorithm>
#include <cstdint>

namespace charm
{
struct CharmTelemetry
{
    float inDb = -100, outDb = -100, wetDb = -100;   // block RMS (dBFS)
    float inPeakDb = -100, outPeakDb = -100;         // sample peak (dBFS) since the previous pullTelemetry()
    float inLufs = -70, outLufs = -70;               // momentary loudness (BS.1770, 400 ms window)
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
