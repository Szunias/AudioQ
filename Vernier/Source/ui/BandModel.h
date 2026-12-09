#pragma once

#include "../PluginProcessor.h"
#include <array>
#include <functional>
#include <vector>

/**
    The UI's view of the bands: reads and writes the band parameters (with host gestures and one undo step per
    edit), finds free slots, and computes the curves the display shows. Shared by the display, the band editor
    and the band table. Message thread only.
*/
class BandModel
{
public:
    using Shape = vernier::dsp::Shape;
    using Slope = vernier::dsp::Slope;
    using Placement = vernier::Placement;

    struct Band
    {
        bool used = false, on = true;
        Shape shape = Shape::bell;
        float freq = 1000.0f, gain = 0.0f, q = 1.0f;
        Slope slope = Slope::db12;
        Placement place = Placement::stereo;
        bool dynamic = false, external = false, below = false;
        float range = -6.0f, thresh = -24.0f, ratio = 4.0f, attack = 10.0f, release = 150.0f;

        bool operator== (const Band& o) const noexcept
        {
            using vernier::dsp::same;
            return used == o.used && on == o.on && shape == o.shape && same (freq, o.freq) && same (gain, o.gain) && same (q, o.q)
                && slope == o.slope && place == o.place && dynamic == o.dynamic && external == o.external && below == o.below
                && same (range, o.range) && same (thresh, o.thresh) && same (ratio, o.ratio) && same (attack, o.attack)
                && same (release, o.release);
        }
        bool operator!= (const Band& o) const noexcept { return ! (*this == o); }
        vernier::dsp::BandSpec spec() const noexcept { return { shape, (double) freq, (double) gain, (double) q, slope }; }
    };

    explicit BandModel (VernierAudioProcessor& p) : proc (p), apvts (p.getAPVTS()) {}

    VernierAudioProcessor& processor() noexcept { return proc; }

    Band get (int b) const
    {
        Band r;
        auto v = [&] (const char* id) { return apvts.getRawParameterValue (vparams::bandId (b, id))->load(); };
        r.used = v (vparams::ids::used) > 0.5f;
        r.on = v (vparams::ids::on) > 0.5f;
        r.shape = (Shape) juce::jlimit (0, (int) Shape::numShapes - 1, (int) std::lround (v (vparams::ids::shape)));
        r.freq = v (vparams::ids::freq);
        r.gain = v (vparams::ids::gain);
        r.q = v (vparams::ids::q);
        r.slope = (Slope) juce::jlimit (0, (int) Slope::numSlopes - 1, (int) std::lround (v (vparams::ids::slope)));
        r.place = (Placement) juce::jlimit (0, (int) Placement::numPlacements - 1, (int) std::lround (v (vparams::ids::place)));
        r.dynamic = v (vparams::ids::dyn) > 0.5f;
        r.external = v (vparams::ids::sc) > 0.5f;
        r.below = v (vparams::ids::below) > 0.5f;
        r.range = v (vparams::ids::range);
        r.thresh = v (vparams::ids::thresh);
        r.ratio = v (vparams::ids::ratio);
        r.attack = v (vparams::ids::attack);
        r.release = v (vparams::ids::release);
        return r;
    }

    juce::RangedAudioParameter* param (int b, const char* id) const { return apvts.getParameter (vparams::bandId (b, id)); }
    juce::RangedAudioParameter* global (const char* id) const { return apvts.getParameter (id); }

    /** Sets one band parameter (plain value) as a complete host gesture. Inside begin/endEdit it is part of
        that undo step; on its own it is its own step. */
    void set (int b, const char* id, float plain)
    {
        if (auto* p = param (b, id)) setParam (*p, plain);
    }
    static void setParam (juce::RangedAudioParameter& p, float plain)
    {
        const float v = p.convertTo0to1 (plain);
        if (std::abs (v - p.getValue()) < 1.0e-7f) return;
        p.beginChangeGesture();
        p.setValueNotifyingHost (v);
        p.endChangeGesture();
    }

    /** Sets one band parameter (plain value) inside a gesture the caller holds open for the whole edit (AUTO's
        threshold learn): one gesture for the edit, not one per write, so the host's Touch automation is written
        once. */
    void setInGesture (int b, const char* id, float plain)
    {
        auto* p = param (b, id);
        if (p == nullptr) return;
        const float v = juce::jlimit (0.0f, 1.0f, p->convertTo0to1 (plain));
        if (std::abs (v - p->getValue()) >= 1.0e-7f) p->setValueNotifyingHost (v);
    }

    /** A multi-parameter edit (a drag, a menu action) that undoes as one step. continueLast: the edit continues
        the last step instead, if that is still the same run's (ParamUndo::endCompound). */
    void beginEdit() { proc.getParamUndo().beginCompound(); }
    void endEdit (const juce::String& name, bool continueLast = false) { proc.getParamUndo().endCompound (name, continueLast); }

    int firstFreeSlot() const
    {
        for (int b = 0; b < vparams::kNumBands; ++b) if (! get (b).used) return b;
        return -1;
    }

    int numUsed() const
    {
        int n = 0;
        for (int b = 0; b < vparams::kNumBands; ++b) if (get (b).used) ++n;
        return n;
    }

    /** Creates a band in the first free slot; returns its index or -1 when all 24 are in use. */
    int addBand (Shape shape, float freq, float gain, float q = 1.0f, Slope slope = Slope::db12, Placement place = Placement::stereo)
    {
        const int b = firstFreeSlot();
        if (b < 0) return -1;
        resetBand (b);
        set (b, vparams::ids::shape, (float) shape);
        set (b, vparams::ids::freq, freq);
        set (b, vparams::ids::gain, vernier::dsp::usesGain (shape) ? gain : 0.0f);
        set (b, vparams::ids::q, q);
        set (b, vparams::ids::slope, (float) slope);
        set (b, vparams::ids::place, (float) place);
        set (b, vparams::ids::on, 1.0f);
        set (b, vparams::ids::used, 1.0f);
        return b;
    }

    /** All of a band's parameters back to their defaults (used = false). A solo on the band ends with it: the slot
        may be refilled within the same edit (sketch, EQ match, a new band), and a new band is not auditioned unasked. */
    void resetBand (int b)
    {
        if (proc.getSoloBand() == b) proc.setSoloBand (-1);
        static const char* const all[] = { vparams::ids::used, vparams::ids::on, vparams::ids::shape, vparams::ids::freq,
            vparams::ids::gain, vparams::ids::q, vparams::ids::slope, vparams::ids::place, vparams::ids::dyn,
            vparams::ids::range, vparams::ids::thresh, vparams::ids::ratio, vparams::ids::attack, vparams::ids::release,
            vparams::ids::sc, vparams::ids::below };
        for (const auto* id : all)
            if (auto* p = param (b, id))
                if (std::abs (p->getValue() - p->getDefaultValue()) > 1.0e-7f)
                {
                    p->beginChangeGesture();
                    p->setValueNotifyingHost (p->getDefaultValue());
                    p->endChangeGesture();
                }
    }

    // ------------------------------------------------------------------ curves
    /** The gain (dB) the engine gives a band: (gain + extraGainDb) times the gain scale, capped at +-30 dB (the
        filters' limit, which a gain scale above 100 % or a dynamic range can reach). 0 for a shape without gain. */
    static double effectiveGain (const Band& band, double gainScale, double extraGainDb = 0.0) noexcept
    {
        if (! vernier::dsp::usesGain (band.shape)) return 0.0;
        return juce::jlimit (-vernier::dsp::kMaxGainDb, vernier::dsp::kMaxGainDb, ((double) band.gain + extraGainDb) * gainScale);
    }

    /** dB response of one band at `freqs`, as the current processing mode realises it (zero latency: the
        digital filter actually running; natural: the analog response; linear: the zero-phase magnitude).
        extraGainDb is added to the band's gain (live dynamics). */
    static void bandCurve (const Band& band, double gainScale, double extraGainDb, vernier::ProcMode mode, double sr,
                           const double* freqs, int n, float* outDb)
    {
        auto spec = band.spec();
        if (vernier::dsp::usesGain (spec.shape)) spec.gainDb = effectiveGain (band, gainScale, extraGainDb);
        if (mode == vernier::ProcMode::zeroLatency)
        {
            vernier::dsp::SectionList s;
            vernier::dsp::designDigital (spec, sr, s);
            for (int i = 0; i < n; ++i)
                outDb[i] = freqs[i] >= 0.5 * sr ? outDb[std::max (0, i - 1)]
                                                : (float) vernier::dsp::gainToDb (std::abs (vernier::dsp::digitalResponse (s, freqs[i], sr)));
        }
        else
        {
            const bool linear = mode != vernier::ProcMode::natural;
            for (int i = 0; i < n; ++i)
            {
                const double m = linear ? vernier::dsp::linearPhaseMagnitude (spec, freqs[i]) : std::abs (vernier::dsp::analogResponse (spec, freqs[i]));
                outDb[i] = freqs[i] >= 0.5 * sr ? outDb[std::max (0, i - 1)] : (float) vernier::dsp::gainToDb (m);
            }
        }
        for (int i = 0; i < n; ++i) if (! std::isfinite (outDb[i])) outDb[i] = -120.0f;
    }

private:
    VernierAudioProcessor& proc;
    juce::AudioProcessorValueTreeState& apvts;
};

/** Selection, hover and solo, shared by the views; listeners repaint. */
struct EditorState : public juce::ChangeBroadcaster
{
    int selected = -1;                 // primary selection (band editor)
    std::vector<int> multi;            // every selected band (box selection), includes `selected`
    int hovered = -1;

    bool isSelected (int b) const { return std::find (multi.begin(), multi.end(), b) != multi.end(); }
    void select (int b)
    {
        selected = b;
        multi.clear();
        if (b >= 0) multi.push_back (b);
        sendChangeMessage();
    }
    void setMulti (std::vector<int> bands)
    {
        multi = std::move (bands);
        selected = multi.empty() ? -1 : multi.front();
        sendChangeMessage();
    }
};
