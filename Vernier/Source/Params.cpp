#include "Params.h"

namespace vparams
{
namespace
{
    using namespace juce;

    NormalisableRange<float> logRange (float lo, float hi)
    {
        // exact log mapping: equal travel per octave
        return { lo, hi,
                 [] (float start, float end, float v) { return start * std::pow (end / start, v); },
                 [] (float start, float end, float x) { return std::log (x / start) / std::log (end / start); },
                 [] (float start, float end, float x) { return jlimit (start, end, x); } };
    }

    // A float parameter whose default setValue() can reproduce: AudioParameterFloat keeps only values of the
    // form convertFrom0to1 (x), and a default outside that set (band 10's 372.707642 Hz) cannot be returned to
    // bit for bit once the parameter has moved, so a saved untouched band would not restore exactly. The
    // default is moved onto the set (by under a float ulp; the APVTS already played that value).
    std::unique_ptr<AudioParameterFloat> floatParam (const ParameterID& id, const String& name, NormalisableRange<float> range,
                                                     float def, const AudioParameterFloatAttributes& attributes = {})
    {
        for (int k = 0; k < 4; ++k)
        {
            const float d = range.convertFrom0to1 (range.convertTo0to1 (def));
            if (exactlyEqual (d, def)) break;
            def = d;
        }
        return std::make_unique<AudioParameterFloat> (id, name, range, def, attributes);
    }

    AudioParameterFloatAttributes msAttr()
    {
        return AudioParameterFloatAttributes().withLabel ("ms")
            .withStringFromValueFunction ([] (float v, int) { return v < 10.0f ? String (v, 1) + " ms" : String (roundToInt (v)) + " ms"; })
            .withValueFromStringFunction ([] (const String& t) { return firstNumber (t); });
    }
}

juce::AudioProcessorValueTreeState::ParameterLayout createLayout()
{
    using namespace juce;
    AudioProcessorValueTreeState::ParameterLayout layout;

    for (int b = 0; b < kNumBands; ++b)
    {
        const String n ("Band " + String (b + 1) + " ");
        auto group = std::make_unique<AudioProcessorParameterGroup> ("band" + String (b + 1), "Band " + String (b + 1), " | ");

        group->addChild (std::make_unique<AudioParameterBool> (ParameterID { bandId (b, ids::used), 1 }, n + "Used", false));
        group->addChild (std::make_unique<AudioParameterBool> (ParameterID { bandId (b, ids::on), 1 }, n + "Enabled", true));
        group->addChild (std::make_unique<AudioParameterChoice> (ParameterID { bandId (b, ids::shape), 1 }, n + "Shape", shapeNames(), 0));
        group->addChild (floatParam (ParameterID { bandId (b, ids::freq), 1 }, n + "Frequency",
            logRange (10.0f, 30000.0f), defaultFreq (b),
            AudioParameterFloatAttributes().withLabel ("Hz")
                .withStringFromValueFunction ([] (float v, int) { return freqText (v); })
                .withValueFromStringFunction (freqFromText)));
        group->addChild (floatParam (ParameterID { bandId (b, ids::gain), 1 }, n + "Gain",
            NormalisableRange<float> (-30.0f, 30.0f, 0.0f), 0.0f,
            AudioParameterFloatAttributes().withLabel ("dB")
                .withStringFromValueFunction ([] (float v, int) { return dbText (v, 2); })
                .withValueFromStringFunction ([] (const String& t) { return jlimit (-30.0f, 30.0f, firstNumber (t)); })));
        group->addChild (floatParam (ParameterID { bandId (b, ids::q), 1 }, n + "Q",
            logRange (0.025f, 40.0f), 1.0f,
            AudioParameterFloatAttributes()
                .withStringFromValueFunction ([] (float v, int) { return String (v, v < 1.0f ? 3 : 2); })
                .withValueFromStringFunction ([] (const String& t) { return jlimit (0.025f, 40.0f, firstNumber (t)); })));
        group->addChild (std::make_unique<AudioParameterChoice> (ParameterID { bandId (b, ids::slope), 1 }, n + "Slope", slopeNames(), 1));
        group->addChild (std::make_unique<AudioParameterChoice> (ParameterID { bandId (b, ids::place), 1 }, n + "Placement", placeNames(), 0));
        group->addChild (std::make_unique<AudioParameterBool> (ParameterID { bandId (b, ids::dyn), 1 }, n + "Dynamic", false));
        group->addChild (floatParam (ParameterID { bandId (b, ids::range), 1 }, n + "Dynamic Range",
            NormalisableRange<float> (-30.0f, 30.0f, 0.0f), -6.0f,
            AudioParameterFloatAttributes().withLabel ("dB")
                .withStringFromValueFunction ([] (float v, int) { return dbText (v); })
                .withValueFromStringFunction ([] (const String& t) { return jlimit (-30.0f, 30.0f, firstNumber (t)); })));
        group->addChild (floatParam (ParameterID { bandId (b, ids::thresh), 1 }, n + "Threshold",
            NormalisableRange<float> (-80.0f, 0.0f, 0.0f), -24.0f,
            AudioParameterFloatAttributes().withLabel ("dBFS")
                .withStringFromValueFunction ([] (float v, int) { return String (v, 1) + " dBFS"; })
                .withValueFromStringFunction ([] (const String& t) { return jlimit (-80.0f, 0.0f, firstNumber (t)); })));
        group->addChild (floatParam (ParameterID { bandId (b, ids::ratio), 1 }, n + "Ratio",
            logRange (1.0f, 20.0f), 4.0f,
            AudioParameterFloatAttributes()
                .withStringFromValueFunction ([] (float v, int) { return v >= 19.95f ? String ("inf : 1") : String (v, 1) + " : 1"; })
                .withValueFromStringFunction ([] (const String& t) { return t.containsIgnoreCase ("inf") ? 20.0f : jlimit (1.0f, 20.0f, firstNumber (t)); })));
        group->addChild (floatParam (ParameterID { bandId (b, ids::attack), 1 }, n + "Attack",
            logRange (0.1f, 300.0f), 10.0f, msAttr()));
        group->addChild (floatParam (ParameterID { bandId (b, ids::release), 1 }, n + "Release",
            logRange (5.0f, 3000.0f), 150.0f, msAttr()));
        group->addChild (std::make_unique<AudioParameterChoice> (ParameterID { bandId (b, ids::sc), 1 }, n + "Side-chain",
            StringArray { "Internal", "External" }, 0));
        group->addChild (std::make_unique<AudioParameterBool> (ParameterID { bandId (b, ids::below), 1 }, n + "Below Threshold", false));
        layout.add (std::move (group));
    }

    // the mode changes the latency (the host re-aligns the track): a session setting, not something to automate
    layout.add (std::make_unique<AudioParameterChoice> (ParameterID { ids::mode, 1 }, "Processing Mode", modeNames(), 0,
                                                        AudioParameterChoiceAttributes().withAutomatable (false)));
    layout.add (floatParam (ParameterID { ids::gainScale, 1 }, "Gain Scale",
        NormalisableRange<float> (-100.0f, 200.0f, 0.0f), 100.0f,
        AudioParameterFloatAttributes().withLabel ("%")
            .withStringFromValueFunction ([] (float v, int) { return String (roundToInt (v)) + " %"; })
            .withValueFromStringFunction ([] (const String& t) { return jlimit (-100.0f, 200.0f, firstNumber (t)); })));
    layout.add (floatParam (ParameterID { ids::outGain, 1 }, "Output Gain",
        NormalisableRange<float> (-36.0f, 36.0f, 0.0f), 0.0f,
        AudioParameterFloatAttributes().withLabel ("dB")
            .withStringFromValueFunction ([] (float v, int) { return dbText (v, 2); })
            .withValueFromStringFunction ([] (const String& t) { return jlimit (-36.0f, 36.0f, firstNumber (t)); })));
    layout.add (floatParam (ParameterID { ids::outPan, 1 }, "Output Pan",
        NormalisableRange<float> (-100.0f, 100.0f, 0.0f), 0.0f,
        AudioParameterFloatAttributes()
            .withStringFromValueFunction ([] (float v, int)
            {
                const int p = roundToInt (v);
                return p == 0 ? String ("Centre") : (p < 0 ? String (-p) + " L" : String (p) + " R");
            })
            .withValueFromStringFunction ([] (const String& t)
            {
                // "-50" and "50 L" are left, "50" and "50 R" right, "Centre" / "Center" the middle
                float v = firstNumber (t);
                const auto lower = t.toLowerCase();
                if (! lower.contains ("cent"))
                {
                    if (lower.containsChar ('l')) v = -std::abs (v);
                    else if (lower.containsChar ('r')) v = std::abs (v);
                }
                return jlimit (-100.0f, 100.0f, v);
            })));
    layout.add (std::make_unique<AudioParameterBool> (ParameterID { ids::autoGain, 1 }, "Auto Gain", false));
    layout.add (std::make_unique<AudioParameterBool> (ParameterID { ids::polarity, 1 }, "Invert Polarity", false));
    layout.add (std::make_unique<AudioParameterBool> (ParameterID { ids::delta, 1 }, "Delta", false));
    layout.add (std::make_unique<AudioParameterBool> (ParameterID { ids::bypass, 1 }, "Bypass", false));
    return layout;
}

void Pointers::attach (juce::AudioProcessorValueTreeState& s)
{
    static const char* const names[16] = { ids::used, ids::on, ids::shape, ids::freq, ids::gain, ids::q, ids::slope, ids::place,
                                           ids::dyn, ids::range, ids::thresh, ids::ratio, ids::attack, ids::release, ids::sc, ids::below };
    for (int b = 0; b < kNumBands; ++b)
        for (int k = 0; k < 16; ++k)
        {
            bands[(size_t) b].p[k] = s.getRawParameterValue (bandId (b, names[k]));
            jassert (bands[(size_t) b].p[k] != nullptr);
        }
    mode = s.getRawParameterValue (ids::mode);
    gainScale = s.getRawParameterValue (ids::gainScale);
    outGain = s.getRawParameterValue (ids::outGain);
    outPan = s.getRawParameterValue (ids::outPan);
    autoGain = s.getRawParameterValue (ids::autoGain);
    polarity = s.getRawParameterValue (ids::polarity);
    delta = s.getRawParameterValue (ids::delta);
    bypass = s.getRawParameterValue (ids::bypass);
}

vernier::ProcMode Pointers::mode_() const noexcept
{
    return (vernier::ProcMode) juce::jlimit (0, (int) vernier::ProcMode::numModes - 1, (int) std::lround (mode->load()));
}

void Pointers::snapshot (vernier::EngineParams& out) const noexcept
{
    using namespace vernier;
    auto clampInt = [] (float v, int hi) { return std::max (0, std::min (hi, (int) std::lround (std::isfinite (v) ? v : 0.0f))); };
    auto num = [] (float v, float dflt) { return std::isfinite (v) ? v : dflt; };
    for (int b = 0; b < kNumBands; ++b)
    {
        const auto& p = bands[(size_t) b].p;
        auto& o = out.bands[(size_t) b];
        o.used = p[BandPtrs::used]->load() > 0.5f;
        o.on = p[BandPtrs::on]->load() > 0.5f;
        o.spec.shape = (dsp::Shape) clampInt (p[BandPtrs::shape]->load(), (int) dsp::Shape::numShapes - 1);
        o.spec.freq = num (p[BandPtrs::freq]->load(), 1000.0f);
        o.spec.gainDb = num (p[BandPtrs::gain]->load(), 0.0f);
        o.spec.q = num (p[BandPtrs::q]->load(), 1.0f);
        o.spec.slope = (dsp::Slope) clampInt (p[BandPtrs::slope]->load(), (int) dsp::Slope::numSlopes - 1);
        o.place = (Placement) clampInt (p[BandPtrs::place]->load(), (int) Placement::numPlacements - 1);
        o.dynamic = p[BandPtrs::dyn]->load() > 0.5f;
        o.dyn.rangeDb = num (p[BandPtrs::range]->load(), -6.0f);
        o.dyn.thresholdDb = num (p[BandPtrs::thresh]->load(), -24.0f);
        const float r = num (p[BandPtrs::ratio]->load(), 4.0f);
        o.dyn.ratio = r >= 19.95f ? 1.0e6 : (double) r;
        o.dyn.attackMs = num (p[BandPtrs::attack]->load(), 10.0f);
        o.dyn.releaseMs = num (p[BandPtrs::release]->load(), 150.0f);
        o.externalSidechain = p[BandPtrs::sc]->load() > 0.5f;
        o.dyn.below = p[BandPtrs::below]->load() > 0.5f;
    }
    out.gainScale = num (gainScale->load(), 100.0f) / 100.0;
    out.outGainDb = num (outGain->load(), 0.0f);
    out.outPan = num (outPan->load(), 0.0f) / 100.0;
    out.autoGain = autoGain->load() > 0.5f;
    out.polarity = polarity->load() > 0.5f;
    out.delta = delta->load() > 0.5f;
    out.bypass = bypass->load() > 0.5f;
}
} // namespace vparams
