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
//   VC  editor controls: typed values, drags, wheel / key steps, menus, AUTO threshold, solo, layout, UI state
//   VG  EQ display: node drags (host gestures, Shift, undo), wheel / arrow steps, gain scale, selection, resonance
//       markers, sketch, band menu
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
    {
        // past FirEngine's longest kernel (65536) a mode keeps that length: Linear Maximum at 192 kHz used to ask
        // for 131072 taps, get 65536, and map every band an octave up
        const vernier::dsp::BandSpec spec { vernier::dsp::Shape::bell, 1000, 12, 4, vernier::dsp::Slope::db12 };
        juce::String detail;
        double worst = 0.0;
        for (const int m : { 5, 6 })
        {
            Rig rig (192000.0, 512);
            rig.mode (m);
            rig.band (0, 0, 1000, 12, 4.0f);
            for (const double hz : { 1000.0, 2000.0 })
            {
                const double got = gainAt (rig, hz);
                worst = std::max (worst, std::abs (got - vernier::dsp::gainToDb (vernier::dsp::linearPhaseMagnitude (spec, hz))));
                detail << (detail.isEmpty() ? "" : ", ") << (m == 5 ? "VH " : "Max ") << juce::String (hz / 1000.0, 0) << " kHz " << juce::String (got, 2);
            }
        }
        report ("V3", "Linear Very High / Maximum at 192 kHz: a +12 dB 1 kHz bell plays at 1 kHz", worst < 0.2, detail + " dB");
    }
    {
        // Natural Phase's latency is a fixed pre-delay: its kernel is long enough for a narrow low band to ring
        // out (8192 taps at 48 kHz left this bell 1 dB short)
        Rig rig;
        rig.mode (1);
        rig.band (0, 0, 30, 12, 4.0f);
        const double got = gainAt (rig, 30.0);
        report ("V3", "Natural Phase: a +12 dB 30 Hz Q 4 bell within 0.4 dB at 48 kHz", std::abs (got - 12.0) < 0.4, juce::String (got, 2) + " dB");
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
    {
        // the designs top out at +-30 dB, and so does a band's effective gain, in every mode: gain scale 200 %
        // takes a +20 dB bell to +30 dB
        juce::String detail;
        bool ok = true;
        for (const int m : { 0, 4 })
        {
            Rig rig;
            if (m != 0) rig.mode (m);
            rig.band (0, 0, 1000, 20, 2.0f);
            rig.set (vparams::ids::gainScale, 200.0f);
            const double g = gainAt (rig, 1000);
            ok = ok && std::abs (g - 30.0) < 0.1;
            detail << (m == 0 ? "zero latency " : ", linear high ") << juce::String (g, 2) << " dB";
        }
        report ("V5", "gain scale 200 % on a +20 dB bell: +30 dB, the limit of every band", ok, detail);
    }
    {
        // pan balances two channels: a mono instance keeps its level (a stereo track's state moved to a mono
        // track used to turn it down, or mute it at full pan)
        Rig rig;
        auto layout = rig.p->getBusesLayout();
        layout.inputBuses.getReference (0) = juce::AudioChannelSet::mono();
        layout.outputBuses.getReference (0) = juce::AudioChannelSet::mono();
        rig.p->releaseResources();
        const bool mono = rig.p->setBusesLayout (layout);
        rig.p->prepareToPlay (rig.sr, rig.block);
        rig.set (vparams::ids::outPan, 100.0f);
        const double g = gainAt (rig, 1000);
        report ("V5", "output pan leaves a mono instance's level alone", mono && rig.numChannels() == 1 && std::abs (g) < 0.01,
                juce::String (g, 2) + " dB at full right");
    }
    {
        // solo fades out as it fades in (un-soloing used to cut straight back to the mix), and the audition
        // follows the band's shape (a bell turned low cut auditions the cut's pass band, not the bell's region)
        Rig rig (48000.0, 480);
        rig.band (0, 0, 3000, 0, 2.0f);
        const auto tone = sine (rig.sr, 1.0, 125.0, 0.5f);
        Vec out;
        for (size_t pos = 0; pos + 480 <= tone.size(); pos += 480)
        {
            rig.p->setSoloBand (pos >= 24000 && pos < 36000 ? 0 : -1);
            const Vec in (tone.begin() + (long) pos, tone.begin() + (long) pos + 480);
            const auto o = rig.run (in, in);
            out.insert (out.end(), o.first.begin(), o.first.end());
        }
        double maxStep = 0.0;
        for (size_t i = 1; i < out.size(); ++i) maxStep = std::max (maxStep, (double) std::abs (out[i] - out[i - 1]));
        const double ownStep = 0.5 * 2.0 * juce::MathConstants<double>::pi * 125.0 / rig.sr;
        Rig cut;
        cut.band (0, 0, 1000, 0, 1.0f);
        cut.p->setSoloBand (0);
        const auto hi = sine (cut.sr, 0.2, 8000.0, 0.25f);
        cut.run (hi, hi);
        cut.set (vparams::bandId (0, "shape"), 3.0f);
        const double auditioned = gainAt (cut, 8000.0);   // the low cut's pass band: a high pass at 1 kHz
        report ("V5", "solo fades in and out (no step larger than the signal's own); the audition follows the shape",
                maxStep < 1.25 * ownStep && std::abs (auditioned) < 0.5,
                "largest step " + juce::String (maxStep, 4) + " (the tone's own " + juce::String (ownStep, 4) + "), 8 kHz in a 1 kHz low cut's audition "
                + juce::String (auditioned, 1) + " dB");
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
    {
        // dynamics move a band's gain: a cut, notch or band pass has none, so it stays static and reports no gain
        // change (it used to report the full range while the sound did not move)
        bool ok = true;
        juce::String detail;
        for (const int shape : { 3, 4, 5, 6 })
        {
            Rig rig;
            rig.band (0, shape, 1000, 0, 1.0f);
            rig.set (vparams::bandId (0, "dyn"), 1.0f);
            rig.set (vparams::bandId (0, "range"), -18.0f);
            rig.set (vparams::bandId (0, "thresh"), -40.0f);
            rig.set (vparams::bandId (0, "ratio"), 20.0f);
            const auto s = sine (rig.sr, 0.5, 900, 0.5f);
            const auto out = rig.run (s, s);
            Rig ref;
            ref.band (0, shape, 1000, 0, 1.0f);
            const auto still = ref.run (s, s);
            const double change = rmsDb (out.first, s.size() / 2, s.size()) - rmsDb (still.first, s.size() / 2, s.size());
            const float offset = rig.p->getBandOffsetDb (0), level = rig.p->getBandLevelDb (0);
            ok = ok && std::abs (change) < 1.0e-3 && std::abs (offset) < 1.0e-6f && level <= -119.0f;
            detail << (detail.isEmpty() ? "" : ", ") << vparams::shapeNames()[shape] << " " << juce::String (offset, 1) << " dB";
        }
        report ("V6", "dynamic cut / notch / band pass: static, reports no gain change", ok, detail);
    }
    {
        // Dynamic switched off while the band is cutting: the gain glides back like any gain change (it used to
        // be back at 0 dB within 2 ms)
        Rig rig;
        rig.band (0, 0, 2000, 0, 1.5f);
        rig.set (vparams::bandId (0, "dyn"), 1.0f);
        rig.set (vparams::bandId (0, "range"), -12.0f);
        rig.set (vparams::bandId (0, "thresh"), -30.0f);
        rig.set (vparams::bandId (0, "ratio"), 20.0f);
        rig.set (vparams::bandId (0, "attack"), 5.0f);
        const auto tone = sine (rig.sr, 1.0, 2000.0, 0.5f);
        const size_t at = 24576;
        rig.run (Vec (tone.begin(), tone.begin() + (long) at), Vec (tone.begin(), tone.begin() + (long) at));
        rig.set (vparams::bandId (0, "dyn"), 0.0f);
        const Vec rest (tone.begin() + (long) at, tone.end());
        const auto out = rig.run (rest, rest);
        const auto peakDb = [&] (size_t from) { float pk = 0.0f; for (size_t i = from; i < from + 48; ++i) pk = std::max (pk, std::abs (out.first[i])); return juce::Decibels::gainToDecibels (pk / 0.5f); };
        const float after1ms = peakDb (48), after2ms = peakDb (96), end = peakDb (out.first.size() - 48);
        report ("V6", "Dynamic switched off while cutting: the gain glides back (20 ms)", after1ms < -10.0f && after2ms < -9.0f && std::abs (end) < 0.1f,
                juce::String (after1ms, 1) + " dB after 1 ms, " + juce::String (after2ms, 1) + " after 2 ms, " + juce::String (end, 2) + " at the end");
    }
    {
        // switched back on while gliding back: the dynamics carry on from the offset left, so the cut stays within
        // the 12 dB range (a glide-back folded into the band's gain added the fresh offset to it: -17.6 dB)
        Rig rig;
        rig.band (0, 0, 2000, 0, 1.5f);
        rig.set (vparams::bandId (0, "dyn"), 1.0f);
        rig.set (vparams::bandId (0, "range"), -12.0f);
        rig.set (vparams::bandId (0, "thresh"), -30.0f);
        rig.set (vparams::bandId (0, "ratio"), 20.0f);
        rig.set (vparams::bandId (0, "attack"), 1.0f);
        const auto tone = sine (rig.sr, 1.0, 2000.0, 0.5f);
        const auto part = [&] (size_t from, size_t to) { return Vec (tone.begin() + (long) from, tone.begin() + (long) to); };
        rig.run (part (0, 24576), part (0, 24576));
        rig.set (vparams::bandId (0, "dyn"), 0.0f);
        rig.run (part (24576, 25056), part (24576, 25056));   // 10 ms off
        rig.set (vparams::bandId (0, "dyn"), 1.0f);
        const auto out = rig.run (part (25056, tone.size()), part (25056, tone.size()));
        float deepest = 0.0f;
        for (size_t a = 0; a + 48 <= out.first.size(); a += 48)
        {
            float pk = 0.0f;
            for (size_t i = a; i < a + 48; ++i) pk = std::max (pk, std::abs (out.first[i]));
            deepest = std::min (deepest, juce::Decibels::gainToDecibels (pk / 0.5f));
        }
        report ("V6", "Dynamic off and on again within 10 ms: the cut stays within the range", deepest > -12.5f,
                "deepest 1 ms peak " + juce::String (deepest, 1) + " dB (range -12)");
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
    {
        // typed values: the first number counts, a comma between digits is a decimal comma (it used to be dropped:
        // "+2,25 dB" became +30 dB), k is x 1000 (also in the decimal point's place), note names are their pitch
        auto& ap = a.p->getAPVTS();
        struct T { const char* param; int band; const char* text; float want; };
        const T cases[] = {
            { "gain", 0, "+2,25 dB", 2.25f }, { "gain", 0, "-1,5", -1.5f }, { "gain", 0, "\xe2\x88\x92" "3 dB", -3.0f },
            { "q", 0, "0,7", 0.7f }, { "ratio", 0, "4:1", 4.0f }, { "attack", 0, "0,5 ms", 0.5f }, { "thresh", 0, "-24,5 dBFS", -24.5f },
            { "freq", 0, "1,5 kHz", 1500.0f }, { "freq", 0, "2k5", 2500.0f }, { "freq", 0, "1.5k", 1500.0f }, { "freq", 0, "440 Hz", 440.0f },
            { "freq", 0, "A4", 440.0f }, { "freq", 0, "C#3", 138.591f }, { "freq", 0, "Eb2", 77.782f }, { "freq", 0, "a4 +12c", 443.059f },
            { "outGain", -1, "-6,5 dB", -6.5f },
        };
        juce::String wrong;
        for (const auto& c : cases)
        {
            auto* prm = ap.getParameter (c.band < 0 ? juce::String (c.param) : vparams::bandId (c.band, c.param));
            const float v = prm->convertFrom0to1 (prm->getValueForText (juce::CharPointer_UTF8 (c.text)));
            if (std::abs (v - c.want) > 1.0e-3f * std::max (1.0f, std::abs (c.want)))
                wrong << (wrong.isEmpty() ? "" : ", ") << juce::String (juce::CharPointer_UTF8 (c.text)) << " -> " << juce::String (v, 3);
        }
        report ("V7", "typed values: decimal comma, k (1.5k, 1k5), note names (A4, C#3, Eb2), first number only",
                wrong.isEmpty(), wrong.isEmpty() ? juce::String ((int) std::size (cases)) + " texts" : wrong);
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
    {
        // CPU: Natural Phase (16384 taps at 48 kHz, 32768 at 96 kHz) with 8 bells and 2 dynamic bands acting on
        // modulated noise, so the target is re-committed and the kernels redesigned all the time
        bool ok = true;
        juce::String detail;
        for (const double sr : { 48000.0, 96000.0 })
        {
            Rig rig (sr, 512);
            rig.mode (1);
            for (int b = 0; b < 8; ++b) rig.band (b, 0, 40.0f * std::pow (2.5f, (float) b), b % 2 == 0 ? 3.0f : -3.0f, 1.0f);
            for (int b = 8; b < 10; ++b)
            {
                rig.band (b, 0, b == 8 ? 200.0f : 4000.0f, 0.0f, 1.5f);
                rig.set (vparams::bandId (b, "dyn"), 1.0f);
                rig.set (vparams::bandId (b, "range"), -9.0f);
                rig.set (vparams::bandId (b, "thresh"), -40.0f);
                rig.set (vparams::bandId (b, "attack"), 5.0f);
                rig.set (vparams::bandId (b, "release"), 50.0f);
            }
            auto n = noise (sr, quick ? 2.0 : 4.0, 0.3f, 14);
            for (size_t i = 0; i < n.size(); ++i) n[i] *= 0.55f + 0.45f * (float) std::sin (2.0 * juce::MathConstants<double>::pi * 3.0 * (double) i / sr);
            rig.run (Vec (8192), Vec (8192));
            const double t0 = threadSeconds();
            rig.run (n, n);
            const double used = (threadSeconds() - t0) / ((double) n.size() / sr) * 100.0;
            const double gate = sr > 50000.0 ? 18.0 : 12.0;
            ok = ok && used < gate * cpuGateScale();
            detail << (detail.isEmpty() ? "" : ", ") << juce::String (sr / 1000.0, 0) << " kHz " << juce::String (used, 2) << " %";
        }
        report ("V8", "CPU: Natural Phase, 8 bells + 2 dynamic bands acting, 48 / 96 kHz stereo < 12 / 18 % of one core", ok, detail);
    }
    {
        // auto gain on a curve that stands still costs nothing (24 flat tilts: its 48 points x 24 analog responses
        // take ~2 ms, and were redone every 10 ms on the audio thread, past the period of a 64-sample block), and
        // a change is still followed
        const auto cost = [] (bool autoGain)
        {
            Rig rig (48000.0, 64);
            for (int b = 0; b < 24; ++b) rig.band (b, 8, 30.0f * std::pow (2.0f, (float) b * 0.4f), 3.0f, 1.0f);
            rig.set (vparams::ids::autoGain, autoGain ? 1.0f : 0.0f);
            const auto n = noise (rig.sr, quick ? 0.5 : 1.0, 0.3f, 13);
            rig.run (Vec (4800), Vec (4800));
            double best = 1.0e9;
            for (int k = 0; k < 3; ++k)
            {
                const double t0 = threadSeconds();
                rig.run (n, n);
                best = std::min (best, threadSeconds() - t0);
            }
            return best;
        };
        const double off = cost (false), on = cost (true);
        Rig rig;
        rig.band (0, 1, 120, 9, 0.7f);
        rig.set (vparams::ids::autoGain, 1.0f);
        rig.run (Vec (4800), Vec (4800));
        const float before = rig.p->getAutoGainDb();
        rig.set (vparams::bandId (0, "gain"), -6.0f);
        rig.run (Vec (1024), Vec (1024));
        vparams::Pointers ptrs;
        ptrs.attach (rig.p->getAPVTS());
        vernier::EngineParams ep;
        ptrs.snapshot (ep);
        const double want = vernier::EqEngine::autoGainCompensation (ep, rig.sr);
        const float after = rig.p->getAutoGainDb();
        report ("V8", "auto gain on a still curve: no extra CPU (24 flat tilts, 64-sample blocks); a change is followed",
                on < 1.3 * off * cpuGateScale() && std::abs (after - want) < 1.0e-4 && before < -1.0f,
                "on / off " + juce::String (on / off, 2) + "; " + juce::String (before, 2) + " dB, then " + juce::String (after, 2)
                + " dB after the change (static curve: " + juce::String (want, 2) + ")");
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

//==============================================================================
/** Helpers for driving the editor's controls directly (VC). */
namespace vc
{
using MIS = juce::MouseInputSource;
using Editor = VernierAudioProcessorEditor;

template <typename T> void findAll (juce::Component& root, std::vector<T*>& out)
{
    if (auto* t = dynamic_cast<T*> (&root)) out.push_back (t);
    for (auto* c : root.getChildren()) findAll (*c, out);
}
template <typename T> T* find (juce::Component& root)
{
    std::vector<T*> all;
    findAll (root, all);
    return all.empty() ? nullptr : all.front();
}
template <typename T> T* findTitled (juce::Component& root, const juce::String& text)
{
    std::vector<T*> all;
    findAll (root, all);
    for (auto* t : all) if (t->getButtonText() == text) return t;
    return nullptr;
}
vctl::Knob* knobFor (juce::Component& root, const juce::RangedAudioParameter* p)
{
    std::vector<vctl::Knob*> knobs;
    findAll (root, knobs);
    for (auto* k : knobs) if (k->getParameter() == p) return k;
    return nullptr;
}

juce::MouseEvent mouse (juce::Component& c, juce::Point<float> pos, juce::ModifierKeys mods = {}, int clicks = 1, juce::Point<float> down = { -1.0f, -1.0f })
{
    const auto t = juce::Time::getCurrentTime();
    return juce::MouseEvent (juce::Desktop::getInstance().getMainMouseSource(), pos, mods, MIS::defaultPressure, MIS::defaultOrientation,
                             MIS::defaultRotation, MIS::defaultTiltX, MIS::defaultTiltY, &c, &c, t, down.x < 0.0f ? pos : down, t, clicks, false);
}

void pump (int ms = 30) { juce::MessageManager::getInstance()->runDispatchLoopUntil (ms); }

/** Centre of a band table cell, as BandTable::resized lays the columns out. */
juce::Point<float> tableCell (const BandTable& t, int row, int col)
{
    const float w[] = { 0.4f, 0.45f, 1.15f, 0.95f, 0.85f, 0.65f, 1.0f, 0.75f, 0.45f, 0.95f, 0.8f, 0.75f, 0.75f, 0.8f, 0.8f };
    float total = 0.0f;
    for (float x : w) total += x;
    const float avail = (float) t.getWidth() - 16.0f;
    float x = 8.0f;
    for (int k = 0; k < col; ++k) x += avail * w[k] / total;
    return { x + 0.5f * avail * w[col] / total, 22.0f + 22.0f * ((float) row + 0.5f) };
}

/** Menus are desktop windows. Under a bare Xvfb (no window manager, as in CI) JUCE sets window properties named
    by atoms only a window manager creates, and the server fails the run (BadAtom). They are created here, before
    JUCE starts, on a connection left open for the whole run (a server whose last client leaves forgets them). */
void createWindowManagerAtoms()
{
   #if JUCE_LINUX
    static juce::DynamicLibrary x11 ("libX11.so.6");
    using OpenDisplay = void* (*) (const char*);
    using InternAtom = unsigned long (*) (void*, const char*, int);
    auto openDisplay = reinterpret_cast<OpenDisplay> (x11.getFunction ("XOpenDisplay"));
    auto internAtom = reinterpret_cast<InternAtom> (x11.getFunction ("XInternAtom"));
    if (openDisplay == nullptr || internAtom == nullptr) return;
    if (auto* display = openDisplay (nullptr))
        for (const char* name : { "WM_PROTOCOLS", "WM_TAKE_FOCUS", "WM_DELETE_WINDOW", "_NET_WM_PING", "WM_CHANGE_STATE", "WM_STATE",
                                  "_NET_WM_WINDOW_TYPE", "_NET_WM_STATE", "_NET_WM_STATE_HIDDEN", "_NET_WM_STATE_FULLSCREEN", "_NET_WM_MOVERESIZE",
                                  "_NET_FRAME_EXTENTS", "_NET_WORKAREA", "_MOTIF_WM_HINTS", "_NET_WM_ALLOWED_ACTIONS",
                                  "_NET_WM_WINDOW_TYPE_NORMAL", "_NET_WM_WINDOW_TYPE_COMBO" })
            internAtom (display, name, 0);   // (a round trip: the atom exists when it returns)
   #endif
}

/** The newest open popup menu window (a submenu after its parent), or nullptr. */
juce::Component* menuWindow()
{
    auto& desk = juce::Desktop::getInstance();
    for (int i = desk.getNumComponents(); --i >= 0;)
        if (auto* c = desk.getComponent (i); c->getName() == "menu" && c->isVisible()) return c;
    return nullptr;
}

int undoSteps (juce::UndoManager& um)
{
    int n = 0;
    while (um.canUndo()) { um.undo(); ++n; }
    while (um.canRedo()) um.redo();
    return n;
}

struct Gestures : private juce::AudioProcessorParameter::Listener
{
    explicit Gestures (juce::AudioProcessorParameter& p) : param (p) { param.addListener (this); }
    ~Gestures() override { param.removeListener (this); }
    void parameterValueChanged (int, float) override {}
    void parameterGestureChanged (int, bool starting) override { (starting ? begins : ends)++; }
    juce::AudioProcessorParameter& param;
    int begins = 0, ends = 0;
};

/** One parameter as a host sees it (an AudioProcessorListener, as the plug-in wrappers are, told after every
    parameter listener): its gestures, how many overlap, and the values that arrive while it is not touched
    (touched = a flag the last begin sets and the last end clears, as hosts keep it; Touch automation does not
    record those values). */
struct HostTouch : private juce::AudioProcessorListener
{
    HostTouch (juce::AudioProcessor& p, const juce::AudioProcessorParameter& prm) : proc (p), index (prm.getParameterIndex()) { proc.addListener (this); }
    ~HostTouch() override { proc.removeListener (this); }
    void audioProcessorParameterChanged (juce::AudioProcessor*, int i, float) override { if (i == index) { ++values; if (! touched) ++untouched; } }
    void audioProcessorChanged (juce::AudioProcessor*, const ChangeDetails&) override {}
    void audioProcessorParameterChangeGestureBegin (juce::AudioProcessor*, int i) override
    {
        if (i != index) return;
        ++begins;
        maxOpen = std::max (maxOpen, ++open);
        touched = true;
    }
    void audioProcessorParameterChangeGestureEnd (juce::AudioProcessor*, int i) override
    {
        if (i != index) return;
        ++ends;
        --open;
        touched = false;
    }
    /** "T": touched in one gesture that every write fell inside; "-": not touched, nothing written; "?": anything else. */
    juce::String lane() const
    {
        if (begins == 1 && ends == 1 && values > 0 && untouched == 0) return "T";
        return begins == 0 && ends == 0 && values == 0 ? "-" : "?";
    }
    juce::AudioProcessor& proc;
    int index, begins = 0, ends = 0, open = 0, maxOpen = 0, values = 0, untouched = 0;
    bool touched = false;
};

/** The undo history's step names, newest first (walked down and back up). */
juce::StringArray undoNames (juce::UndoManager& um)
{
    juce::StringArray names;
    while (um.canUndo()) { names.add (um.getUndoDescription()); um.undo(); }
    while (um.canRedo()) um.redo();
    return names;
}
} // namespace vc

void vcEditorControls()
{
    const auto drag = juce::ModifierKeys (juce::ModifierKeys::leftButtonModifier);
    const auto fineDrag = juce::ModifierKeys (juce::ModifierKeys::leftButtonModifier | juce::ModifierKeys::shiftModifier);
    auto plain = [] (Rig& rig, int band, const char* id) { return rig.p->getAPVTS().getRawParameterValue (vparams::bandId (band, id))->load(); };

    {
        // band table: a typed value lands as typed (it was normalised twice: '2 kHz' gave 10 Hz); Escape cancels
        Rig rig;
        rig.band (0, 0, 1000.0f, 0.0f, 1.0f);
        std::unique_ptr<juce::AudioProcessorEditor> ed (rig.p->createEditor());
        auto* ve = dynamic_cast<vc::Editor*> (ed.get());
        ve->showTable (true);
        ve->frame();
        auto* table = vc::find<BandTable> (*ed);
        auto* field = vc::find<juce::TextEditor> (*table);
        enum class End { ret, focusLost, escape };
        auto type = [&] (int col, const char* text, End how)
        {
            table->mouseDoubleClick (vc::mouse (*table, vc::tableCell (*table, 0, col), {}, 2));
            field->setText (text, false);
            if (how == End::ret) field->onReturnKey();
            else if (how == End::focusLost) field->onFocusLost();
            else field->onEscapeKey();
            ve->frame();
        };
        type (3, "2 kHz", End::ret);
        type (4, "+6 dB", End::ret);
        type (5, "4", End::focusLost);
        type (9, "-40", End::ret);
        type (4, "-12", End::escape);
        const float f = plain (rig, 0, "freq"), g = plain (rig, 0, "gain"), q = plain (rig, 0, "q"), t = plain (rig, 0, "thresh");
        report ("VC", "band table: typed values land as typed (Return, focus loss); Escape cancels",
                std::abs (f - 2000.0f) < 1.0f && std::abs (g - 6.0f) < 0.01f && std::abs (q - 4.0f) < 0.01f && std::abs (t + 40.0f) < 0.01f && ! field->isVisible(),
                vparams::freqText (f) + ", " + vparams::dbText (g) + ", Q " + juce::String (q, 2) + ", thresh " + juce::String (t, 1));
    }

    {
        // band table: a value being typed goes in when the table is clicked elsewhere, by a click or by a double-click
        // opening another cell (the table takes no focus, so the field kept it and the typed value was dropped)
        Rig rig;
        rig.band (0, 0, 1000.0f, 0.0f, 1.0f);
        rig.band (1, 0, 4000.0f, 0.0f, 1.0f);
        std::unique_ptr<juce::AudioProcessorEditor> ed (rig.p->createEditor());
        auto* ve = dynamic_cast<vc::Editor*> (ed.get());
        ve->showTable (true);
        ve->frame();
        auto* table = vc::find<BandTable> (*ed);
        auto* field = vc::find<juce::TextEditor> (*table);
        const auto gain2 = vc::tableCell (*table, 1, 4);   // band 2's GAIN
        table->mouseDoubleClick (vc::mouse (*table, vc::tableCell (*table, 0, 3), {}, 2));   // band 1's FREQ
        field->setText ("2k", false);
        table->mouseDown (vc::mouse (*table, gain2));
        table->mouseUp (vc::mouse (*table, gain2));
        const bool byClick = ! field->isVisible() && std::abs (plain (rig, 0, "freq") - 2000.0f) < 1.0f;
        ve->frame();
        table->mouseDoubleClick (vc::mouse (*table, vc::tableCell (*table, 0, 5), {}, 2));   // band 1's Q
        field->setText ("3", false);
        table->mouseDoubleClick (vc::mouse (*table, gain2, {}, 2));   // (the double-click alone: its own press could miss)
        const auto gainText = rig.p->getAPVTS().getParameter (vparams::bandId (1, "gain"))->getCurrentValueAsText();
        const bool byDoubleClick = std::abs (plain (rig, 0, "q") - 3.0f) < 0.01f && field->isVisible() && field->getText() == gainText;
        field->onEscapeKey();
        report ("VC", "band table: a click or a double-click elsewhere enters the value being typed",
                byClick && byDoubleClick,
                "band 1 " + vparams::freqText (plain (rig, 0, "freq")) + " (typed 2k), Q " + juce::String (plain (rig, 0, "q"), 2) + " (typed 3), field \""
                    + field->getText() + "\"");
    }

    {
        // Shift pressed / released mid-drag continues from where the value is (the knob and the table jumped)
        Rig rig;
        rig.band (0, 0, 1000.0f, 0.0f, 1.0f);
        std::unique_ptr<juce::AudioProcessorEditor> ed (rig.p->createEditor());
        auto* ve = dynamic_cast<vc::Editor*> (ed.get());
        ve->showTable (true);
        ve->selectBand (0);
        ve->frame();
        // gain changes (dB) along one drag upward: 30 px, Shift pressed, 10 px, Shift released, 10 px. Expected: the
        // normal rate, no jump, the fine rate, no jump, the normal rate again
        auto strokes = [&] (juce::Component& c, juce::Point<float> at, float pxPerRange)
        {
            std::vector<float> g { plain (rig, 0, "gain") };
            c.mouseDown (vc::mouse (c, at));
            for (auto [dy, mods] : { std::pair<float, juce::ModifierKeys> { 30.0f, drag }, { 31.0f, fineDrag }, { 41.0f, fineDrag }, { 42.0f, drag }, { 52.0f, drag } })
            {
                c.mouseDrag (vc::mouse (c, at.translated (0.0f, -dy), mods, 1, at));
                g.push_back (plain (rig, 0, "gain"));
            }
            c.mouseUp (vc::mouse (c, at.translated (0.0f, -52.0f), {}, 1, at));
            const float normal = 60.0f * 10.0f / pxPerRange, fine = 60.0f * 10.0f / 1500.0f;   // dB per 10 px (gain spans 60 dB)
            const bool ok = std::abs (g[1] - g[0] - 3.0f * normal) < 0.3f && std::abs (g[2] - g[1]) < 0.1f && std::abs (g[3] - g[2] - fine) < 0.05f
                            && std::abs (g[4] - g[3]) < 0.1f && std::abs (g[5] - g[4] - normal) < 0.3f;
            juce::String steps;
            for (size_t i = 1; i < g.size(); ++i) steps << juce::String (g[i] - g[i - 1], 2) << (i + 1 < g.size() ? " " : "");
            return std::pair<bool, juce::String> { ok, steps };
        };
        auto* gp = rig.p->getAPVTS().getParameter (vparams::bandId (0, "gain"));
        auto* k = vc::knobFor (*ed, gp);
        const auto knob = strokes (*k, { (float) k->getWidth() * 0.5f, 40.0f }, 180.0f);
        rig.set (vparams::bandId (0, "gain"), 0.0f);
        ve->frame();
        auto* table = vc::find<BandTable> (*ed);
        const auto inTable = strokes (*table, vc::tableCell (*table, 0, 4), 200.0f);
        report ("VC", "Shift pressed / released mid-drag: the rate changes, the value does not jump (knob, band table)", knob.first && inTable.first,
                "knob " + knob.second + " dB, table " + inTable.second + " dB");
    }

    {
        // wheel notches and arrow keys on a knob: one gesture, one undo step, closed after a pause or on a rebind
        Rig rig;
        rig.band (0, 0, 1000.0f, 0.0f, 1.0f);
        rig.band (1, 0, 4000.0f, 0.0f, 1.0f);
        std::unique_ptr<juce::AudioProcessorEditor> ed (rig.p->createEditor());
        auto* ve = dynamic_cast<vc::Editor*> (ed.get());
        ve->selectBand (0);
        ve->frame();
        auto& um = rig.p->getUndoManager();
        auto* gp = rig.p->getAPVTS().getParameter (vparams::bandId (0, "gain"));
        auto* k = vc::knobFor (*ed, gp);
        vc::Gestures gc (*gp);
        um.clearUndoHistory();
        juce::MouseWheelDetails w {};
        w.deltaY = 0.05f;
        for (int i = 0; i < 20; ++i) k->mouseWheelMove (vc::mouse (*k, { 20.0f, 40.0f }), w);
        const bool openWhileTurning = gc.begins == 1 && gc.ends == 0;
        vc::pump (600);
        const bool closedAfterPause = gc.ends == 1;
        const int wheelSteps = vc::undoSteps (um);   // (undo / redo make gestures of their own: counted from here)
        um.clearUndoHistory();
        gc.begins = gc.ends = 0;
        for (int i = 0; i < 10; ++i) k->keyPressed (juce::KeyPress (juce::KeyPress::upKey));
        const bool keysOpen = gc.begins == 1 && gc.ends == 0;
        ve->selectBand (1);
        ve->frame();   // the band editor rebinds the knob: the open gesture ends at once
        const bool closedOnRebind = gc.begins == 1 && gc.ends == 1;
        const int keySteps = vc::undoSteps (um);
        report ("VC", "knob: 20 wheel notches / 10 arrow keys -> one gesture, one undo step each",
                openWhileTurning && closedAfterPause && keysOpen && closedOnRebind && wheelSteps == 1 && keySteps == 1,
                juce::String (wheelSteps) + " / " + juce::String (keySteps) + " undo steps");
    }

    {
        // a value being typed into a knob belongs to the band it was opened for, even if the knob is rebound first
        Rig rig;
        rig.band (0, 0, 1000.0f, 0.0f, 1.0f);
        rig.band (1, 0, 5000.0f, 0.0f, 1.0f);
        std::unique_ptr<juce::AudioProcessorEditor> ed (rig.p->createEditor());
        auto* ve = dynamic_cast<vc::Editor*> (ed.get());
        ve->selectBand (0);
        ve->frame();
        auto* k = vc::knobFor (*ed, rig.p->getAPVTS().getParameter (vparams::bandId (0, "freq")));
        k->keyPressed (juce::KeyPress (juce::KeyPress::returnKey));   // opens the value field
        auto* field = vc::find<juce::TextEditor> (*k);
        const bool opened = field->isVisible();
        field->setText ("2k", false);
        ve->selectBand (1);
        ve->frame();
        report ("VC", "knob: a value typed for band 1 lands on band 1 when the knob moves to band 2",
                opened && ! field->isVisible() && std::abs (plain (rig, 0, "freq") - 2000.0f) < 1.0f && std::abs (plain (rig, 1, "freq") - 5000.0f) < 1.0f
                    && k->getParameter() == rig.p->getAPVTS().getParameter (vparams::bandId (1, "freq")),
                "band 1 " + vparams::freqText (plain (rig, 0, "freq")) + ", band 2 " + vparams::freqText (plain (rig, 1, "freq")));
    }

    {
        // solo is an audition from the UI: a preset, an A / B switch, a session load or closing the editor ends it
        Rig rig;
        rig.band (0, 0, 1000.0f, 6.0f, 1.0f);
        rig.p->setSoloBand (0);
        rig.p->getPresets().load (0);
        const int afterPreset = rig.p->getSoloBand();
        rig.p->setSoloBand (0);
        rig.p->selectAB (1);
        const int afterAB = rig.p->getSoloBand();
        juce::MemoryBlock st;
        rig.p->getStateInformation (st);
        rig.p->setSoloBand (0);
        rig.p->setStateInformation (st.getData(), (int) st.getSize());
        const int afterLoad = rig.p->getSoloBand();
        {
            std::unique_ptr<juce::AudioProcessorEditor> ed (rig.p->createEditor());
            rig.p->setSoloBand (0);
        }
        const int afterClose = rig.p->getSoloBand();
        report ("VC", "solo ends with a preset, an A / B switch, a session load, the editor closing",
                afterPreset == -1 && afterAB == -1 && afterLoad == -1 && afterClose == -1,
                juce::String (afterPreset) + " " + juce::String (afterAB) + " " + juce::String (afterLoad) + " " + juce::String (afterClose));
    }

    {
        // MATCH with the table shown: the sheet keeps the graph's height (BANDS / SMOOTHING fell outside it)
        Rig rig;
        std::unique_ptr<juce::AudioProcessorEditor> ed (rig.p->createEditor());
        auto* ve = dynamic_cast<vc::Editor*> (ed.get());
        ve->showTable (true);
        ve->showTool (ToolsPanel::Tool::match);
        ve->frame();
        auto* tools = vc::find<ToolsPanel> (*ed);
        auto* table = vc::find<BandTable> (*ed);
        std::vector<juce::Component*> rows;
        for (auto* c : tools->getChildren()) if (c->isVisible()) rows.push_back (c);
        bool inside = ! rows.empty(), apart = true;
        for (size_t i = 0; i < rows.size(); ++i)
        {
            inside = inside && tools->getLocalBounds().contains (rows[i]->getBounds());
            for (size_t j = i + 1; j < rows.size(); ++j) apart = apart && ! rows[i]->getBounds().intersects (rows[j]->getBounds());
        }
        report ("VC", "MATCH with the table shown: every row inside the sheet, none overlapping, the table beside it",
                inside && apart && table->getRight() <= tools->getX(), "sheet " + juce::String (tools->getHeight()) + " px high");
    }

    {
        // band table scrolled down, then most bands go away: the scroll follows (the table looked empty)
        Rig rig;
        for (int b = 0; b < 24; ++b) rig.band (b, 0, 30.0f * std::pow (1.3f, (float) b), 0.0f, 1.0f);
        std::unique_ptr<juce::AudioProcessorEditor> ed (rig.p->createEditor());
        auto* ve = dynamic_cast<vc::Editor*> (ed.get());
        ve->showTable (true);
        ve->frame();
        auto* table = vc::find<BandTable> (*ed);
        juce::MouseWheelDetails w {};
        w.deltaY = -1.0f;
        for (int i = 0; i < 10; ++i) table->mouseWheelMove (vc::mouse (*table, { 100.0f, 100.0f }), w);
        for (int b = 3; b < 24; ++b) rig.set (vparams::bandId (b, "used"), 0.0f);
        ve->selectBand (-1);
        ve->frame();
        const auto first = vc::tableCell (*table, 0, 3);
        table->mouseDown (vc::mouse (*table, first));
        table->mouseUp (vc::mouse (*table, first));
        ve->frame();
        report ("VC", "band table: rows going away take the scroll with them (the first row is band 1)",
                vc::knobFor (*ed, rig.p->getAPVTS().getParameter (vparams::bandId (0, "freq"))) != nullptr);
    }

    {
        // AUTO threshold: one gesture on the threshold; edits made meanwhile stay their own undo steps
        Rig rig;
        rig.band (0, 0, 1000.0f, 0.0f, 1.0f);
        rig.band (1, 0, 4000.0f, 0.0f, 1.0f);
        rig.set (vparams::bandId (0, "dyn"), 1.0f);
        std::unique_ptr<juce::AudioProcessorEditor> ed (rig.p->createEditor());
        auto* ve = dynamic_cast<vc::Editor*> (ed.get());
        ve->selectBand (0);
        ve->frame();
        auto& um = rig.p->getUndoManager();
        um.clearUndoHistory();
        auto& apvts = rig.p->getAPVTS();
        auto* tp = apvts.getParameter (vparams::bandId (0, "thresh"));
        const float threshBefore = plain (rig, 0, "thresh");
        vc::Gestures gc (*tp);
        auto* autoKey = vc::findTitled<vctl::LedKey> (*ed, "AUTO");
        const auto tone = sine (rig.sr, 0.02, 1000.0, 0.5f);
        auto play = [&] (int frames) { for (int i = 0; i < frames; ++i) { rig.run (tone, tone); ve->frame(); } };
        auto edit = [] (juce::RangedAudioParameter* p, float v) { p->beginChangeGesture(); p->setValueNotifyingHost (p->convertTo0to1 (v)); p->endChangeGesture(); };
        autoKey->clicked();
        play (20);
        edit (apvts.getParameter (vparams::bandId (1, "gain")), 6.0f);
        edit (apvts.getParameter (vparams::ids::outGain), -4.0f);
        play (30);
        autoKey->clicked();
        const float learned = plain (rig, 0, "thresh");
        const int begins = gc.begins, ends = gc.ends;
        const auto top = um.getUndoDescription();
        rig.p->undo();
        report ("VC", "AUTO threshold: one gesture, its own undo step; other edits meanwhile stay apart",
                std::abs (learned - threshBefore) > 1.0f && begins == 1 && ends == 1 && top == "Change " + tp->getName (32)
                    && std::abs (plain (rig, 0, "thresh") - threshBefore) < 0.01f && std::abs (plain (rig, 1, "gain") - 6.0f) < 0.01f
                    && std::abs (apvts.getRawParameterValue (vparams::ids::outGain)->load() + 4.0f) < 0.01f,
                "learned " + juce::String (learned, 1) + " dB, " + juce::String (begins) + " begin / " + juce::String (ends) + " end, top step \"" + top + "\"");
    }

    {
        // AUTO lit, then the threshold edited by hand (the THRESH knob, the table): the learn ends first, so its
        // gesture never overlaps the other (the host and the undo history saw them nested: the learn's start was
        // lost from the history), and the hand-set value stays
        Rig rig;
        rig.band (0, 0, 1000.0f, 0.0f, 1.0f);
        rig.set (vparams::bandId (0, "dyn"), 1.0f);
        std::unique_ptr<juce::AudioProcessorEditor> ed (rig.p->createEditor());
        auto* ve = dynamic_cast<vc::Editor*> (ed.get());
        ve->showTable (true);
        ve->selectBand (0);
        ve->frame();
        auto& um = rig.p->getUndoManager();
        um.clearUndoHistory();
        auto* tp = rig.p->getAPVTS().getParameter (vparams::bandId (0, "thresh"));
        const float start = plain (rig, 0, "thresh");
        vc::HostTouch host (*rig.p, *tp);
        auto* autoKey = vc::findTitled<vctl::LedKey> (*ed, "AUTO");
        auto* knob = vc::knobFor (*ed, tp);
        auto* table = vc::find<BandTable> (*ed);
        const auto tone = sine (rig.sr, 0.02, 1000.0, 0.5f);
        auto play = [&] (int frames) { for (int i = 0; i < frames; ++i) { rig.run (tone, tone); ve->frame(); } };
        auto dragUp = [&] (juce::Component& c, juce::Point<float> at)
        {
            c.mouseDown (vc::mouse (c, at));
            for (int k = 1; k <= 5; ++k) c.mouseDrag (vc::mouse (c, at.translated (0.0f, -8.0f * (float) k), drag, 1, at));
            c.mouseUp (vc::mouse (c, at.translated (0.0f, -40.0f), {}, 1, at));
        };
        juce::StringArray seen;
        auto handEdit = [&] (juce::Component& c, juce::Point<float> at)
        {
            autoKey->clicked();
            play (40);
            const float learned = plain (rig, 0, "thresh");
            dragUp (c, at);
            const bool autoOff = ! autoKey->getToggleState();
            const float byHand = plain (rig, 0, "thresh");
            play (30);   // (a learn still running would move it again)
            seen.add (juce::String (learned, 1) + " -> " + juce::String (byHand, 1) + (autoOff ? "" : " AUTO STILL LIT"));
            return autoOff && std::abs (learned - start) > 1.0f && std::abs (byHand - learned) > 1.0f
                   && std::abs (plain (rig, 0, "thresh") - byHand) < 1.0e-3f;
        };
        const bool knobOk = handEdit (*knob, { (float) knob->getWidth() * 0.5f, 40.0f });
        const bool tableOk = handEdit (*table, vc::tableCell (*table, 0, 9));
        const auto names = vc::undoNames (um);
        const auto stepName = "Change " + tp->getName (32);
        bool namesOk = names.size() == 4;
        for (const auto& n : names) namesOk = namesOk && n == stepName;
        while (um.canUndo()) rig.p->undo();
        const float undone = plain (rig, 0, "thresh");
        report ("VC", "AUTO lit, THRESH set by hand (knob, table): the learn ends first, gestures apart, each its own step",
                knobOk && tableOk && host.maxOpen == 1 && host.begins == host.ends && host.untouched == 0 && namesOk && std::abs (undone - start) < 0.01f,
                "learned -> by hand: " + seen.joinIntoString (", ") + "; host " + juce::String (host.begins) + " begins, " + juce::String (host.maxOpen)
                    + " open at most, " + juce::String (host.untouched) + " untouched writes; " + juce::String (names.size()) + " steps; all undone "
                    + juce::String (undone, 1) + " (start " + juce::String (start, 1) + ")");
    }

    {
        // the SKETCH key follows the mode, also when Escape on the display leaves it
        Rig rig;
        std::unique_ptr<juce::AudioProcessorEditor> ed (rig.p->createEditor());
        auto* disp = vc::find<EqDisplay> (*ed);
        auto* key = vc::findTitled<vctl::LedKey> (*ed, "SKETCH");
        key->clicked();
        const bool on = disp->isSketchMode() && key->getToggleState();
        disp->keyPressed (juce::KeyPress (juce::KeyPress::escapeKey));
        const bool off = ! disp->isSketchMode() && ! key->getToggleState();
        key->clicked();
        report ("VC", "SKETCH key: Escape turns the key off with the mode; the next click turns sketch on",
                on && off && disp->isSketchMode() && key->getToggleState());
    }

    {
        // menus: the VERNIER look everywhere; the analyser menu opens at its key (200 %) and its ids are apart
        Rig rig;
        rig.band (0, 0, 1000.0f, 0.0f, 1.0f);
        std::unique_ptr<juce::AudioProcessorEditor> ed (rig.p->createEditor());
        auto* ve = dynamic_cast<vc::Editor*> (ed.get());
        ed->setSize (2 * vc::Editor::kDesignW, 2 * vc::Editor::kDesignH);
        ed->addToDesktop (0);
        ed->setVisible (true);
        ve->showTable (true);
        ve->showTool (ToolsPanel::Tool::match);
        ve->selectBand (0);
        ve->frame();
        vc::find<EqDisplay> (*ed)->grabKeyboardFocus();   // a menu closes itself while no VERNIER window has the focus
        vc::pump (200);
        juce::StringArray plainLook;
        auto check = [&] (const juce::String& name, const std::function<void()>& open)
        {
            open();
            vc::pump();
            auto* m = vc::menuWindow();
            if (m == nullptr || dynamic_cast<VernierLookAndFeel*> (&m->getLookAndFeel()) == nullptr) plainLook.add (name);
            juce::PopupMenu::dismissAllActiveMenus();
            vc::pump (50);
        };
        auto* settings = vc::findTitled<vctl::TextKey> (*ed, "...");
        auto* table = vc::find<BandTable> (*ed);
        check ("analyser", [&] { settings->onClick(); });
        check ("table cell", [&] { table->mouseDown (vc::mouse (*table, vc::tableCell (*table, 0, 2))); });
        std::vector<vctl::MenuKey*> keys;   // band shape / slope, preset, mode, match reference
        vc::findAll (*ed, keys);
        for (auto* k : keys) check (k->getName().isNotEmpty() ? k->getName() : juce::String ("preset"), [k] { k->clicked(); });
        std::vector<juce::Button*> buttons;
        vc::findAll (*vc::find<HeaderBar> (*ed), buttons);
        for (auto* b : buttons) if (b->getTitle() == "Menu") check ("main", [b] { b->onClick(); });

        settings->onClick();
        vc::pump();
        const auto keyArea = settings->getScreenBounds();
        const auto menuArea = vc::menuWindow() != nullptr ? vc::menuWindow()->getScreenBounds() : juce::Rectangle<int>();
        const bool atKey = menuArea.getX() <= keyArea.getRight() && menuArea.getRight() >= keyArea.getX()   // under (or over) the key
                           && (std::abs (menuArea.getY() - keyArea.getBottom()) < 8 || std::abs (menuArea.getBottom() - keyArea.getY()) < 8);
        juce::PopupMenu::dismissAllActiveMenus();
        vc::pump (50);

        // the analyser menu by keyboard: [Analyser range >] [Resonance markers] --- [Speed >] [Resolution >] [Tilt >] [Peak hold]
        auto choose = [&] (int downs, int subDowns)
        {
            settings->onClick();
            vc::pump();
            if (auto* m = vc::menuWindow())
            {
                for (int i = 0; i < downs; ++i) m->keyPressed (juce::KeyPress (juce::KeyPress::downKey));
                m->keyPressed (juce::KeyPress (juce::KeyPress::rightKey));
                if (auto* sub = vc::menuWindow(); sub != m && sub != nullptr)
                {
                    for (int i = 0; i < subDowns; ++i) sub->keyPressed (juce::KeyPress (juce::KeyPress::downKey));
                    sub->keyPressed (juce::KeyPress (juce::KeyPress::returnKey));
                }
            }
            vc::pump (50);
            juce::PopupMenu::dismissAllActiveMenus();
            vc::pump (50);
        };
        auto& hub = rig.p->getAnalysis();
        auto* disp = vc::find<EqDisplay> (*ed);
        choose (1, 2);   // Analyser range > 120 dB (its id read past the speed table)
        const float range = disp->getAnalyzerView().rangeDb;
        const double decayAfterRange = hub.getSettings().decayDbPerSec;
        choose (3, 3);   // Speed > Very fast
        const double decay = hub.getSettings().decayDbPerSec;
        // a session holding a garbage speed (as the overlapping ids saved) comes back at the default
        ed.reset();
        rig.p->setUiProperty ("aDecay", 7.3e-41);
        ed.reset (rig.p->createEditor());
        const double recovered = hub.getSettings().decayDbPerSec;
        auto bad = hub.getSettings();
        bad.decayDbPerSec = std::numeric_limits<double>::quiet_NaN();
        bad.fftOrder = 40;
        hub.setSettings (bad);
        const bool sane = std::isfinite (hub.getSettings().decayDbPerSec) && hub.getSettings().fftOrder <= vernier::dsp::SpectrumAnalyzer::kMaxOrder;
        report ("VC", "menus: every one in the VERNIER look (analyser, table, menu keys, preset, main, reference)", plainLook.isEmpty(),
                plainLook.isEmpty() ? juce::String (keys.size() + 3) + " menus" : "plain: " + plainLook.joinIntoString (", "));
        report ("VC", "analyser menu: opens at its key (200 %); range 120 dB and speed choices land; saved garbage recovers",
                atKey && std::abs (range - 120.0f) < 0.01f && std::abs (decayAfterRange - 30.0) < 1.0e-9 && std::abs (decay - 120.0) < 1.0e-9
                    && std::abs (recovered - 30.0) < 1.0e-9 && sane,
                "range " + juce::String (range, 0) + " dB, speed " + juce::String (decayAfterRange, 1) + " -> " + juce::String (decay, 1)
                    + " dB/s, recovered " + juce::String (recovered, 1) + (atKey ? "" : ", menu away from its key"));
    }

    {
        // UI state: the processor's own (saved and restored with the session), never written into the APVTS state
        Rig rig;
        {
            std::unique_ptr<juce::AudioProcessorEditor> ed (rig.p->createEditor());
            dynamic_cast<vc::Editor*> (ed.get())->showTable (true);
        }   // closing the editor saves its state
        const bool apart = ! rig.p->getAPVTS().state.getChildWithName ("UI").isValid();
        juce::MemoryBlock st;
        rig.p->getStateInformation (st);
        int uiChildren = 0;
        if (auto xml = juce::AudioProcessor::getXmlFromBinary (st.getData(), (int) st.getSize()))
            for (auto* c : xml->getChildIterator()) if (c->hasTagName ("UI")) ++uiChildren;
        Rig other;
        other.p->setStateInformation (st.getData(), (int) st.getSize());
        report ("VC", "UI state: saved and restored with the session, never written into the APVTS state",
                apart && uiChildren == 1 && (bool) other.p->getUiProperty ("table", false) && ! other.p->getAPVTS().state.getChildWithName ("UI").isValid());
    }
}

void vgDisplay()
{
    // the EQ display driven through its own mouse and key handlers, as JUCE calls them (a window only for the menu)
    using Mods = juce::ModifierKeys;
    // where the display draws a frequency and an EQ gain (its plot area and scale)
    struct Geo
    {
        explicit Geo (EqDisplay& d)
            : plot (d.getLocalBounds().toFloat().withTrimmedLeft (34.0f).withTrimmedRight (40.0f).withTrimmedBottom (18.0f).withTrimmedTop (6.0f)),
              range (d.getRangeDb()) {}
        float x (double hz) const { return plot.getX() + plot.getWidth() * (float) (std::log (hz / 10.0) / std::log (3000.0)); }
        float y (double db) const { return plot.getCentreY() - (float) (db / range) * (plot.getHeight() * 0.5f - 10.0f); }
        juce::Rectangle<float> plot;
        float range;
    };
    // an open editor on a rig, and the band parameters' plain values
    struct Open
    {
        explicit Open (Rig& r) : rig (r), ed (r.p->createEditor()), ve (dynamic_cast<VernierAudioProcessorEditor&> (*ed)) { ve.frame(); }
        float value (int b, const char* id) const { return rig.p->getAPVTS().getRawParameterValue (vparams::bandId (b, id))->load(); }
        juce::RangedAudioParameter& param (int b, const char* id) const { return *rig.p->getAPVTS().getParameter (vparams::bandId (b, id)); }
        int used() const { int n = 0; for (int b = 0; b < vparams::kNumBands; ++b) n += value (b, "used") > 0.5f ? 1 : 0; return n; }
        Rig& rig;
        std::unique_ptr<juce::AudioProcessorEditor> ed;
        VernierAudioProcessorEditor& ve;
    };
    const Mods left (Mods::leftButtonModifier), leftShift (Mods::leftButtonModifier | Mods::shiftModifier);

    // a node drag: one host gesture per parameter (Touch automation), Shift changes the rate without a jump
    {
        Rig rig;
        rig.band (0, 0, 1000.0f, 0.0f, 1.0f);
        Open e (rig);
        auto& d = *vc::find<EqDisplay> (*e.ed);
        const Geo g (d);
        vc::Gestures gf (e.param (0, "freq")), gg (e.param (0, "gain")), gq (e.param (0, "q"));
        auto& um = rig.p->getUndoManager();
        um.clearUndoHistory();
        const juce::Point<float> node { g.x (1000.0), g.y (0.0) };
        d.mouseDown (vc::mouse (d, node));
        for (int k = 1; k <= 10; ++k) d.mouseDrag (vc::mouse (d, node + juce::Point<float> (10.0f * (float) k, 0.0f), left));
        const float f1 = e.value (0, "freq");
        d.mouseDrag (vc::mouse (d, node + juce::Point<float> (101.0f, 0.0f), leftShift));   // Shift pressed: 1 px at a tenth
        const float f2 = e.value (0, "freq");
        d.mouseDrag (vc::mouse (d, node + juce::Point<float> (111.0f, 0.0f), left));        // released: 10 px at full rate
        const float f3 = e.value (0, "freq");
        const bool openWhileDragging = gf.begins == 1 && gf.ends == 0;
        d.mouseUp (vc::mouse (d, node + juce::Point<float> (111.0f, 0.0f)));
        // (a level drag moves the frequency only: gain and Q are not touched)
        const bool oneGesture = openWhileDragging && gf.begins == 1 && gf.ends == 1 && gg.begins + gg.ends + gq.begins + gq.ends == 0;
        report ("VG", "a node drag is one host gesture per parameter it moves", oneGesture,
                "freq " + juce::String (gf.begins) + " begin / " + juce::String (gf.ends) + " end over 12 moves; gain "
                    + juce::String (gg.begins) + "/" + juce::String (gg.ends) + ", Q " + juce::String (gq.begins) + "/" + juce::String (gq.ends));
        const double pxOct = std::log2 (3000.0) / (double) g.plot.getWidth();   // octaves per pixel at full rate
        const double fineOct = std::log2 ((double) f2 / f1), coarseOct = std::log2 ((double) f3 / f2);
        report ("VG", "Shift pressed / released mid-drag: no jump, new rate from there",
                std::abs (fineOct - 0.1 * pxOct) < 0.05 * pxOct && std::abs (coarseOct - 10.0 * pxOct) < 0.5 * pxOct,
                juce::String (f1, 1) + " -> " + juce::String (f2, 1) + " -> " + juce::String (f3, 1) + " Hz");
        const int steps = vc::undoSteps (um);
        report ("VG", "a node drag is one undo step", steps == 1 && um.getUndoDescription() == "Move band 1",
                juce::String (steps) + " (\"" + um.getUndoDescription() + "\")");
    }

    // which lanes a drag touches: only those it moves, each in one gesture that all its writes fall inside (Touch /
    // Latch automation overwrites a touched lane for as long as it is touched: Q under a bell's frequency / gain
    // drag was flattened). A bell dragged up and right: frequency and gain; with Alt: frequency and Q; a low cut:
    // frequency and Q (its gain is unused)
    {
        Rig rig;
        rig.band (0, 0, 1000.0f, 3.0f, 1.0f);    // bell
        rig.band (1, 3, 60.0f, 0.0f, 0.7071f);   // low cut, 12 dB/oct: its node sits at -3 dB
        Open e (rig);
        auto& d = *vc::find<EqDisplay> (*e.ed);
        const Geo g (d);
        auto lanes = [&] (int b, juce::Point<float> node, Mods held)
        {
            vc::HostTouch hf (*rig.p, e.param (b, "freq")), hg (*rig.p, e.param (b, "gain")), hq (*rig.p, e.param (b, "q"));
            d.mouseDown (vc::mouse (d, node, held));
            for (int k = 1; k <= 10; ++k)
                d.mouseDrag (vc::mouse (d, node + juce::Point<float> (5.0f * (float) k, -2.0f * (float) k), held, 1, node));
            d.mouseUp (vc::mouse (d, node + juce::Point<float> (50.0f, -20.0f), held.withoutMouseButtons(), 1, node));
            return hf.lane() + hg.lane() + hq.lane();   // frequency, gain, Q
        };
        const auto bell = lanes (0, { g.x (1000.0), g.y (3.0) }, left);
        const auto bellAlt = lanes (0, { g.x (e.value (0, "freq")), g.y (e.value (0, "gain")) }, Mods (Mods::leftButtonModifier | Mods::altModifier));
        const auto cut = lanes (1, { g.x (60.0), g.y (-3.0) }, left);
        report ("VG", "a drag touches only what it moves (bell: freq + gain; Alt: freq + Q; low cut: freq + Q)",
                bell == "TT-" && bellAlt == "T-T" && cut == "T-T",
                "freq / gain / Q: bell " + bell + ", bell with Alt " + bellAlt + ", low cut " + cut + " (T touched once, - untouched)");
    }

    // the editor closed mid-drag: the gestures and the undo step end with it, and undo goes on recording
    {
        Rig rig;
        rig.band (0, 0, 1000.0f, 0.0f, 1.0f);
        auto& um = rig.p->getUndoManager();
        um.clearUndoHistory();
        vc::Gestures gf (*rig.p->getAPVTS().getParameter (vparams::bandId (0, "freq")));
        {
            Open e (rig);
            auto& d = *vc::find<EqDisplay> (*e.ed);
            const Geo g (d);
            d.mouseDown (vc::mouse (d, { g.x (1000.0), g.y (0.0) }));
            d.mouseDrag (vc::mouse (d, { g.x (1000.0) + 30.0f, g.y (0.0) }, left));
        }
        const auto gestures = juce::String (gf.begins) + "/" + juce::String (gf.ends);   // (before undo / redo add their own)
        const int closedSteps = vc::undoSteps (um);
        Open e (rig);
        auto& gain = e.param (0, "gain");
        gain.beginChangeGesture();
        gain.setValueNotifyingHost (gain.convertTo0to1 (3.0f));
        gain.endChangeGesture();
        const int laterSteps = vc::undoSteps (um);
        report ("VG", "editor closed mid-drag: gesture and undo step end, undo records on", gestures == "1/1" && closedSteps == 1 && laterSteps == 2,
                "gestures " + gestures + ", steps " + juce::String (closedSteps) + " then " + juce::String (laterSteps));
    }

    // wheel turns and arrow presses in a run are one undo step; the wheel over empty space changes nothing
    {
        Rig rig;
        rig.band (0, 0, 1000.0f, 0.0f, 1.0f);
        Open e (rig);
        auto& d = *vc::find<EqDisplay> (*e.ed);
        const Geo g (d);
        auto& um = rig.p->getUndoManager();
        um.clearUndoHistory();
        juce::MouseWheelDetails w {};
        w.deltaY = 0.05f;
        for (int k = 0; k < 20; ++k) d.mouseWheelMove (vc::mouse (d, { g.x (1000.0), g.y (0.0) }), w);
        vc::pump (600);
        const float q = e.value (0, "q");
        const int wheelSteps = vc::undoSteps (um);
        const auto wheelName = um.getUndoDescription();
        um.clearUndoHistory();
        e.ve.selectBand (0);
        for (int k = 0; k < 5; ++k) d.mouseWheelMove (vc::mouse (d, { g.x (100.0), g.y (-8.0) }), w);
        vc::pump (600);
        const bool emptyIgnored = std::abs (e.value (0, "q") - q) < 1.0e-6f && ! um.canUndo();
        for (int k = 0; k < 10; ++k) d.keyPressed (juce::KeyPress (juce::KeyPress::upKey));
        vc::pump (600);
        const int keySteps = vc::undoSteps (um);
        report ("VG", "a run of wheel turns / arrow presses is one undo step",
                wheelSteps == 1 && wheelName == "Change Band 1 Q" && std::abs (q - 2.0f) < 0.01f && keySteps == 1
                    && um.getUndoDescription() == "Nudge band 1" && std::abs (e.value (0, "gain") - 5.0f) < 0.01f,
                juce::String (wheelSteps) + " (\"" + wheelName + "\", Q " + juce::String (q, 2) + "), " + juce::String (keySteps) + " (\""
                    + um.getUndoDescription() + "\", " + juce::String (e.value (0, "gain"), 2) + " dB)");
        report ("VG", "the wheel over empty space changes nothing", emptyIgnored);
    }

    // arrow presses, then straight on to an edit elsewhere (a Q knob drag outlasting the run's 400 ms, the knob's
    // wheel, a table drag), then arrows again: each edit is its own undo step and undo walks back through them (the
    // run's step was held open and took in the other edits: one Undo reset Q with the gain, and the part of a knob
    // drag after the step closed was never recorded)
    {
        Rig rig;
        rig.band (0, 0, 1000.0f, 0.0f, 1.0f);
        Open e (rig);
        e.ve.showTable (true);
        e.ve.selectBand (0);
        e.ve.frame();
        auto& d = *vc::find<EqDisplay> (*e.ed);
        auto* table = vc::find<BandTable> (*e.ed);
        auto* qKnob = vc::knobFor (*e.ed, &e.param (0, "q"));
        auto& um = rig.p->getUndoManager();
        um.clearUndoHistory();
        auto up = [&] { d.keyPressed (juce::KeyPress (juce::KeyPress::upKey)); };
        auto now = [&] { return juce::String (e.value (0, "freq"), 1) + " Hz " + juce::String (e.value (0, "gain"), 2) + " dB Q " + juce::String (e.value (0, "q"), 3); };
        const auto start = now();

        up(); up();
        const juce::Point<float> kc { (float) qKnob->getWidth() * 0.5f, 40.0f };
        qKnob->mouseDown (vc::mouse (*qKnob, kc));
        for (int k = 1; k <= 8; ++k) { qKnob->mouseDrag (vc::mouse (*qKnob, kc.translated (0.0f, -6.0f * (float) k), left, 1, kc)); vc::pump (100); }
        qKnob->mouseUp (vc::mouse (*qKnob, kc.translated (0.0f, -48.0f), {}, 1, kc));
        const float qDragged = e.value (0, "q");
        rig.p->undo();
        const bool undoneApart = std::abs (e.value (0, "q") - 1.0f) < 1.0e-3f && std::abs (e.value (0, "gain") - 1.0f) < 0.01f;
        rig.p->redo();
        const bool redoneWhole = std::abs (e.value (0, "q") - qDragged) < 1.0e-3f;
        vc::pump (600);

        juce::MouseWheelDetails w {};
        w.deltaY = 0.05f;
        up();
        for (int k = 0; k < 3; ++k) qKnob->mouseWheelMove (vc::mouse (*qKnob, kc), w);
        qKnob->mouseExit (vc::mouse (*qKnob, kc.translated (0.0f, -200.0f)));   // back to the display
        up();
        vc::pump (600);

        up();
        const auto cell = vc::tableCell (*table, 0, 3);   // band 1's FREQ
        table->mouseDown (vc::mouse (*table, cell));
        table->mouseDrag (vc::mouse (*table, cell.translated (0.0f, -20.0f), left, 1, cell));
        table->mouseUp (vc::mouse (*table, cell.translated (0.0f, -20.0f), {}, 1, cell));
        up();
        vc::pump (600);
        const auto end = now();

        const auto nudge = juce::String ("Nudge band 1"), changeQ = "Change " + e.param (0, "q").getName (32),
                   changeF = "Change " + e.param (0, "freq").getName (32);
        const juce::StringArray want { nudge, changeF, nudge, nudge, changeQ, nudge, changeQ, nudge };
        juce::StringArray names;
        while (um.canUndo()) { names.add (um.getUndoDescription()); rig.p->undo(); }
        const auto undone = now();
        while (um.canRedo()) rig.p->redo();
        report ("VG", "arrows, then a knob / table edit within the run: separate undo steps, in order",
                undoneApart && redoneWhole && names == want && undone == start && now() == end,
                juce::String (names.size()) + " steps, newest first: " + names.joinIntoString (", ") + "; all undone: " + undone + " (start " + start + ")"
                    + (undoneApart ? "" : "; ONE UNDO TOOK MORE THAN THE KNOB DRAG") + (redoneWhole ? "" : "; REDO LOST PART OF THE DRAG"));
    }

    // a knob's run of wheel steps ends when the mouse leaves it: a node drag on the same parameter right after is the
    // only gesture open while it moves (the run's gesture stayed open and its 400 ms timer ended the host's touch in
    // the middle of the drag); a run of key steps ends when the knob loses the focus
    {
        Rig rig;
        rig.band (0, 0, 1000.0f, 0.0f, 1.0f);
        Open e (rig);
        e.ve.selectBand (0);
        e.ve.frame();
        auto& d = *vc::find<EqDisplay> (*e.ed);
        const Geo g (d);
        auto& fp = e.param (0, "freq");
        auto* k = vc::knobFor (*e.ed, &fp);
        vc::HostTouch host (*rig.p, fp);
        juce::MouseWheelDetails w {};
        w.deltaY = 0.05f;
        for (int i = 0; i < 3; ++i) k->mouseWheelMove (vc::mouse (*k, { 20.0f, 40.0f }), w);
        k->mouseExit (vc::mouse (*k, { 20.0f, -200.0f }));
        const bool wheelClosed = host.begins == 1 && host.ends == 1;
        e.ve.frame();
        const juce::Point<float> node { g.x (e.value (0, "freq")), g.y (0.0) };
        const int untouchedBefore = host.untouched, valuesBefore = host.values;
        d.mouseDown (vc::mouse (d, node));
        for (int i = 1; i <= 8; ++i) { d.mouseDrag (vc::mouse (d, node + juce::Point<float> (6.0f * (float) i, 0.0f), left, 1, node)); vc::pump (100); }
        d.mouseUp (vc::mouse (d, node + juce::Point<float> (48.0f, 0.0f), {}, 1, node));
        vc::pump (600);
        const int dragValues = host.values - valuesBefore, dragUntouched = host.untouched - untouchedBefore;
        for (int i = 0; i < 3; ++i) k->keyPressed (juce::KeyPress (juce::KeyPress::upKey));
        const bool keysOpen = host.open == 1;
        k->focusLost (juce::Component::focusChangedByMouseClick);
        const bool keysClosed = host.open == 0 && host.begins == 3 && host.ends == 3;
        report ("VG", "knob wheel run, then a node drag on the same parameter: never two gestures at once",
                wheelClosed && dragValues >= 8 && dragUntouched == 0 && host.maxOpen == 1 && keysOpen && keysClosed,
                juce::String (host.begins) + " begins / " + juce::String (host.ends) + " ends, " + juce::String (host.maxOpen) + " open at most; "
                    + juce::String (dragUntouched) + " of the drag's " + juce::String (dragValues) + " values untouched"
                    + (keysClosed ? "" : "; key steps still open after the focus went"));
    }

    // a solo ends with its band whenever the band's slot is reset, also when the same edit refills it at once
    // (sketch, EQ match) or a new band goes into a soloed free slot: the new band is not auditioned unasked
    {
        Rig rig;
        rig.band (0, 0, 300.0f, 6.0f, 1.0f);
        rig.band (1, 0, 3000.0f, -3.0f, 1.0f);
        Open e (rig);
        auto& d = *vc::find<EqDisplay> (*e.ed);
        const Geo g (d);
        rig.p->setSoloBand (1);
        d.setSketchMode (true);
        const juce::Point<float> p0 { g.x (800.0), g.y (4.0) };
        d.mouseDown (vc::mouse (d, p0));
        for (int k = 1; k <= 30; ++k) d.mouseDrag (vc::mouse (d, p0 + juce::Point<float> (4.0f * (float) k, 0.0f), left, 1, p0));
        d.mouseUp (vc::mouse (d, p0 + juce::Point<float> (120.0f, 0.0f), {}, 1, p0));
        e.ve.frame();
        const bool refilled = e.value (1, "used") > 0.5f && std::abs (e.value (1, "freq") - 3000.0f) > 1.0f;
        const int afterSketch = rig.p->getSoloBand();
        BandModel model (*rig.p);   // EQ match resets every band and refills from the first slot, as the sketch does
        rig.p->setSoloBand (0);
        model.resetBand (1);
        const int otherReset = rig.p->getSoloBand();
        model.resetBand (0);
        const int ownReset = rig.p->getSoloBand();
        for (int b = 0; b < vparams::kNumBands; ++b) model.resetBand (b);
        rig.p->setSoloBand (0);   // a solo left on a free slot (a band gone without the display seeing it)
        const int added = model.addBand (BandModel::Shape::bell, 500.0f, 3.0f);
        const int afterAdd = rig.p->getSoloBand();
        report ("VG", "solo ends with its band: sketch / EQ match refilling the slot, a new band in a soloed slot",
                refilled && afterSketch == -1 && otherReset == 0 && ownReset == -1 && added == 0 && afterAdd == -1,
                "after sketch " + juce::String (afterSketch) + (refilled ? " (slot refilled)" : " (slot NOT refilled)") + ", reset another / its own "
                    + juce::String (otherReset) + " / " + juce::String (ownReset) + ", added to slot " + juce::String (added) + ": " + juce::String (afterAdd));
    }

    // a negative gain scale: drags, double-click and Up follow the shown (turned over) curve
    {
        Rig rig;
        rig.set (vparams::ids::gainScale, -100.0f);
        rig.band (0, 0, 1000.0f, 6.0f, 1.0f);   // shown at -6 dB
        Open e (rig);
        auto& d = *vc::find<EqDisplay> (*e.ed);
        const Geo g (d);
        const juce::Point<float> node { g.x (1000.0), g.y (-6.0) };
        d.mouseDown (vc::mouse (d, node));
        d.mouseDrag (vc::mouse (d, node + juce::Point<float> (0.0f, -50.0f), left));
        d.mouseUp (vc::mouse (d, node + juce::Point<float> (0.0f, -50.0f)));
        const float dragged = -e.value (0, "gain");
        const float expected = -6.0f + 50.0f / (g.plot.getHeight() * 0.5f - 10.0f) * g.range;
        d.keyPressed (juce::KeyPress (juce::KeyPress::upKey));
        d.keyPressed (juce::KeyPress (juce::KeyPress::upKey));
        const float nudged = -e.value (0, "gain");
        d.mouseDoubleClick (vc::mouse (d, { g.x (200.0), g.y (6.0) }, {}, 2));
        const float added = -e.value (1, "gain");
        report ("VG", "negative gain scale: drag, Up and double-click follow the mouse",
                std::abs (dragged - expected) < 0.1f && std::abs (nudged - (dragged + 1.0f)) < 0.01f && std::abs (added - 6.0f) < 0.1f,
                "shown: dragged up to " + juce::String (dragged, 2) + " dB (" + juce::String (expected, 2) + "), Up x2 " + juce::String (nudged, 2)
                    + ", added at +6: " + juce::String (added, 2));
    }

    // a band that goes away (here: undo) leaves the selection and the solo
    {
        Rig rig;
        Open e (rig);
        auto& d = *vc::find<EqDisplay> (*e.ed);
        const Geo g (d);
        d.mouseDoubleClick (vc::mouse (d, { g.x (500.0), g.y (4.0) }, {}, 2));   // adds band 1, selected
        e.ve.frame();
        rig.p->setSoloBand (0);
        rig.p->undo();
        e.ve.frame();
        const float freq = e.value (0, "freq");
        d.keyPressed (juce::KeyPress (juce::KeyPress::rightKey));
        report ("VG", "a band undone away: deselected (keys leave it alone), solo off",
                e.value (0, "used") < 0.5f && std::abs (e.value (0, "freq") - freq) < 1.0e-3f && rig.p->getSoloBand() == -1,
                "solo " + juce::String (rig.p->getSoloBand()));
    }

    // resonance markers: a click cuts once; the marker hides while the cut is there; a double-click is one cut
    {
        Rig rig;
        Open e (rig);
        auto& d = *vc::find<EqDisplay> (*e.ed);
        const Geo g (d);
        juce::Random rnd (11);
        double ph1 = 0.0, ph2 = 0.0;
        auto feed = [&] (int blocks)
        {
            Vec l ((size_t) rig.block);
            for (int blk = 0; blk < blocks; ++blk)
            {
                for (auto& v : l)
                {
                    ph1 += 2.0 * juce::MathConstants<double>::pi * 3150.0 / rig.sr;
                    ph2 += 2.0 * juce::MathConstants<double>::pi * 110.0 / rig.sr;
                    v = (float) (0.1 * std::sin (ph1) + 0.2 * std::sin (ph2)) + (rnd.nextFloat() * 2.0f - 1.0f) * 0.05f;
                }
                rig.run (l, l);
                if (blk % 2 == 1) e.ve.frame();
            }
        };
        feed (200);
        auto onMarker = [&] (juce::Point<float> p) { d.mouseMove (vc::mouse (d, p)); return d.getTooltip().startsWith ("Resonance at"); };
        juce::Point<float> marker { -1.0f, -1.0f };
        for (float y = g.plot.getY(); y < g.plot.getBottom() && marker.x < 0.0f; y += 6.0f)
            for (float x = g.plot.getX(); x < g.plot.getRight(); x += 6.0f)
                if (onMarker ({ x, y })) { marker = { x, y }; break; }
        if (marker.x < 0.0f)
            report ("VG", "resonance markers: one cut per marker", false, "no marker found");
        else
        {
            d.mouseDown (vc::mouse (d, marker));
            d.mouseUp (vc::mouse (d, marker));
            const int afterClick = e.used();
            d.mouseDown (vc::mouse (d, marker, {}, 2));   // the second click of a double-click
            d.mouseUp (vc::mouse (d, marker, {}, 2));
            d.mouseDoubleClick (vc::mouse (d, marker, {}, 2));
            const int afterDouble = e.used();
            feed (4);
            const bool hidden = ! onMarker (marker);
            d.mouseDown (vc::mouse (d, marker));
            d.mouseUp (vc::mouse (d, marker));
            const int afterAgain = e.used();
            rig.p->undo();
            feed (4);
            const bool back = onMarker (marker);
            report ("VG", "resonance markers: one cut per marker, hidden while cut",
                    afterClick == 1 && afterDouble == 1 && hidden && afterAgain == 1 && back,
                    "bands after click / double-click / click again: " + juce::String (afterClick) + " / " + juce::String (afterDouble) + " / "
                        + juce::String (afterAgain) + (hidden ? ", hidden" : ", STILL SHOWN") + (back ? ", back after undo" : ", not back after undo"));
        }
    }

    // sketch: only the enabled static stereo bands are refitted, in the gain scale's terms; Escape mid-stroke
    // leaves sketch mode and applies nothing; a fit of nothing leaves every band
    {
        Rig rig;
        rig.set (vparams::ids::gainScale, 50.0f);
        rig.band (0, 0, 300.0f, 6.0f, 1.0f);               // stereo bell: refitted
        rig.band (1, 3, 80.0f, 0.0f, 0.7071f, 6, 4);       // side low cut
        rig.band (2, 0, 5000.0f, -4.0f, 2.0f);             // dynamic bell
        rig.set (vparams::bandId (2, "dyn"), 1.0f);
        rig.band (3, 0, 2000.0f, -5.0f, 1.0f);             // disabled bell
        rig.set (vparams::bandId (3, "on"), 0.0f);
        Open e (rig);
        auto& d = *vc::find<EqDisplay> (*e.ed);
        const Geo g (d);
        auto kept = [&]   // bands 2 - 4, as they are
        {
            juce::String s;
            for (int b = 1; b <= 3; ++b)
                if (e.value (b, "used") > 0.5f)
                    s << b << ":" << e.value (b, "shape") << "/" << e.value (b, "freq") << "/" << e.value (b, "gain") << "/" << e.value (b, "place")
                      << "/" << e.value (b, "dyn") << "/" << e.value (b, "on") << " ";
            return s;
        };
        const auto keptBefore = kept();
        const double probe[] = { 300.0, 1200.0 };
        double before[2] {}, after[2] {};
        d.currentCurve (probe, 2, before);
        int changes = 0;
        bool active = false;
        const auto toolbarHook = d.onSketchModeChanged;
        d.onSketchModeChanged = [&] (bool a) { active = a; ++changes; if (toolbarHook) toolbarHook (a); };
        auto& um = rig.p->getUndoManager();
        um.clearUndoHistory();
        auto stroke = [&] (double db, bool release)
        {
            const juce::Point<float> p0 { g.x (800.0), g.y (db) };
            d.mouseDown (vc::mouse (d, p0));
            for (float x = p0.x; x <= g.x (1600.0); x += 3.0f) d.mouseDrag (vc::mouse (d, { x, p0.y }, left));
            if (release) d.mouseUp (vc::mouse (d, { g.x (1600.0), p0.y }));
        };
        d.setSketchMode (true);
        stroke (2.0, true);
        e.ve.frame();
        d.currentCurve (probe, 2, after);
        const int steps = vc::undoSteps (um);
        report ("VG", "sketch keeps L/R/M/S, dynamic and disabled bands",
                kept() == keptBefore && steps == 1 && um.getUndoDescription() == "Sketch", keptBefore.isEmpty() ? juce::String ("none before") : kept());
        report ("VG", "sketch at 50 % gain scale draws what was drawn",
                std::abs (after[0] - before[0]) < 0.5 && std::abs (after[1] - 2.0) < 0.5 && ! d.isSketchMode() && ! active,
                "300 Hz " + juce::String (before[0], 2) + " -> " + juce::String (after[0], 2) + " dB, 1.2 kHz (drawn +2) " + juce::String (after[1], 2) + " dB");

        um.clearUndoHistory();
        d.setSketchMode (true);
        const int changesBefore = changes;
        stroke (6.0, false);
        d.keyPressed (juce::KeyPress (juce::KeyPress::escapeKey));
        const bool offAtEscape = ! d.isSketchMode() && ! active && changes == changesBefore + 1;
        d.mouseUp (vc::mouse (d, { g.x (1600.0), g.y (6.0) }));
        report ("VG", "Escape mid-stroke leaves sketch mode (key told) and applies nothing", offAtEscape && ! um.canUndo());
        d.onSketchModeChanged = toolbarHook;

        // no band in the stereo sum and a stroke along the flat curve: nothing to fit, nothing is reset
        for (int b = 0; b < vparams::kNumBands; ++b)
            if (b != 1 && b != 3) rig.set (vparams::bandId (b, "used"), 0.0f);
        e.ve.frame();
        const auto keptFlat = kept();
        d.setSketchMode (true);
        stroke (0.0, true);
        report ("VG", "a sketch that fits no band resets nothing", kept() == keptFlat && e.used() == 2, keptFlat);
    }

    // the band menu opens at the node at any editor scale, in VERNIER's look
    {
        Rig rig;
        rig.band (0, 0, 200.0f, 0.0f, 1.0f);
        Open e (rig);
        e.ed->setSize (3 * VernierAudioProcessorEditor::kDesignW / 2, 3 * VernierAudioProcessorEditor::kDesignH / 2);   // 150 %
        e.ed->addToDesktop (0);
        e.ed->setVisible (true);
        e.ve.frame();
        vc::pump();
        auto& d = *vc::find<EqDisplay> (*e.ed);
        const Geo g (d);
        const juce::Point<float> node { g.x (200.0), g.y (0.0) };
        d.mouseDown (vc::mouse (d, node, Mods (Mods::rightButtonModifier)));
        vc::pump();
        const auto at = d.localPointToGlobal (node);
        const auto* menu = vc::menuWindow();
        const bool atNode = menu != nullptr && menu->getScreenPosition().toFloat().getDistanceFrom (at) < 8.0f;
        report ("VG", "band menu: at the node at 150 %, in VERNIER's look",
                atNode && dynamic_cast<const VernierLookAndFeel*> (&menu->getLookAndFeel()) != nullptr,
                "node at " + at.toInt().toString() + ", menu at " + (menu != nullptr ? menu->getScreenPosition().toString() : juce::String ("none")));
        juce::PopupMenu::dismissAllActiveMenus();
        vc::pump (50);
        e.ed->removeFromDesktop();
    }
}
}

//==============================================================================
int main (int argc, char** argv)
{
    vc::createWindowManagerAtoms();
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
                      { "V6", v6Dynamics }, { "V7", v7State }, { "V8", v8Robustness }, { "V9", v9Editor }, { "VC", vcEditorControls }, { "VG", vgDisplay },
                      { "VD", vdDiag }, { "VE", veDiag } };   // (VD / VE only on request)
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
