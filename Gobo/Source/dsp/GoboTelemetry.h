#pragma once

#include <array>
#include <cstdint>

/**
    Snapshot published by the audio thread for the editor (~every 2 hops).
    Plain data, fixed size, no pointers: safe to copy through a TripleBuffer.
*/
struct GoboTelemetry
{
    static constexpr int kSpectrumPoints = 240;    // 1/24-octave, log-spaced 20 Hz .. 20 kHz
    static constexpr int kMaxBands       = 64;     // ERB bands (numBands in use)

    enum class State : int
    {
        noReference = 0,   // sidechain bus disabled / no channels
        guard,             // never-worse protection fired (latched 2 s)
        listening,         // reference below the gate
        learning,          // Learn pass in progress
        hold,              // path frozen
        localSource,       // wanted source dominant: adaptation effectively paused
        tracking           // continuous adaptation
    };

    //==============================================================================
    // Spectra in dBFS-ish (power, display only)
    std::array<float, kSpectrumPoints> micDb {}, modelDb {}, outDb {};

    // Per ERB band
    int numBands = 0;
    std::array<float, kMaxBands> bandHz {};         // centre frequencies
    std::array<float, kMaxBands> bleedDb {};        // modelled bleed level in the input
    std::array<float, kMaxBands> residualOutDb {};  // what is left of the bleed at the output (estimate)
    std::array<float, kMaxBands> removedDb {};      // dB removed in this band (>= 0)
    std::array<float, kMaxBands> ceilingDb {};      // linear ceiling: -10 log10(eta)  (0..60)
    std::array<float, kMaxBands> residualGainDb {}; // residual-stage gain (<= 0)
    std::array<uint8_t, kMaxBands> localDominant {};// 1 if the wanted source dominates this band
    std::array<uint8_t, kMaxBands> inFocus {};      // 1 if inside the focus band

    //==============================================================================
    // Scalars
    float removedTotalDb    = 0.0f;   // REMOVED readout (held when no bleed-dominant frames)
    float removedLinearDb   = 0.0f;   // part of it from the linear stage
    float removedResidualDb = 0.0f;   // part of it from the residual stage
    float erleDb            = 0.0f;   // ERLE estimate of the linear canceller
    float confidence        = 0.0f;   // 0..1
    float bleedToSourceDb   = 0.0f;   // modelled bleed vs local source, 3 s
    float refLevelDb        = -120.0f;
    float micLevelDb        = -120.0f;
    float outLevelDb        = -120.0f;
    float refCoherence      = 1.0f;   // sidechain L/R coherence (C_LR)
    float learnProgress     = 0.0f;   // 0..1 while learning
    int   refModeInEffect   = 0;      // 0 = mono (sum or mono SC), 1 = dual
    int   guardCount        = 0;
    bool  refConnected      = false;
    bool  refActive         = false;
    bool  guardLatched      = false;
    bool  learnComplete     = false;
    bool  bypassed          = false;
    State state             = State::noReference;

    int    lookaheadSamples = 0;  // zero lag of the learned path, in samples
    int    refOffsetSamples = 0;  // extra reference delay (Ref Offset)
    int    latencySamples = 0;
    int    hop            = 256;
    double sampleRate     = 48000.0;
    unsigned frameCounter = 0;
};

/**
    Learned-path snapshot (published every 8 hops, separately from the meters
    because it is large). Main channel 0, one trace per reference input.
*/
struct GoboPathSnapshot
{
    static constexpr int kMaxIrTaps = 16384;

    int   irLength         = 0;     // taps in use (after decimation)
    int   irCount          = 0;     // 1 (mono-sum / mono SC) or 2 (dual: Ref L, Ref R)
    int   irDecimation     = 1;     // ir[i] is tap i * irDecimation of the true path
    int   lookaheadSamples = 0;     // zero lag is at this (undecimated) tap index
    int   refOffsetSamples = 0;     // extra reference delay, add to the readout
    double sampleRate      = 48000.0;
    unsigned serial        = 0;     // increments on every publish
    std::array<std::array<float, kMaxIrTaps>, 2> ir {};
};
