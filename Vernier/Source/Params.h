#pragma once

#include <juce_audio_processors/juce_audio_processors.h>
#include "dsp/EqEngine.h"

/** VERNIER parameter IDs, ranges, text and the snapshot the audio thread reads every block. */
namespace vparams
{
using vernier::kNumBands;

inline juce::String bandId (int band, const char* name) { return "b" + juce::String (band + 1) + "_" + name; }

namespace ids
{
    inline constexpr const char* used = "used";
    inline constexpr const char* on = "on";
    inline constexpr const char* shape = "shape";
    inline constexpr const char* freq = "freq";
    inline constexpr const char* gain = "gain";
    inline constexpr const char* q = "q";
    inline constexpr const char* slope = "slope";
    inline constexpr const char* place = "place";
    inline constexpr const char* dyn = "dyn";
    inline constexpr const char* range = "range";
    inline constexpr const char* thresh = "thresh";
    inline constexpr const char* ratio = "ratio";
    inline constexpr const char* attack = "attack";
    inline constexpr const char* release = "release";
    inline constexpr const char* sc = "sc";
    inline constexpr const char* below = "below";

    inline constexpr const char* mode = "mode";
    inline constexpr const char* gainScale = "gainScale";
    inline constexpr const char* outGain = "outGain";
    inline constexpr const char* outPan = "outPan";
    inline constexpr const char* autoGain = "autoGain";
    inline constexpr const char* polarity = "polarity";
    inline constexpr const char* delta = "delta";
    inline constexpr const char* bypass = "bypass";
}

inline const juce::StringArray& shapeNames()
{
    static const juce::StringArray s { "Bell", "Low Shelf", "High Shelf", "Low Cut", "High Cut", "Notch", "Band Pass", "Tilt Shelf", "Flat Tilt" };
    return s;
}
inline const juce::StringArray& slopeNames()
{
    static const juce::StringArray s { "6 dB/oct", "12 dB/oct", "18 dB/oct", "24 dB/oct", "30 dB/oct", "36 dB/oct", "48 dB/oct", "72 dB/oct", "96 dB/oct", "Brickwall" };
    return s;
}
inline const juce::StringArray& placeNames()
{
    static const juce::StringArray s { "Stereo", "Left", "Right", "Mid", "Side" };
    return s;
}
inline const juce::StringArray& modeNames()
{
    static const juce::StringArray s { "Zero Latency", "Natural Phase", "Linear Phase Low", "Linear Phase Medium",
                                       "Linear Phase High", "Linear Phase Very High", "Linear Phase Maximum" };
    return s;
}

/** Default frequency of band n before the user places it (spread over the audible range). */
inline float defaultFreq (int band) { return (float) (40.0 * std::pow (12000.0 / 40.0, band / (double) (kNumBands - 1))); }

// ------------------------------------------------------------------ text
inline juce::String freqText (float hz)
{
    if (hz >= 1000.0f) return juce::String (hz / 1000.0f, hz >= 10000.0f ? 1 : 2) + " kHz";
    return juce::String (hz, hz < 100.0f ? 1 : 0) + " Hz";
}
inline float freqFromText (const juce::String& t)
{
    auto s = t.trim().toLowerCase();
    double v = s.retainCharacters ("0123456789.-").getDoubleValue();
    if (s.containsChar ('k')) v *= 1000.0;
    return (float) juce::jlimit (10.0, 30000.0, v);
}
inline juce::String dbText (float db, int decimals = 1)
{
    return (db > 0.0f ? "+" : "") + juce::String (db, decimals) + " dB";
}
inline float firstNumber (const juce::String& t) { return t.retainCharacters ("0123456789.-").getFloatValue(); }

juce::AudioProcessorValueTreeState::ParameterLayout createLayout();

/** Raw parameter pointers for one band (read on the audio thread). */
struct BandPtrs
{
    std::atomic<float>* p[16] {};
    enum { used, on, shape, freq, gain, q, slope, place, dyn, range, thresh, ratio, attack, release, sc, below };
};

struct Pointers
{
    std::array<BandPtrs, kNumBands> bands {};
    std::atomic<float>* mode = nullptr;
    std::atomic<float>* gainScale = nullptr;
    std::atomic<float>* outGain = nullptr;
    std::atomic<float>* outPan = nullptr;
    std::atomic<float>* autoGain = nullptr;
    std::atomic<float>* polarity = nullptr;
    std::atomic<float>* delta = nullptr;
    std::atomic<float>* bypass = nullptr;

    void attach (juce::AudioProcessorValueTreeState&);
    /** Copies the current values into `out` (no allocation). */
    void snapshot (vernier::EngineParams& out) const noexcept;
    vernier::ProcMode mode_() const noexcept;
};
} // namespace vparams
