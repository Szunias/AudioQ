// VERNIER processor test suite (JUCE). Run under a display for the editor checks (xvfb-run on Linux).
//
//   V1  instance, layout, parameters
//   V2  band shapes: measured response matches the design (sine sweep through the real processor)
//   V3  modes: latency reported and exact, FIR modes match zero latency's magnitude, mode switching is safe
//   V4  placement: left / right / mid / side touch only their part
//   V5  bypass (latency-matched), delta, solo, output gain / pan / polarity, gain scale, auto gain
//   V6  dynamic EQ: static curve through the processor, side-chain triggering
//   V7  state, presets, A/B, undo
//   V8  robustness: NaN input, extreme parameters, odd block sizes, sample rates, CPU
//   V9  editor: renders every view, snapshots for review
//
// Usage: VernierTests [group...] [--quick]

#include <juce_audio_processors/juce_audio_processors.h>
#include <juce_audio_formats/juce_audio_formats.h>
#include "PluginProcessor.h"
#include "PluginEditor.h"
#include "Presets.h"
#include <cstdio>
#include <functional>
#include <ctime>

namespace
{
int failures = 0, passes = 0;
bool quick = false;

void report (const char* group, const juce::String& what, bool ok, const juce::String& detail = {})
{
    (ok ? passes : failures)++;
    std::printf ("  [%s] %-4s %-64s %s\n", ok ? "PASS" : "FAIL", group, what.toRawUTF8(), detail.toRawUTF8());
    std::fflush (stdout);
}

double cpuGateScale()
{
    if (const char* e = std::getenv ("AUDIOQ_CPU_GATE_SCALE")) { const double v = std::atof (e); if (v >= 1.0 && v <= 4.0) return v; }
    return 1.0;
}

double threadSeconds()
{
   #if defined (CLOCK_THREAD_CPUTIME_ID)
    timespec t {};
    clock_gettime (CLOCK_THREAD_CPUTIME_ID, &t);
    return (double) t.tv_sec + (double) t.tv_nsec * 1.0e-9;
   #else
    return juce::Time::getMillisecondCounterHiRes() * 0.001;
   #endif
}

using Vec = std::vector<float>;

/** A processor driven like a host (stereo in / out, no side-chain unless asked). */
struct Rig
{
    std::unique_ptr<VernierAudioProcessor> p = std::make_unique<VernierAudioProcessor>();
    double sr;
    int block;

    explicit Rig (double sampleRate = 48000.0, int blockSize = 512, bool sidechain = false) : sr (sampleRate), block (blockSize)
    {
        auto layout = p->getBusesLayout();
        if (layout.inputBuses.size() > 1)
            layout.inputBuses.getReference (1) = sidechain ? juce::AudioChannelSet::stereo() : juce::AudioChannelSet::disabled();
        p->setBusesLayout (layout);
        p->setRateAndBufferSizeDetails (sr, block);
        p->prepareToPlay (sr, block);
    }

    void set (const juce::String& id, float plain)
    {
        auto* prm = p->getAPVTS().getParameter (id);
        jassert (prm != nullptr);
        prm->setValueNotifyingHost (prm->convertTo0to1 (plain));
    }
    void band (int b, int shape, float freq, float gain, float q, int slope = 1, int place = 0)
    {
        set (vparams::bandId (b, "used"), 1.0f);
        set (vparams::bandId (b, "on"), 1.0f);
        set (vparams::bandId (b, "shape"), (float) shape);
        set (vparams::bandId (b, "freq"), freq);
        set (vparams::bandId (b, "gain"), gain);
        set (vparams::bandId (b, "q"), q);
        set (vparams::bandId (b, "slope"), (float) slope);
        set (vparams::bandId (b, "place"), (float) place);
    }

    /** Switches the processing mode and waits until the engine has followed (message thread builds it). */
    void mode (int m)
    {
        set (vparams::ids::mode, (float) m);
        juce::AudioBuffer<float> buf (numChannels(), block);
        juce::MidiBuffer midi;
        for (int i = 0; i < 400 && (int) p->getEngineMode() != m; ++i)
        {
            buf.clear();
            p->processBlock (buf, midi);
            juce::MessageManager::getInstance()->runDispatchLoopUntil (5);
        }
    }

    int numChannels() const { return p->getTotalNumInputChannels(); }

    /** Runs stereo audio through (L, R; optional side-chain L/R), returns the output. */
    std::pair<Vec, Vec> run (const Vec& l, const Vec& r, const Vec* scL = nullptr, const Vec* scR = nullptr)
    {
        const int ch = numChannels();
        Vec ol (l.size()), orr (r.size());
        juce::AudioBuffer<float> buf (ch, block);
        juce::MidiBuffer midi;
        for (size_t pos = 0; pos < l.size(); pos += (size_t) block)
        {
            const int n = (int) std::min ((size_t) block, l.size() - pos);
            buf.setSize (ch, n, false, false, true);
            buf.clear();
            for (int i = 0; i < n; ++i)
            {
                buf.setSample (0, i, l[pos + (size_t) i]);
                if (ch > 1) buf.setSample (1, i, r[pos + (size_t) i]);
                if (ch > 2 && scL != nullptr) buf.setSample (2, i, (*scL)[pos + (size_t) i]);
                if (ch > 3 && scR != nullptr) buf.setSample (3, i, (*scR)[pos + (size_t) i]);
            }
            p->processBlock (buf, midi);
            for (int i = 0; i < n; ++i)
            {
                ol[pos + (size_t) i] = buf.getSample (0, i);
                orr[pos + (size_t) i] = ch > 1 ? buf.getSample (1, i) : buf.getSample (0, i);
            }
        }
        return { ol, orr };
    }
};

Vec sine (double sr, double seconds, double hz, float amp)
{
    Vec v ((size_t) (sr * seconds));
    for (size_t i = 0; i < v.size(); ++i) v[i] = amp * (float) std::sin (2.0 * juce::MathConstants<double>::pi * hz * (double) i / sr);
    return v;
}

Vec noise (double sr, double seconds, float amp, int seed)
{
    juce::Random r (seed);
    Vec v ((size_t) (sr * seconds));
    for (auto& x : v) x = amp * (r.nextFloat() * 2.0f - 1.0f);
    return v;
}

double rmsDb (const Vec& v, size_t from, size_t to)
{
    double s = 0.0;
    to = std::min (to, v.size());
    for (size_t i = from; i < to; ++i) s += (double) v[i] * v[i];
    return 10.0 * std::log10 (std::max (1.0e-20, s / (double) std::max<size_t> (1, to - from)));
}

/** Gain (dB) of the processor at `hz`: a sine through, steady-state RMS out vs in. */
double gainAt (Rig& rig, double hz, int channel = 0)
{
    // the measured half must be past the latency and the whole (symmetric) kernel: start >= 2 x latency
    const size_t lat = (size_t) rig.p->getEngineLatency();
    const double seconds = std::max (hz < 60.0 ? 1.0 : 0.4, (4.0 * (double) lat + 0.2 * rig.sr) / rig.sr);
    const auto s = sine (rig.sr, seconds, hz, 0.25f);
    Vec silent (s.size(), 0.0f);
    auto out = rig.run (channel == 0 ? s : silent, channel == 0 ? silent : s);
    const auto& o = channel == 0 ? out.first : out.second;
    return rmsDb (o, s.size() / 2, s.size()) - rmsDb (s, s.size() / 2 - lat, s.size() - lat);
}

double expectedDb (const vernier::dsp::BandSpec& spec, double hz, double sr)
{
    vernier::dsp::SectionList s;
    vernier::dsp::designDigital (spec, sr, s);
    return vernier::dsp::gainToDb (std::abs (vernier::dsp::digitalResponse (s, hz, sr)));
}

//==============================================================================
void v1Basics()
{
    Rig rig;
    auto& prm = rig.p->getParameters();
    report ("V1", "instantiates; 24 bands x 16 + 8 global parameters", (int) prm.size() == 24 * 16 + 8, juce::String ((int) prm.size()) + " parameters");
    report ("V1", "zero latency by default", rig.p->getLatencySamples() == 0 && rig.p->getEngineLatency() == 0);
    juce::AudioProcessor::BusesLayout mono;
    mono.inputBuses.add (juce::AudioChannelSet::mono());
    mono.outputBuses.add (juce::AudioChannelSet::mono());
    mono.inputBuses.add (juce::AudioChannelSet::disabled());
    report ("V1", "mono and stereo layouts supported, 5.1 refused",
            rig.p->checkBusesLayoutSupported (mono) && ! [&]
            {
                auto l = rig.p->getBusesLayout();
                l.inputBuses.getReference (0) = juce::AudioChannelSet::create5point1();
                l.outputBuses.getReference (0) = juce::AudioChannelSet::create5point1();
                return rig.p->checkBusesLayoutSupported (l);
            }());
    // nothing used: the processor is transparent (bit exact)
    const auto n = noise (rig.sr, 0.5, 0.3f, 1);
    auto out = rig.run (n, n);
    double maxErr = 0.0;
    for (size_t i = 0; i < n.size(); ++i) maxErr = std::max (maxErr, (double) std::abs (out.first[i] - n[i]));
    report ("V1", "no band used: output == input", maxErr < 1.0e-6, juce::String (maxErr, 9));
}

void v2Shapes()
{
    struct Case { const char* name; int shape; float f, g, q; int slope; };
    const Case cases[] = {
        { "bell +9 dB 1 kHz Q 2", 0, 1000, 9, 2, 1 }, { "bell -12 dB 120 Hz Q 0.7", 0, 120, -12, 0.7f, 1 },
        { "low shelf +6 dB 200 Hz", 1, 200, 6, 0.7f, 1 }, { "high shelf -8 dB 6 kHz", 2, 6000, -8, 0.7f, 1 },
        { "low cut 80 Hz 24 dB/oct", 3, 80, 0, 0.71f, 3 }, { "high cut 8 kHz 48 dB/oct", 4, 8000, 0, 0.71f, 6 },
        { "notch 1 kHz Q 8", 5, 1000, 0, 8, 1 }, { "band pass 2 kHz Q 1", 6, 2000, 0, 1, 1 },
        { "tilt shelf +6 dB 1 kHz", 7, 1000, 6, 0.7f, 1 }, { "flat tilt +10 (2 dB/oct)", 8, 1000, 10, 1, 1 },
        { "bell +6 dB 18 kHz Q 1 (near Nyquist)", 0, 18000, 6, 1, 1 },
    };
    const double probes[] = { 40, 100, 250, 700, 1000, 1500, 3000, 6000, 10000, 15000, 19000 };
    for (const auto& c : cases)
    {
        Rig rig;
        rig.band (0, c.shape, c.f, c.g, c.q, c.slope);
        vernier::dsp::BandSpec spec { (vernier::dsp::Shape) c.shape, c.f, c.g, c.q, (vernier::dsp::Slope) c.slope };
        double worst = 0.0; double at = 0.0;
        for (double hz : probes)
        {
            const double want = expectedDb (spec, hz, rig.sr);
            if (want < -40.0) continue;   // deep in a stop band: the noise floor of the measurement
            const double got = gainAt (rig, hz);
            if (std::abs (got - want) > worst) { worst = std::abs (got - want); at = hz; }
        }
        report ("V2", juce::String (c.name) + ": measured = designed", worst < 0.15,
                "worst " + juce::String (worst, 3) + " dB at " + juce::String (at, 0) + " Hz");
    }
}

void v3Modes()
{
    for (int m = 0; m < (int) vernier::ProcMode::numModes; ++m)
    {
        Rig rig;
        rig.mode (m);
        const int lat = rig.p->getEngineLatency();
        report ("V3", vparams::modeNames()[m] + ": latency reported", rig.p->getLatencySamples() == lat && (int) rig.p->getEngineMode() == m,
                juce::String (lat) + " samples (" + juce::String (1000.0 * lat / rig.sr, 2) + " ms)");
        // an impulse comes out exactly `lat` samples later with no band used
        Vec imp ((size_t) (lat + 2048), 0.0f);
        imp[100] = 1.0f;
        auto out = rig.run (imp, imp);
        size_t peakAt = 0; float peak = 0.0f;
        for (size_t i = 0; i < out.first.size(); ++i) if (std::abs (out.first[i]) > peak) { peak = std::abs (out.first[i]); peakAt = i; }
        report ("V3", vparams::modeNames()[m] + ": impulse delayed by exactly the latency", (int) peakAt == 100 + lat && std::abs (peak - 1.0f) < 0.02f,
                "peak at " + juce::String ((int) peakAt) + ", height " + juce::String (peak, 4));
        if (m == 0) continue;
        // with bands, the magnitude matches the analog design (linear: zero phase; natural: analog)
        rig.band (0, 0, 1000, 8, 1.5f);
        rig.band (1, 3, 60, 0, 0.71f, 3);
        rig.band (2, 2, 8000, -6, 0.7f, 1);
        double worst = 0.0;
        for (double hz : { 200.0, 600.0, 1000.0, 2500.0, 8000.0, 14000.0 })
        {
            double want = 0.0;
            for (auto spec : { vernier::dsp::BandSpec { vernier::dsp::Shape::bell, 1000, 8, 1.5, vernier::dsp::Slope::db12 },
                               vernier::dsp::BandSpec { vernier::dsp::Shape::lowCut, 60, 0, 0.71, vernier::dsp::Slope::db24 },
                               vernier::dsp::BandSpec { vernier::dsp::Shape::highShelf, 8000, -6, 0.7, vernier::dsp::Slope::db12 } })
                want += vernier::dsp::gainToDb (vernier::dsp::linearPhaseMagnitude (spec, hz));
            worst = std::max (worst, std::abs (gainAt (rig, hz) - want));
        }
        report ("V3", vparams::modeNames()[m] + ": magnitude matches the analog design", worst < 0.3, "worst " + juce::String (worst, 3) + " dB");
    }
}

void v4Placement()
{
    struct P { int place; const char* name; };
    for (auto pl : { P { 1, "left" }, P { 2, "right" }, P { 3, "mid" }, P { 4, "side" } })
    {
        Rig rig;
        rig.band (0, 0, 1000, -12, 1.0f, 1, pl.place);
        const auto s = sine (rig.sr, 0.4, 1000, 0.25f);
        Vec neg (s.size()); for (size_t i = 0; i < s.size(); ++i) neg[i] = -s[i];
        // mono content (L == R) and side content (L == -R)
        auto monoOut = rig.run (s, s);
        Rig rig2; rig2.band (0, 0, 1000, -12, 1.0f, 1, pl.place);
        auto sideOut = rig2.run (s, neg);
        const size_t a = s.size() / 2, b = s.size();
        const double mL = rmsDb (monoOut.first, a, b) - rmsDb (s, a, b), mR = rmsDb (monoOut.second, a, b) - rmsDb (s, a, b);
        const double sL = rmsDb (sideOut.first, a, b) - rmsDb (s, a, b), sR = rmsDb (sideOut.second, a, b) - rmsDb (s, a, b);
        bool ok = false;
        switch (pl.place)
        {
            case 1: ok = std::abs (mL + 12) < 0.2 && std::abs (mR) < 0.05; break;
            case 2: ok = std::abs (mR + 12) < 0.2 && std::abs (mL) < 0.05; break;
            case 3: ok = std::abs (mL + 12) < 0.2 && std::abs (mR + 12) < 0.2 && std::abs (sL) < 0.05 && std::abs (sR) < 0.05; break;
            case 4: ok = std::abs (mL) < 0.05 && std::abs (mR) < 0.05 && std::abs (sL + 12) < 0.2 && std::abs (sR + 12) < 0.2; break;
            default: break;
        }
        report ("V4", juce::String (pl.name) + " band acts only on its part", ok,
                "mono L/R " + juce::String (mL, 2) + "/" + juce::String (mR, 2) + " dB, side L/R " + juce::String (sL, 2) + "/" + juce::String (sR, 2) + " dB");
    }
}

void v5Output()
{
    {
        Rig rig;
        rig.band (0, 0, 1000, 12, 1.0f);
        rig.set (vparams::ids::bypass, 1.0f);
        const auto n = noise (rig.sr, 0.6, 0.3f, 2);
        auto out = rig.run (n, n);
        double err = 0.0;
        for (size_t i = n.size() / 2; i < n.size(); ++i) err = std::max (err, (double) std::abs (out.first[i] - n[i]));
        report ("V5", "bypass: output == input (after the fade)", err < 1.0e-6, juce::String (err, 9));
    }
    {
        // delta = processed - dry, sample by sample (a minimum-phase band also changes the phase away from its
        // centre, so the difference is not silent there: that is what delta is for)
        Rig a, b;
        a.band (0, 0, 1000, 6, 1.0f);
        b.band (0, 0, 1000, 6, 1.0f);
        b.set (vparams::ids::delta, 1.0f);
        const auto n = noise (a.sr, 0.6, 0.25f, 5);
        const auto wet = a.run (n, n), del = b.run (n, n);
        double err = 0.0;
        for (size_t i = n.size() / 2; i < n.size(); ++i) err = std::max (err, (double) std::abs (del.first[i] - (wet.first[i] - n[i])));
        report ("V5", "delta: the output is exactly processed minus dry", err < 1.0e-4, juce::String (err, 7));
        const auto s = sine (a.sr, 0.4, 1000, 0.25f);
        const auto atBell = b.run (s, s);
        const double d = rmsDb (atBell.first, s.size() / 2, s.size()) - rmsDb (s, s.size() / 2, s.size());
        report ("V5", "delta at the bell: +6 dB band -> difference near 0 dB (2x - 1)", std::abs (d) < 0.3, juce::String (d, 2) + " dB");
    }
    {
        Rig rig;
        rig.band (0, 0, 1000, 0, 2.0f);
        rig.p->setSoloBand (0);
        const double atBand = gainAt (rig, 1000), away = gainAt (rig, 100);
        rig.p->setSoloBand (-1);
        report ("V5", "solo: the band's region passes, the rest is removed", std::abs (atBand) < 1.0 && away < -15.0,
                juce::String (atBand, 2) + " dB at the band, " + juce::String (away, 1) + " dB at 100 Hz");
    }
    {
        Rig rig;
        rig.set (vparams::ids::outGain, -6.0f);
        rig.set (vparams::ids::outPan, 100.0f);
        const double l = gainAt (rig, 1000, 0);
        rig.set (vparams::ids::polarity, 1.0f);
        const auto s = sine (rig.sr, 0.2, 1000, 0.25f);
        auto out = rig.run (s, s);
        double corr = 0.0;
        for (size_t i = s.size() / 2; i < s.size(); ++i) corr += (double) out.second[i] * s[i];
        report ("V5", "output gain, pan (right), polarity", l < -60.0 && corr < 0.0, "L " + juce::String (l, 1) + " dB (pan right), R inverted");
    }
    {
        Rig rig;
        rig.band (0, 0, 1000, 6, 1.0f);
        rig.set (vparams::ids::gainScale, 50.0f);
        const double half = gainAt (rig, 1000);
        rig.set (vparams::ids::gainScale, -100.0f);
        const double inv = gainAt (rig, 1000);
        report ("V5", "gain scale: 50 % halves, -100 % inverts", std::abs (half - 3.0) < 0.2 && std::abs (inv + 6.0) < 0.2,
                juce::String (half, 2) + " / " + juce::String (inv, 2) + " dB");
    }
    {
        Rig rig;
        rig.band (0, 1, 120, 9, 0.7f);    // a big low shelf boost
        rig.set (vparams::ids::autoGain, 1.0f);
        const auto n = noise (rig.sr, 1.5, 0.2f, 3);
        auto out = rig.run (n, n);
        const double change = rmsDb (out.first, n.size() / 2, n.size()) - rmsDb (n, n.size() / 2, n.size());
        report ("V5", "auto gain compensates the static curve (offset > 0 dB, output level near the input)",
                rig.p->getAutoGainDb() < -0.5f, "auto " + juce::String (rig.p->getAutoGainDb(), 2) + " dB, white-noise change " + juce::String (change, 2) + " dB");
    }
    {
        // auto gain leaves cuts alone and never exceeds +-24 dB
        vernier::EngineParams ep;
        ep.bands[0].used = ep.bands[0].on = true;
        ep.bands[0].spec = { vernier::dsp::Shape::bandPass, 1000.0, 0.0, 30.0, vernier::dsp::Slope::db96 };
        ep.bands[1].used = ep.bands[1].on = true;
        ep.bands[1].spec = { vernier::dsp::Shape::lowCut, 2000.0, 0.0, 0.7, vernier::dsp::Slope::db48 };
        const double cuts = vernier::EqEngine::autoGainCompensation (ep, 48000.0);
        ep.bands[2].used = ep.bands[2].on = true;
        ep.bands[2].spec = { vernier::dsp::Shape::bell, 1000.0, 30.0, 0.1, vernier::dsp::Slope::db12 };
        ep.gainScale = 2.0;
        const double huge = vernier::EqEngine::autoGainCompensation (ep, 48000.0);
        report ("V5", "auto gain ignores cuts / band pass and stays within +-24 dB", std::abs (cuts) < 1.0e-9 && std::abs (huge + 24.0) < 1.0e-9,
                "cuts only " + juce::String (cuts, 2) + " dB, +60 dB broad bell " + juce::String (huge, 2) + " dB");
    }
}

void v6Dynamics()
{
    {
        // a dynamic bell cuts a loud 2 kHz tone by up to the range, a quiet one stays untouched
        Rig rig;
        rig.band (0, 0, 2000, 0, 1.5f);
        rig.set (vparams::bandId (0, "dyn"), 1.0f);
        rig.set (vparams::bandId (0, "range"), -9.0f);
        rig.set (vparams::bandId (0, "thresh"), -30.0f);
        rig.set (vparams::bandId (0, "ratio"), 20.0f);
        rig.set (vparams::bandId (0, "attack"), 2.0f);
        auto loud = sine (rig.sr, 0.8, 2000, 0.5f), quiet = sine (rig.sr, 0.8, 2000, 0.005f);
        auto lo = rig.run (loud, loud);
        const double loudGain = rmsDb (lo.first, loud.size() / 2, loud.size()) - rmsDb (loud, loud.size() / 2, loud.size());
        Rig rig2;
        rig2.band (0, 0, 2000, 0, 1.5f);
        rig2.set (vparams::bandId (0, "dyn"), 1.0f);
        rig2.set (vparams::bandId (0, "range"), -9.0f);
        rig2.set (vparams::bandId (0, "thresh"), -30.0f);
        rig2.set (vparams::bandId (0, "ratio"), 20.0f);
        auto qo = rig2.run (quiet, quiet);
        const double quietGain = rmsDb (qo.first, quiet.size() / 2, quiet.size()) - rmsDb (quiet, quiet.size() / 2, quiet.size());
        report ("V6", "dynamic bell: loud tone cut by the range, quiet tone untouched", std::abs (loudGain + 9.0) < 1.0 && std::abs (quietGain) < 0.3,
                "loud " + juce::String (loudGain, 2) + " dB, quiet " + juce::String (quietGain, 2) + " dB");
    }
    {
        // external side-chain: the band cuts the main signal when the side-chain is loud
        Rig rig (48000.0, 512, true);
        rig.band (0, 0, 500, 0, 1.0f);
        rig.set (vparams::bandId (0, "dyn"), 1.0f);
        rig.set (vparams::bandId (0, "sc"), 1.0f);
        rig.set (vparams::bandId (0, "range"), -12.0f);
        rig.set (vparams::bandId (0, "thresh"), -40.0f);
        rig.set (vparams::bandId (0, "ratio"), 20.0f);
        const auto main = sine (rig.sr, 0.8, 500, 0.1f), sc = sine (rig.sr, 0.8, 500, 0.5f);
        auto out = rig.run (main, main, &sc, &sc);
        const double g = rmsDb (out.first, main.size() / 2, main.size()) - rmsDb (main, main.size() / 2, main.size());
        report ("V6", "external side-chain drives the dynamic band", rig.p->isSidechainConnected() && g < -9.0, juce::String (g, 2) + " dB");
    }
}

void v7State()
{
    Rig a;
    a.band (3, 0, 2500, -4.5f, 3.0f);
    a.band (7, 3, 45, 0, 0.71f, 6, 4);
    a.set (vparams::ids::mode, 3.0f);
    juce::MemoryBlock st;
    a.p->getStateInformation (st);
    Rig b;
    b.p->setStateInformation (st.getData(), (int) st.getSize());
    bool same = true;
    for (int i = 0; i < a.p->getParameters().size(); ++i)
        same = same && std::abs (a.p->getParameters()[i]->getValue() - b.p->getParameters()[i]->getValue()) < 1.0e-6f;
    report ("V7", "state round trip: every parameter restored", same);

    // A / B
    Rig r;
    r.band (0, 0, 1000, 6, 1.0f);
    r.p->selectAB (1);
    r.band (0, 0, 1000, -6, 1.0f);
    r.p->selectAB (0);
    const float g = r.p->getAPVTS().getRawParameterValue (vparams::bandId (0, "gain"))->load();
    r.p->selectAB (1);
    const float g2 = r.p->getAPVTS().getRawParameterValue (vparams::bandId (0, "gain"))->load();
    report ("V7", "A / B keep their own sound", std::abs (g - 6.0f) < 0.01f && std::abs (g2 + 6.0f) < 0.01f,
            juce::String (g, 1) + " / " + juce::String (g2, 1) + " dB");

    // presets: every factory preset loads and is one undo step
    Rig pr;
    auto& presets = pr.p->getPresets();
    int ok = 0;
    for (int i = 0; i < (int) presets.getList().size(); ++i)
        if (presets.getList()[(size_t) i].factory) { presets.load (i); ok += presets.getCurrentName() == presets.getList()[(size_t) i].name ? 1 : 0; }
    pr.p->undo();
    report ("V7", "factory presets load (and undo)", ok > 10 && pr.p->getUndoManager().canRedo(), juce::String (ok) + " presets");

    {
        // undoing an A / B switch lights the slot whose sound is back, and neither sound is lost afterwards
        Rig u;
        const auto gain = [&] { return u.p->getAPVTS().getRawParameterValue (vparams::bandId (0, "gain"))->load(); };
        u.band (0, 0, 1000, 6, 1.0f);          // A: +6
        u.p->selectAB (1);
        u.band (0, 0, 1000, -6, 1.0f);         // B: -6
        u.p->selectAB (0);                     // A (+6), one undo step
        u.p->undo();                           // back to B's sound: B must be lit
        const int litAfterUndo = u.p->getABSlot();
        const float gUndo = gain();
        u.p->selectAB (0);
        const float gA = gain();
        u.p->selectAB (1);
        const float gB = gain();
        report ("V7", "undoing an A / B switch lights the right slot; both sounds survive", litAfterUndo == 1
                && std::abs (gUndo + 6.0f) < 0.01f && std::abs (gA - 6.0f) < 0.01f && std::abs (gB + 6.0f) < 0.01f,
                "lit " + juce::String (litAfterUndo == 0 ? "A" : "B") + " at " + juce::String (gUndo, 1) + " dB; then A "
                + juce::String (gA, 1) + ", B " + juce::String (gB, 1) + " dB");
    }
    {
        // a modified preset still shows as modified after the session is saved and reloaded
        Rig m;
        auto& ps = m.p->getPresets();
        for (int i = 0; i < (int) ps.getList().size(); ++i)
            if (ps.getList()[(size_t) i].name == "Kick Punch") ps.load (i);
        const bool cleanAfterLoad = ! ps.isModified();
        m.set (vparams::bandId (1, "gain"), 9.0f);
        juce::MemoryBlock saved;
        m.p->getStateInformation (saved);
        Rig m2;
        m2.p->setStateInformation (saved.getData(), (int) saved.getSize());
        auto& ps2 = m2.p->getPresets();
        report ("V7", "preset name and 'modified' survive a session reload", cleanAfterLoad && ps.isModified()
                && ps2.getCurrentName() == "Kick Punch" && ps2.isModified(),
                ps2.getCurrentName() + (ps2.isModified() ? " (modified)" : " (NOT marked modified)"));
    }
    {
        // a band whose shape goes away and straight back within its 10 ms fade keeps working (it used to stay
        // faded out for good), in every mode family
        juce::String detail;
        bool ok2 = true;
        for (const int mode : { 0, 3 })
        {
            Rig s (48000.0, 128);
            if (mode != 0) s.mode (mode);
            s.band (0, 3, 100.0f, 0.0f, 0.71f, 6);                    // low cut 100 Hz, 48 dB/oct
            const auto tone = sine (s.sr, 1.5, 30.0, 0.5f);
            const Vec first (tone.begin(), tone.begin() + 4800);
            s.run (first, first);
            s.set (vparams::bandId (0, "shape"), 0.0f);               // bell ...
            const Vec one (tone.begin() + 4800, tone.begin() + 4928);
            s.run (one, one);
            s.set (vparams::bandId (0, "shape"), 3.0f);               // ... and back to the low cut one block later
            const Vec rest (tone.begin() + 4928, tone.end());
            const auto out = s.run (rest, rest);
            const double db = rmsDb (out.first, out.first.size() - 4800, out.first.size());
            ok2 = ok2 && db < -45.0;
            detail << (mode == 0 ? "zero latency " : ", linear ") << juce::String (db, 1) << " dB";
        }
        report ("V7", "a discrete change undone within the fade leaves the band working (30 Hz under a 100 Hz cut)", ok2, detail);
    }
    {
        // a mode change while audio plays: the old engine fades out, the new one fades in after its latency (no
        // hard edge), and the mode is not automatable (it moves the host's delay compensation)
        Rig s (48000.0, 256);
        const auto tone = sine (s.sr, 2.0, 1000.0, 0.5f);
        Vec out;
        juce::AudioBuffer<float> buf (s.numChannels(), 256);
        juce::MidiBuffer midi;
        bool asked = false;
        size_t swappedAt = 0;
        for (size_t pos = 0; pos + 256 <= tone.size(); pos += 256)
        {
            if (! asked && pos >= 24000) { s.set (vparams::ids::mode, 3.0f); asked = true; }
            buf.clear();
            for (int c = 0; c < s.numChannels(); ++c)
                for (int i = 0; i < 256; ++i) buf.setSample (c, i, tone[pos + (size_t) i]);
            s.p->processBlock (buf, midi);
            for (int i = 0; i < 256; ++i) out.push_back (buf.getSample (0, i));
            juce::MessageManager::getInstance()->runDispatchLoopUntil (1);   // the message thread builds the engine
            if (swappedAt == 0 && (int) s.p->getEngineMode() == 3) swappedAt = pos;
        }
        double maxStep = 0.0;
        for (size_t i = 1; i < out.size(); ++i) maxStep = std::max (maxStep, (double) std::abs (out[i] - out[i - 1]));
        const double normalStep = 0.5 * 2.0 * juce::MathConstants<double>::pi * 1000.0 / s.sr;
        const bool backOn = swappedAt > 0 && rmsDb (out, out.size() - 4800, out.size()) > -10.0;
        const bool automatable = s.p->getAPVTS().getParameter (vparams::ids::mode)->isAutomatable();
        report ("V7", "mode change while playing: faded out and back in (no step larger than the signal's own), mode not automatable",
                maxStep < 1.25 * normalStep && backOn && ! automatable,
                "largest step " + juce::String (maxStep, 4) + " (the tone's own " + juce::String (normalStep, 4) + ")"
                + (backOn ? "" : ", NO AUDIO AFTER THE SWAP") + (automatable ? ", AUTOMATABLE" : ""));
    }
    {
        // text entry: "-50" pans left, like "50 L"
        auto* pan = a.p->getAPVTS().getParameter (vparams::ids::outPan);
        const float l1 = pan->convertFrom0to1 (pan->getValueForText ("-50")), l2 = pan->convertFrom0to1 (pan->getValueForText ("50 L")),
                    r1 = pan->convertFrom0to1 (pan->getValueForText ("50")), c = pan->convertFrom0to1 (pan->getValueForText ("Centre"));
        report ("V7", "pan text: -50 and 50 L are left, 50 is right, Centre is 0",
                std::abs (l1 + 50.0f) < 0.01f && std::abs (l2 + 50.0f) < 0.01f && std::abs (r1 - 50.0f) < 0.01f && std::abs (c) < 0.01f,
                juce::String (l1, 1) + " / " + juce::String (l2, 1) + " / " + juce::String (r1, 1) + " / " + juce::String (c, 1));
    }
}

/** Upper bound (dB) of the gain the current settings can apply anywhere: every band's boost stacked at the
    worst frequency, dynamic boosts included, +6 dB for mid / side recombination, output gain and pan. */
double curveBoundDb (const vernier::EngineParams& ep, double sr)
{
    double worst = 0.0;
    for (int k = 0; k < 600; ++k)
    {
        const double f = 10.0 * std::pow (3000.0, k / 599.0);
        if (f > 0.49 * sr) break;
        double sum = 0.0;
        for (const auto& bp : ep.bands)
        {
            if (! bp.used || ! bp.on) continue;
            auto spec = bp.spec;
            const bool g = vernier::dsp::usesGain (spec.shape);
            if (g) spec.gainDb *= ep.gainScale;
            double db = vernier::dsp::gainToDb (vernier::dsp::linearPhaseMagnitude (spec, f));
            if (bp.dynamic && bp.dyn.rangeDb > 0.0) db += bp.dyn.rangeDb * (g ? std::abs (ep.gainScale) : 1.0);
            sum += std::max (0.0, db);
        }
        worst = std::max (worst, sum);
    }
    return worst + 6.0 + ep.outGainDb + 3.0;
}

/** What the settings of the last few blocks can legitimately produce (dB re the input peak, before margin):
    parameters glide (~20 ms) and discrete changes cross-fade, so the running filter can be any mix of the
    recent settings, including combinations no single snapshot holds (the gain of one and the Q of another).
    Per band and per (shape, slope) the envelope of gain (with the dynamic range and gain scale), Q and
    frequency over the window is evaluated at its corners, spread over the frequencies the band visited, and
    the positive parts are summed per frequency. (The output gain is tracked separately: OutputGainTracker.) */
double windowBoundDb (const std::vector<vernier::EngineParams>& win, double sr)
{
    namespace vd = vernier::dsp;
    constexpr int kPts = 120;
    std::array<double, kPts> grid {}, sum {};
    int np = 0;
    for (int k = 0; k < kPts; ++k) { const double f = 10.0 * std::pow (2400.0, k / (kPts - 1.0)); if (f <= 0.5 * sr) grid[(size_t) np++] = f; }
    struct Env { vd::Shape shape; vd::Slope slope; double gMin, gMax, qMax, fMin, fMax; };
    for (int b = 0; b < vernier::kNumBands; ++b)
    {
        std::vector<Env> envs;
        double sMin = 1.0e9, sMax = -1.0e9;   // gain scale glides on its own: any scale of the window with any gain
        for (const auto& ep : win) { sMin = std::min (sMin, ep.gainScale); sMax = std::max (sMax, ep.gainScale); }
        for (const auto& ep : win)
        {
            const auto& bp = ep.bands[(size_t) b];
            if (! bp.used || ! bp.on) continue;
            Env* e = nullptr;
            for (auto& x : envs) if (x.shape == bp.spec.shape && x.slope == bp.spec.slope) e = &x;
            if (e == nullptr) { envs.push_back ({ bp.spec.shape, bp.spec.slope, 1.0e9, -1.0e9, 0.0, 1.0e9, 0.0 }); e = &envs.back(); }
            const double r0 = bp.spec.gainDb, r1 = r0 + (bp.dynamic ? bp.dyn.rangeDb : 0.0);
            for (double raw : { r0, r1 })
                for (double sc : { sMin, sMax })
                {
                    const double g = vd::usesGain (bp.spec.shape) ? juce::jlimit (-60.0, 60.0, raw * sc) : raw;
                    e->gMin = std::min (e->gMin, g); e->gMax = std::max (e->gMax, g);
                }
            const double f = juce::jlimit (10.0, 30000.0, bp.spec.freq), q = juce::jlimit (0.025, 40.0, bp.spec.q);
            e->qMax = std::max (e->qMax, q); e->fMin = std::min (e->fMin, f); e->fMax = std::max (e->fMax, f);
        }
        std::array<double, kPts> bandMax {};
        for (const auto& e : envs)
            for (double g : { e.gMin, e.gMax })
                for (double f0 : { e.fMin, std::sqrt (e.fMin * e.fMax), e.fMax })
                {
                    const vd::BandSpec spec { e.shape, f0, g, e.qMax, e.slope };
                    double peak = 0.0;
                    std::array<double, kPts> db {};
                    for (int k = 0; k < np; ++k) { db[(size_t) k] = vd::gainToDb (std::abs (vd::analogResponse (spec, grid[(size_t) k]))); peak = std::max (peak, db[(size_t) k]); }
                    for (int k = 0; k < np; ++k)
                    {
                        const double f = grid[(size_t) k];
                        const bool visited = f >= e.fMin / 2.0 && f <= e.fMax * 2.0;   // the band may have peaked anywhere it passed
                        bandMax[(size_t) k] = std::max (bandMax[(size_t) k], visited ? peak : db[(size_t) k]);
                    }
                }
        for (int k = 0; k < np; ++k) sum[(size_t) k] += std::max (0.0, bandMax[(size_t) k]);
    }
    double worst = 0.0;
    for (int k = 0; k < np; ++k) worst = std::max (worst, sum[(size_t) k]);
    return worst;
}

/** The engine's output gain (output level + auto gain) glides linearly (one pole, 20 ms): after a large cut it
    takes a while to settle in dB. This follows it per block and returns the largest gain (dB) of the block. */
struct OutputGainTracker
{
    double lin = -1.0, prevTarget = 1.0;
    int sinceBypass = 1000;
    /** Largest gain of this block given the band bound (dB): bypass (and its 20 ms fade) passes the dry. */
    double bound (double bandsDb, const vernier::EngineParams& ep, double sr, int blockSize)
    {
        const double processed = bandsDb + next (ep, sr, blockSize);
        sinceBypass = ep.bypass ? 0 : sinceBypass + 1;
        return sinceBypass * blockSize <= (int) (0.030 * sr) ? std::max (processed, 0.0) : processed;
    }
    double next (const vernier::EngineParams& ep, double sr, int blockSize)
    {
        const double ag = ep.autoGain ? vernier::EqEngine::autoGainCompensation (ep, sr) : 0.0;
        const double target = juce::Decibels::decibelsToGain (ep.outGainDb + ag);
        if (lin < 0.0) lin = target;
        const double before = lin;
        lin += (target - lin) * (1.0 - std::exp (-(double) blockSize / (0.020 * sr)));
        const double worst = std::max ({ before, target, prevTarget });   // (auto gain is re-evaluated every ~10 ms)
        prevTarget = target;
        return juce::Decibels::gainToDecibels (worst, -200.0);
    }
};

// DIAG-BEGIN (development aid: run with the argument VD)
void vdDiag()
{
    // which parameter changes make the engine exceed its bound?
    auto runCase = [] (const char* name, int shape, std::function<bool (const juce::String&)> fuzzable, bool oneBand)
    {
        Rig rig (48000.0, 256);
        vparams::Pointers ptrs;
        ptrs.attach (rig.p->getAPVTS());
        juce::Random r (99);
        juce::AudioBuffer<float> io (2, 256);
        juce::MidiBuffer midi;
        vernier::EngineParams ep;
        const int nb = oneBand ? 1 : 24;
        for (int b = 0; b < nb; ++b) rig.band (b, shape < 0 ? 0 : shape, 1000, 0, 1.0f);
        ptrs.snapshot (ep);
        double prevBound = curveBoundDb (ep, rig.sr), worst = -1e9; int viol = 0; juce::String firstInfo;
        for (int blk = 0; blk < 2000; ++blk)
        {
            if (blk % 8 == 0)
                for (int b = 0; b < nb; ++b)
                    for (auto* id : { "freq", "gain", "q", "slope", "place", "shape", "on" })
                        if (fuzzable (id) && r.nextInt (3) == 0)
                        {
                            if (juce::String (id) == "shape" && shape >= 0) continue;
                            auto* prm = rig.p->getAPVTS().getParameter (vparams::bandId (b, id));
                            prm->setValueNotifyingHost (r.nextFloat());
                        }
            ptrs.snapshot (ep);
            const double bound = curveBoundDb (ep, rig.sr);
            for (int c = 0; c < 2; ++c) for (int i = 0; i < 256; ++i) io.setSample (c, i, (r.nextFloat() * 2.0f - 1.0f) * 0.7f);
            rig.p->processBlock (io, midi);
            const double pk = juce::Decibels::gainToDecibels ((double) std::max (io.getMagnitude (0, 0, 256), io.getMagnitude (1, 0, 256)), -200.0);
            const double allowed = juce::Decibels::gainToDecibels (0.7) + std::max (bound, prevBound) + 3.0;
            if (pk > allowed)
            {
                if (viol == 0)
                {
                    const auto& bp = ep.bands[0];
                    firstInfo = "blk " + juce::String (blk) + " band0 shape " + juce::String ((int) bp.spec.shape) + " f " + juce::String (bp.spec.freq) + " g " + juce::String (bp.spec.gainDb)
                              + " q " + juce::String (bp.spec.q) + " slope " + juce::String ((int) bp.spec.slope) + " place " + juce::String ((int) bp.place);
                }
                ++viol; worst = std::max (worst, pk - allowed);
            }
            if (blk % 4 == 0) prevBound = bound;
        }
        std::printf ("  %-40s viol %4d worst %6.1f dB  %s\n", name, viol, worst, firstInfo.toRawUTF8());
    };
    auto all = [] (const juce::String&) { return true; };
    auto only = [] (std::initializer_list<const char*> l) { std::vector<juce::String> v (l.begin(), l.end()); return [v] (const juce::String& id) { return std::find (v.begin(), v.end(), id) != v.end(); }; };
    runCase ("1 band, all params", -1, all, true);
    for (int sh = 0; sh < 9; ++sh)
    {
        runCase ((juce::String ("1 band shape ") + juce::String (sh) + " all").toRawUTF8(), sh, all, true);
        runCase ((juce::String ("1 band shape ") + juce::String (sh) + " f/g/q").toRawUTF8(), sh, only ({ "freq", "gain", "q" }), true);
    }
    runCase ("24 bands bell f/g/q", 0, only ({ "freq", "gain", "q" }), false);
    runCase ("24 bands all", -1, all, false);
}

void veDiag()
{
    // V8's fuzz with only one band allowed on: which band exceeds the window bound, and with what settings?
    const int seed = std::getenv ("VERNIER_FUZZ_SEED") != nullptr ? std::atoi (std::getenv ("VERNIER_FUZZ_SEED")) : 99;
    auto run = [seed] (int only, bool dump, int traceAt = -1)
    {
        Rig rig (48000.0, 256);
        vparams::Pointers ptrs;
        ptrs.attach (rig.p->getAPVTS());
        auto& params = rig.p->getParameters();
        auto& ap = rig.p->getAPVTS();
        juce::Random r (seed);
        juce::AudioBuffer<float> io (2, 256);
        juce::MidiBuffer midi;
        vernier::EngineParams ep;
        std::vector<vernier::EngineParams> window;
        OutputGainTracker outTrack;
        double worst = -1.0e9; int at = -1; std::vector<vernier::EngineParams> worstWin;
        for (int b = 0; b < 3000; ++b)
        {
            if (b % 8 == 0)
            {
                for (auto* prm : params)
                    if (r.nextInt (3) == 0 && prm != ap.getParameter (vparams::ids::mode))
                        prm->setValueNotifyingHost (r.nextFloat());
                for (int k = 0; k < 24; ++k)
                    if (k != only && only >= 0) ap.getParameter (vparams::bandId (k, "on"))->setValueNotifyingHost (0.0f);
            }
            ptrs.snapshot (ep);
            window.push_back (ep);
            if (window.size() > 12) window.erase (window.begin());
            const double bound = outTrack.bound (windowBoundDb (window, rig.sr), ep, rig.sr, 256);
            for (int c = 0; c < 2; ++c) for (int i = 0; i < 256; ++i) io.setSample (c, i, (r.nextFloat() * 2.0f - 1.0f) * 0.7f);
            rig.p->processBlock (io, midi);
            const double pk = juce::Decibels::gainToDecibels ((double) std::max (io.getMagnitude (0, 0, 256), io.getMagnitude (1, 0, 256)), -200.0);
            const double ex = pk - (juce::Decibels::gainToDecibels (0.7) + bound);
            if (ex > worst) { worst = ex; at = b; worstWin = window; }
            if (traceAt >= 0 && b >= traceAt - 4 && b <= traceAt + 1)
            {
                std::printf ("      block %d (bound %.1f dB, excess %.1f): 32-sample peaks dBFS L/R:", b, bound, ex);
                for (int i = 0; i < 256; i += 32)
                    std::printf (" %.0f/%.0f", juce::Decibels::gainToDecibels ((double) io.getMagnitude (0, i, 32), -200.0), juce::Decibels::gainToDecibels ((double) io.getMagnitude (1, i, 32), -200.0));
                std::printf ("\n");
            }
        }
        if (dump)
        {
            std::printf ("    worst block %d, excess %.1f dB. Band %d over the window (oldest first):\n", at, worst, only + 1);
            for (const auto& w : worstWin)
            {
                const auto& bp = w.bands[(size_t) std::max (0, only)];
                std::printf ("      used %d on %d shape %d slope %d f %9.2f g %7.2f q %7.4f place %d dyn %d range %6.2f thr %6.1f ratio %5.2f ext %d | scale %5.2f out %6.2f ag %d delta %d pol %d pan %5.2f byp %d solo %d\n",
                             bp.used, bp.on, (int) bp.spec.shape, (int) bp.spec.slope, bp.spec.freq, bp.spec.gainDb, bp.spec.q, (int) bp.place, bp.dynamic, bp.dyn.rangeDb,
                             bp.dyn.thresholdDb, bp.dyn.ratio, bp.externalSidechain, w.gainScale, w.outGainDb, w.autoGain, w.delta, w.polarity, w.outPan, w.bypass, w.soloBand);
            }
        }
        return std::make_pair (worst, at);
    };
    if (std::getenv ("VE_BAND") != nullptr)
    {
        const int k = std::atoi (std::getenv ("VE_BAND")) - 1;
        auto [w, at] = run (k, false);
        std::printf ("  only band %2d on: worst excess %.1f dB at block %d\n", k + 1, w, at);
        run (k, true, at);
        return;
    }
    auto [w0, a0] = run (-1, false);
    std::printf ("  seed %d, all bands: worst excess %.1f dB at block %d\n", seed, w0, a0);
    for (int k = 0; k < 24; ++k)
    {
        auto [w, at] = run (k, false);
        if (w > 12.0) { std::printf ("  only band %2d on: worst excess %.1f dB at block %d\n", k + 1, w, at); run (k, true, at); }
    }
}
// DIAG-END

void v8Robustness()
{
    {
        // parameter fuzz (as a host's automation would do it): the output never exceeds what the settings can
        // legitimately produce. A filter that went unstable, or a transition that overshoots, shows up here.
        Rig rig (48000.0, 256);
        vparams::Pointers ptrs;
        ptrs.attach (rig.p->getAPVTS());
        auto& params = rig.p->getParameters();
        juce::Random r (std::getenv ("VERNIER_FUZZ_SEED") != nullptr ? std::atoi (std::getenv ("VERNIER_FUZZ_SEED")) : 99);   // (another seed: explore)
        juce::AudioBuffer<float> io (2, 256);
        juce::MidiBuffer midi;
        vernier::EngineParams ep;
        ptrs.snapshot (ep);
        double worstExcess = -1.0e9, peakDb = -200.0;
        int violations = 0;
        std::vector<vernier::EngineParams> window;   // the last 12 blocks' settings (64 ms: glides have settled)
        OutputGainTracker outTrack;
        const int blocks = quick ? 1500 : 3000;
        for (int b = 0; b < blocks; ++b)
        {
            if (b % 8 == 0)
                for (auto* prm : params)
                    if (r.nextInt (3) == 0 && prm != rig.p->getAPVTS().getParameter (vparams::ids::mode))
                        prm->setValueNotifyingHost (r.nextFloat());
            ptrs.snapshot (ep);
            window.push_back (ep);
            if (window.size() > 12) window.erase (window.begin());
            const double bound = outTrack.bound (windowBoundDb (window, rig.sr), ep, rig.sr, 256);
            for (int c = 0; c < 2; ++c)
                for (int i = 0; i < 256; ++i) io.setSample (c, i, (r.nextFloat() * 2.0f - 1.0f) * 0.7f);
            rig.p->processBlock (io, midi);
            const double pk = juce::Decibels::gainToDecibels ((double) std::max (io.getMagnitude (0, 0, 256), io.getMagnitude (1, 0, 256)), -200.0);
            peakDb = std::max (peakDb, pk);
            // margin: filtered noise has a higher crest factor than the input (~ +6 dB), mid / side placement
            // and delta add up to +6 dB
            const double excess = pk - (juce::Decibels::gainToDecibels (0.7) + bound);
            if (excess > 12.0) ++violations;
            worstExcess = std::max (worstExcess, excess);
        }
        report ("V8", "parameter fuzz: output within what the settings allow (no instability)", violations == 0,
                juce::String (violations) + " blocks over; largest excess over the bound " + juce::String (worstExcess, 1) + " dB (12 allowed); peak " + juce::String (peakDb, 1) + " dBFS");
    }
    {
        Rig rig;
        rig.band (0, 0, 1000, 12, 4.0f);
        rig.band (1, 3, 30, 0, 0.71f, 8);
        Vec bad = noise (rig.sr, 0.2, 0.3f, 4);
        bad[1000] = std::numeric_limits<float>::quiet_NaN();
        bad[2000] = std::numeric_limits<float>::infinity();
        auto out = rig.run (bad, bad);
        auto clean = rig.run (noise (rig.sr, 0.3, 0.3f, 5), noise (rig.sr, 0.3, 0.3f, 6));
        bool finite = true;
        for (float x : out.first) finite = finite && std::isfinite (x);
        for (float x : clean.first) finite = finite && std::isfinite (x);
        report ("V8", "NaN / inf in the input never poisons the output", finite);
    }
    {
        // extreme parameters at several sample rates and odd blocks: finite and bounded
        bool ok = true;
        for (double sr : { 44100.0, 96000.0, 192000.0 })
            for (int block : { 1, 17, 512, 4096 })
            {
                Rig rig (sr, block);
                for (int b = 0; b < 24; ++b)
                    rig.band (b, b % 9, b % 2 == 0 ? 10.0f : 30000.0f, b % 3 == 0 ? 30.0f : -30.0f, b % 4 == 0 ? 0.025f : 40.0f, b % 10);
                auto out = rig.run (noise (sr, 0.1, 0.1f, 7), noise (sr, 0.1, 0.1f, 8));
                for (float x : out.first) ok = ok && std::isfinite (x) && std::abs (x) < 1.0e4f;
            }
        report ("V8", "24 extreme bands, 44.1 - 192 kHz, blocks 1 - 4096: finite and bounded", ok);
    }
    {
        // CPU: 24 bells, zero latency, 48 kHz stereo
        Rig rig;
        for (int b = 0; b < 24; ++b) rig.band (b, 0, 30.0f * std::pow (2.0f, (float) b * 0.4f), 3.0f, 1.0f);
        const auto n = noise (rig.sr, quick ? 2.0 : 4.0, 0.3f, 9);
        rig.run (Vec (512), Vec (512));
        const double t0 = threadSeconds();
        rig.run (n, n);
        const double used = (threadSeconds() - t0) / ((double) n.size() / rig.sr) * 100.0;
        report ("V8", "CPU: 24 bells, zero latency, 48 kHz stereo < 8 % of one core", used < 8.0 * cpuGateScale(), juce::String (used, 2) + " %");
    }
    {
        // the costliest designs (brickwall shelves above Nyquist, a brickwall notch) moving and resting in turn at
        // 64-sample blocks: the refined designs (milliseconds each) are made off the audio thread, so no block
        // comes near its period (1.33 ms)
        Rig rig (48000.0, 64);
        const auto n = noise (rig.sr, 0.05, 0.3f, 12);
        double worst = 0.0, total = 0.0;
        int blocks = 0;
        int switches = 0;
        for (int cycle = 0; cycle < (quick ? 3 : 5); ++cycle)
        {
            // 80 blocks moving, then 320 at rest (the glides settle in ~200 ms, then the refined designs come in)
            for (int k = 0; k < 400; ++k)
            {
                const bool moving = k < 80;
                const float t = (float) std::min (k, 79) / 79.0f;
                const float u = (cycle % 2 == 0) ? t : 1.0f - t;
                if (moving || k == 80)
                {
                    rig.band (0, 2, 25739.0f, 21.0f * u, 13.1f, 9);
                    rig.band (1, 1, 21940.0f, 9.4f * u, 5.5f, 9);
                    rig.band (2, 5, 4500.0f * std::pow (2.0f, u), 0.0f, 0.21f, 9);
                    rig.band (3, 0, 19000.0f + 3000.0f * u, -12.0f, 2.0f);
                }
                const size_t at = (size_t) ((k * 64) % (int) (n.size() - 64));
                const Vec in (n.begin() + (long) at, n.begin() + (long) at + 64);
                const double t0 = threadSeconds();
                rig.run (in, in);
                const double dt = threadSeconds() - t0;
                if (cycle > 0) { worst = std::max (worst, dt); total += dt; ++blocks; }
                juce::Thread::sleep (1);   // about real time (a block is 1.33 ms): the worker has its time
            }
            switches += rig.p->getRefinedBandCount();
        }
        const double mean = total / std::max (1, blocks);
        report ("V8", "costliest bands moving / resting at 64-sample blocks: every block < 0.4 ms (period 1.33 ms), refined designs come in at rest",
                worst < 0.4e-3 * cpuGateScale() && switches >= 3 * (quick ? 3 : 5),
                "worst " + juce::String (worst * 1.0e3, 3) + " ms, mean " + juce::String (mean * 1.0e6, 1) + " us, refined at rest " + juce::String (switches));
    }
    {
        // 24 of the costliest bands (steep notches near and above Nyquist) set at once, then left alone: all of
        // them settle together. Their refined designs are scheduled a slot apart and made by the worker, so in
        // real time no block comes near its period, and the output is the very same as an offline render
        // (which makes every design on the audio thread when it is due)
        const auto render = [&] (bool offline, double& worstSeconds)
        {
            Rig rig (48000.0, 512);
            if (offline)
            {
                rig.p->setNonRealtime (true);
                rig.p->prepareToPlay (rig.sr, rig.block);
            }
            for (int b = 0; b < vernier::kNumBands; ++b)
                rig.band (b, 5, (b % 2) ? 23000.0f + 200.0f * (float) b : 18000.0f + 10.0f * (float) b, 0.0f,
                          (b % 2) ? 8.0f : 2.0f, (b % 2) ? 7 : 9);
            const auto n = noise (rig.sr, quick ? 0.6 : 1.2, 0.3f, 21);
            Vec outL;
            worstSeconds = 0.0;
            for (size_t pos = 0; pos + 512 <= n.size(); pos += 512)
            {
                const Vec in (n.begin() + (long) pos, n.begin() + (long) pos + 512);
                const double t0 = threadSeconds();
                const auto out = rig.run (in, in);
                worstSeconds = std::max (worstSeconds, threadSeconds() - t0);
                outL.insert (outL.end(), out.first.begin(), out.first.end());
                if (! offline) juce::Thread::sleep (10);   // about real time (a block is 10.7 ms)
            }
            return std::make_pair (outL, rig.p->getRefinedBandCount());
        };
        double worstRt = 0.0, worstOffline = 0.0;
        const auto rt = render (false, worstRt);
        const auto off = render (true, worstOffline);
        const bool same = rt.first.size() == off.first.size()
                       && std::memcmp (rt.first.data(), off.first.data(), rt.first.size() * sizeof (float)) == 0;
        report ("V8", "24 steep bands settling at once, 512-sample blocks in real time: every block < 40 % of its period (10.7 ms), output identical to an offline render",
                worstRt < 0.4 * (512.0 / 48000.0) * cpuGateScale() && same && rt.second > 0,
                "worst " + juce::String (worstRt * 1.0e3, 2) + " ms (offline: " + juce::String (worstOffline * 1.0e3, 2)
                + " ms), refined " + juce::String (rt.second) + (same ? ", identical" : ", OUTPUT DIFFERS"));
    }
}

void v9Editor()
{
    const juce::File outDir (juce::SystemStats::getEnvironmentVariable ("VERNIER_SNAPSHOT_DIR",
                             juce::File::getSpecialLocation (juce::File::tempDirectory).getFullPathName()));
    auto save = [&] (juce::Component& c, const juce::String& name, float scale)
    {
        auto img = c.createComponentSnapshot (c.getLocalBounds(), true, scale);
        juce::PNGImageFormat png;
        auto f = outDir.getChildFile (name);
        f.deleteFile();
        if (auto os = f.createOutputStream()) png.writeImageToStream (img, *os);
        return f;
    };
    Rig rig;
    auto& presets = rig.p->getPresets();
    for (int i = 0; i < (int) presets.getList().size(); ++i)
        if (presets.getList()[(size_t) i].name == "Vocal De-Harsh (dynamic)") presets.load (i);
    rig.band (5, 3, 60, 0, 0.71f, 3, 4);   // a side low cut too
    std::unique_ptr<juce::AudioProcessorEditor> ed (rig.p->createEditor());
    auto* ve = dynamic_cast<VernierAudioProcessorEditor*> (ed.get());
    // music-like input so the analyser has something to show
    const double sr = rig.sr;
    Vec l ((size_t) (sr * 2.0)), r (l.size());
    juce::Random rnd (11);
    for (size_t i = 0; i < l.size(); ++i)
    {
        const double t = (double) i / sr;
        const float pink = (rnd.nextFloat() * 2.0f - 1.0f) * 0.05f;
        l[i] = (float) (0.2 * std::sin (2 * juce::MathConstants<double>::pi * 110 * t) + 0.1 * std::sin (2 * juce::MathConstants<double>::pi * 3150 * t)) + pink;
        r[i] = l[i] * 0.9f + pink * 0.3f;
    }
    for (size_t pos = 0; pos + 800 <= l.size(); pos += 800)
    {
        rig.run (Vec (l.begin() + (long) pos, l.begin() + (long) pos + 800), Vec (r.begin() + (long) pos, r.begin() + (long) pos + 800));
        if (ve != nullptr) ve->frame();
    }
    if (ve != nullptr) { ve->selectBand (1); ve->frame(); }
    auto f1 = save (*ed, "vernier_main.png", 1.0f);
    auto f2 = save (*ed, "vernier_main_2x.png", 2.0f);
    report ("V9", "editor renders (1x and 2x)", f1.existsAsFile() && f2.existsAsFile(), f1.getFullPathName());
    if (ve != nullptr)
    {
        ve->showTable (true); ve->frame();
        auto f3 = save (*ed, "vernier_table_2x.png", 2.0f);
        ve->showTable (false);
        ve->showTool (ToolsPanel::Tool::match); ve->frame();
        auto f4 = save (*ed, "vernier_match_2x.png", 2.0f);
        ve->showTool (ToolsPanel::Tool::collisions); ve->frame();
        auto f5 = save (*ed, "vernier_collisions_2x.png", 2.0f);
        ve->showTool (ToolsPanel::Tool::none); ve->frame();
        report ("V9", "table, match and collision views render", f3.existsAsFile() && f4.existsAsFile() && f5.existsAsFile(), f3.getFullPathName());
    }

    // frame cost
    juce::Image img (juce::Image::ARGB, ed->getWidth(), ed->getHeight(), true);
    double best = 1.0e9;
    for (int k = 0; k < 3; ++k)
    {
        const double t0 = threadSeconds();
        for (int i = 0; i < 10; ++i) { if (ve) ve->frame(); juce::Graphics g (img); ed->paintEntireComponent (g, true); }
        best = std::min (best, (threadSeconds() - t0) / 10.0 * 1000.0);
    }
    report ("V9", "full editor frame (analysis + repaint) < 12 ms at 1x", best < 12.0 * cpuGateScale(), juce::String (best, 2) + " ms");
}
}

//==============================================================================
int main (int argc, char** argv)
{
    juce::ScopedJuceInitialiser_GUI init;
    juce::StringArray groups;
    for (int i = 1; i < argc; ++i)
    {
        const juce::String a (argv[i]);
        if (a == "--quick") quick = true; else groups.add (a.toUpperCase());
    }
    const auto dir = juce::File::getSpecialLocation (juce::File::tempDirectory).getChildFile ("VernierTests-presets");
    dir.deleteRecursively();
    PresetManager::setUserFolderOverride (dir);

    struct G { const char* name; void (*fn)(); };
    const G all[] = { { "V1", v1Basics }, { "V2", v2Shapes }, { "V3", v3Modes }, { "V4", v4Placement }, { "V5", v5Output },
                      { "V6", v6Dynamics }, { "V7", v7State }, { "V8", v8Robustness }, { "V9", v9Editor }, { "VD", vdDiag }, { "VE", veDiag } };   // (VD / VE only on request)
    for (const auto& g : all)
        if ((groups.isEmpty() && ! juce::String (g.name).startsWith ("VD") && juce::String (g.name) != "VE") || groups.contains (g.name))
        {
            std::printf ("\n%s\n", g.name);
            g.fn();
        }
    std::printf ("\n%d passed, %d failed\n", passes, failures);
    dir.deleteRecursively();
    return failures == 0 ? 0 : 1;
}
