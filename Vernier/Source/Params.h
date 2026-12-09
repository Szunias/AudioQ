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
namespace textdetail
{
    inline bool isDigit (char c) noexcept { return c >= '0' && c <= '9'; }

    /** Reads the first number in s at or after `pos`: an optional sign right before it, digits, and a fraction after
        a decimal point, or after a comma between digits ("1,5" is 1.5: on many keyboards the keypad's decimal key
        types a comma). Leaves `pos` just past it; false when there is none. Locale-independent. */
    inline bool readNumber (const std::string& s, size_t& pos, double& value)
    {
        size_t i = pos;
        while (i < s.size() && ! isDigit (s[i]) && ! (s[i] == '.' && i + 1 < s.size() && isDigit (s[i + 1]))) ++i;
        if (i == s.size()) return false;
        const bool negative = i > 0 && s[i - 1] == '-';
        std::string token;
        for (; i < s.size() && isDigit (s[i]); ++i) token += s[i];
        if (i + 1 < s.size() && isDigit (s[i + 1]) && (s[i] == '.' || (s[i] == ',' && ! token.empty())))
            for (token += '.', ++i; i < s.size() && isDigit (s[i]); ++i) token += s[i];
        pos = i;
        value = juce::String (token).getDoubleValue();   // (JUCE's reader ignores the C locale's decimal point)
        if (negative) value = -value;
        return true;
    }

    /** A note name as the display writes it: letter, optional # or b, octave -1 .. 9 (A4 = 440 Hz, C4 = middle C),
        optional cents ("A4 +12c"). s is trimmed and lower case. */
    inline bool readNote (const std::string& s, double& hz)
    {
        static const int semitone[] = { 9, 11, 0, 2, 4, 5, 7 };   // a b c d e f g
        if (s.empty() || s[0] < 'a' || s[0] > 'g') return false;
        int note = semitone[s[0] - 'a'];
        size_t i = 1;
        if (i < s.size() && (s[i] == '#' || s[i] == 'b')) note += s[i++] == '#' ? 1 : -1;
        const bool below = i < s.size() && s[i] == '-';
        if (below) ++i;
        if (i == s.size() || ! isDigit (s[i]) || (i + 1 < s.size() && isDigit (s[i + 1]))) return false;   // one digit
        const int octave = below ? -(s[i] - '0') : s[i] - '0';
        if (octave < -1) return false;
        // nothing may follow but cents: "+12c", "-30 cents"
        const auto rest = juce::String (s.substr (i + 1)).trim().toStdString();
        double cents = 0.0;
        if (! rest.empty())
        {
            size_t pos = 0;
            if (rest.size() < 2 || (rest[0] != '+' && rest[0] != '-') || ! (isDigit (rest[1]) || rest[1] == '.')
                || ! readNumber (rest, pos, cents))
                return false;
            const auto unit = juce::String (rest.substr (pos)).trim();
            if (unit != "c" && unit != "cent" && unit != "cents") return false;
        }
        hz = 440.0 * std::pow (2.0, (12.0 * (octave + 1) + note - 69.0 + 0.01 * cents) / 12.0);
        return true;
    }
}

/** Frequency from typed text: "1500", "1500 Hz", "1.5 kHz", "1,5 kHz", "1.5k" and "1k5" (k in the decimal point's
    place) are all 1500 Hz; a note name is its pitch ("A4" 440 Hz, "C#3", "Eb2"). */
inline float freqFromText (const juce::String& t)
{
    auto s = t.trim().toLowerCase().replace (juce::CharPointer_UTF8 ("\xe2\x88\x92"), "-").toStdString();   // U+2212 minus
    double hz = 0.0;
    if (! textdetail::readNote (s, hz))
    {
        bool kilo = false;
        for (size_t i = 1; i + 1 < s.size(); ++i)
            if (s[i] == 'k' && textdetail::isDigit (s[i - 1]) && textdetail::isDigit (s[i + 1])) { s[i] = '.'; kilo = true; break; }
        size_t pos = 0;
        if (textdetail::readNumber (s, pos, hz))
        {
            while (pos < s.size() && s[pos] == ' ') ++pos;
            kilo = kilo || (pos < s.size() && s[pos] == 'k');
        }
        if (kilo) hz *= 1000.0;
    }
    return (float) juce::jlimit (10.0, 30000.0, hz);
}
inline juce::String dbText (float db, int decimals = 1)
{
    return (db > 0.0f ? "+" : "") + juce::String (db, decimals) + " dB";
}
/** The first number in typed text ("+2,25 dB" is 2.25, "4:1" is 4), 0 when there is none. */
inline float firstNumber (const juce::String& t)
{
    size_t pos = 0;
    double v = 0.0;
    textdetail::readNumber (t.replace (juce::CharPointer_UTF8 ("\xe2\x88\x92"), "-").toStdString(), pos, v);
    return (float) v;
}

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
