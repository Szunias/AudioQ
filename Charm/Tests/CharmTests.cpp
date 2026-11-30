/*
    CHARM processor test suite: measured, not just "does it run".

      P1  transparency at MAGIC 0 (every flavour)                P9  CPU per flavour (MAGIC 1, 48 kHz / 512)
      P2  every flavour x MAGIC x TONE: finite, bounded, no DC    P10 no heap allocation in processBlock
      P3  loudness match (auto gain) per flavour                  P11 state round trip, presets, undo
      P4  tempo sync: echo lands on the beat division             P12 Listen assistant end to end (+ undo)
      P5  THROW sends a phrase and the tail rings out             P13 sample rates 44.1 .. 192 kHz
      P6  bypass: exact when bypassed, click-free crossfade       P14 automation torture (sweeps + flavour hops)
      P7  mono -> mono, mono -> stereo layouts                    P15 editor renders + paint time (snapshots)
      P8  Mix-Ready ducking reduces wet under the dry signal

    Usage: CharmTests [--quick] [filter]
*/

#include "PluginProcessor.h"
#include "PluginEditor.h"
#include "CharmSignals.h"
#include <atomic>
#include <cstdio>
#include <new>
#include <typeinfo>

//==============================================================================
namespace alloc
{
    thread_local bool watching = false;
    std::atomic<long> count { 0 };
}
#if defined (__GNUC__) && ! defined (__clang__)
 #pragma GCC diagnostic ignored "-Wmismatched-new-delete"   // replacement new/delete pair malloc/free on purpose
#endif
void* operator new (std::size_t n)
{
    if (alloc::watching) alloc::count.fetch_add (1);
    if (void* p = std::malloc (n == 0 ? 1 : n)) return p;
    throw std::bad_alloc();
}
void* operator new[] (std::size_t n)
{
    if (alloc::watching) alloc::count.fetch_add (1);
    if (void* p = std::malloc (n == 0 ? 1 : n)) return p;
    throw std::bad_alloc();
}
void operator delete (void* p) noexcept                { std::free (p); }
void operator delete[] (void* p) noexcept              { std::free (p); }
void operator delete (void* p, std::size_t) noexcept   { std::free (p); }
void operator delete[] (void* p, std::size_t) noexcept { std::free (p); }

//==============================================================================
namespace
{
using sig::Vec;
int failures = 0, passes = 0;
bool quick = false;

void report (const char* test, const juce::String& what, bool ok, const juce::String& detail = {})
{
    (ok ? passes : failures)++;
    std::printf ("  [%s] %-4s %-60s %s\n", ok ? "PASS" : "FAIL", test, what.toRawUTF8(), detail.toRawUTF8());
    std::fflush (stdout);
}

double dbOf (double x) { return 20.0 * std::log10 (std::max (x, 1.0e-30)); }
double rms (const Vec& v, size_t a = 0, size_t b = (size_t) -1)
{
    b = std::min (b, v.size());
    double e = 0; for (size_t i = a; i < b; ++i) e += (double) v[i] * v[i];
    return b > a ? std::sqrt (e / (double) (b - a)) : 0.0;
}
double peak (const Vec& v) { double p = 0; for (auto x : v) p = std::max (p, (double) std::abs (x)); return p; }
bool finite (const Vec& v) { for (auto x : v) if (! std::isfinite (x)) return false; return true; }

struct PlayHead : juce::AudioPlayHead
{
    double bpm = 120.0, ppq = 0.0;
    bool playing = true, hasTempo = true;
    juce::Optional<PositionInfo> getPosition() const override
    {
        PositionInfo p;
        if (hasTempo) p.setBpm (bpm);
        p.setIsPlaying (playing);
        p.setPpqPosition (ppq);
        return p;
    }
};

struct Rig
{
    std::unique_ptr<CharmAudioProcessor> p;
    PlayHead head;
    double sr;
    int block;

    Rig (double sampleRate = 48000.0, int blockSize = 512, int inCh = 2, int outCh = 2, bool withHead = true)
        : p (std::make_unique<CharmAudioProcessor>()), sr (sampleRate), block (blockSize)
    {
        juce::AudioProcessor::BusesLayout l;
        l.inputBuses.add (inCh == 1 ? juce::AudioChannelSet::mono() : juce::AudioChannelSet::stereo());
        l.outputBuses.add (outCh == 1 ? juce::AudioChannelSet::mono() : juce::AudioChannelSet::stereo());
        p->setBusesLayout (l);
        if (withHead) p->setPlayHead (&head);
        p->setRateAndBufferSizeDetails (sr, block);
        p->prepareToPlay (sr, block);
    }
    ~Rig() { p->releaseResources(); }

    void set (const char* id, float plain)
    {
        auto* param = p->getAPVTS().getParameter (id);
        param->setValueNotifyingHost (param->convertTo0to1 (plain));
    }

    /** Runs stereo (or mono) material through the processor; returns the output channels. */
    std::vector<Vec> run (const Vec& left, const Vec& right, int blockSize = 0)
    {
        if (blockSize <= 0) blockSize = block;
        const int outCh = p->getTotalNumOutputChannels();
        const int inCh = p->getTotalNumInputChannels();
        std::vector<Vec> out ((size_t) outCh, Vec (left.size(), 0.0f));
        juce::AudioBuffer<float> io (std::max (inCh, outCh), blockSize);
        juce::MidiBuffer midi;
        for (size_t pos = 0; pos < left.size(); pos += (size_t) blockSize)
        {
            const int n = (int) std::min ((size_t) blockSize, left.size() - pos);
            io.setSize (io.getNumChannels(), n, false, false, true);
            io.clear();
            io.copyFrom (0, 0, left.data() + pos, n);
            if (inCh > 1) io.copyFrom (1, 0, right.data() + pos, n);
            p->processBlock (io, midi);
            for (int c = 0; c < outCh; ++c)
                std::copy (io.getReadPointer (c), io.getReadPointer (c) + n, out[(size_t) c].begin() + (long) pos);
            head.ppq += (double) n / sr * head.bpm / 60.0;
        }
        return out;
    }
};

Vec noiseVec (double sr, double seconds, float amp, uint32_t seed)
{
    Vec v ((size_t) (sr * seconds));
    sig::Rng r (seed);
    for (auto& x : v) x = amp * r.uni();
    return v;
}

//==============================================================================
void p1Transparency()
{
    const double sr = 48000.0;
    const auto in = sig::fullMix (sr, 2.0);
    for (int f = 0; f < charm::numFlavours; ++f)
    {
        Rig rig (sr);
        rig.set (ParamIDs::flavour, (float) f);
        rig.set (ParamIDs::magic, 0.0f);
        auto out = rig.run (in, in);
        double err = 0;
        for (size_t i = 0; i < in.size(); ++i) err = std::max (err, (double) std::abs (out[0][i] - in[i]));
        report ("P1", juce::String ("MAGIC 0 is transparent: ") + charm::flavourName (f), dbOf (err) < -90.0,
                "max deviation " + juce::String (dbOf (err), 1) + " dBFS");
    }
}

void p2Grid()
{
    const double sr = 48000.0;
    const auto in = sig::fullMix (sr, quick ? 1.5 : 3.0);
    int bad = 0, runs = 0;
    double worstPeak = 0, worstDc = 0;
    for (int f = 0; f < charm::numFlavours; ++f)
        for (float m : { 0.25f, 0.5f, 0.75f, 1.0f })
            for (float t : { -1.0f, 0.0f, 1.0f })
            {
                Rig rig (sr);
                rig.set (ParamIDs::flavour, (float) f);
                rig.set (ParamIDs::magic, m);
                rig.set (ParamIDs::tone, t);
                auto out = rig.run (in, in);
                double dc = 0; for (auto x : out[0]) dc += x; dc /= (double) out[0].size();
                const double pk = std::max (peak (out[0]), peak (out[1]));
                worstPeak = std::max (worstPeak, pk);
                worstDc = std::max (worstDc, std::abs (dc));
                ++runs;
                if (! finite (out[0]) || ! finite (out[1]) || pk > 1.0 || std::abs (dc) > 0.01) ++bad;
            }
    report ("P2", "flavour x MAGIC x TONE grid: finite, <= 0 dBFS, no DC", bad == 0,
            juce::String (runs) + " runs, worst peak " + juce::String (dbOf (worstPeak), 1) + " dBFS, worst DC " + juce::String (worstDc, 4));
}

void p3Loudness()
{
    const double sr = 48000.0;
    const auto in = sig::fullMix (sr, 8.0);
    for (int f = 0; f < charm::numFlavours; ++f)
    {
        Rig rig (sr);
        rig.set (ParamIDs::flavour, (float) f);
        rig.set (ParamIDs::magic, 0.75f);
        auto out = rig.run (in, in);
        const size_t a = (size_t) (5.0 * sr);
        const double gain = dbOf (rms (out[0], a) / rms (in, a));
        report ("P3", juce::String ("auto gain matches loudness: ") + charm::flavourName (f), std::abs (gain) < 1.5,
                "out - in " + juce::String (gain, 2) + " dB (RMS, after 5 s)");
    }
}

/** First-echo arrival time (ms) of the wet response to a click, any channel. */
double firstEchoMs (Rig& rig, double sr)
{
    Vec in ((size_t) (sr * 2.0), 0.0f);
    in[(size_t) (0.1 * sr)] = 0.8f;
    auto out = rig.run (in, in);
    // ignore the dry click and the first 20 ms of early diffusion; find the strongest peak after it
    const size_t from = (size_t) (0.1 * sr) + (size_t) (0.02 * sr);
    size_t best = from; float bv = 0;
    for (size_t i = from; i < out[0].size(); ++i)
    {
        const float v = std::max (std::abs (out[0][i]), std::abs (out[1][i]));
        if (v > bv) { bv = v; best = i; }
    }
    return ((double) best - 0.1 * sr) / sr * 1000.0;
}

void p4Tempo()
{
    const double sr = 48000.0;
    for (double bpm : { 90.0, 120.0, 140.0 })
    {
        Rig rig (sr);
        rig.head.bpm = bpm;
        rig.set (ParamIDs::flavour, (float) charm::dub);   // equal L/R times, 3/4 beat (dotted eighth)
        rig.set (ParamIDs::magic, 0.5f);
        rig.set (ParamIDs::autoGain, 0.0f);
        rig.set (ParamIDs::duck, 0.0f);
        const double ms = firstEchoMs (rig, sr);
        const double expect = 0.75 * 60000.0 / bpm;
        report ("P4", "Dub echo locks to host tempo " + juce::String (bpm, 0) + " BPM (dotted 1/8)", std::abs (ms - expect) < 3.0,
                juce::String (ms, 1) + " ms (expected " + juce::String (expect, 1) + ")");
    }
    {
        Rig rig (sr, 512, 2, 2, false);   // no host: the manual tempo applies
        rig.set (ParamIDs::bpm, 100.0f);
        rig.set (ParamIDs::flavour, (float) charm::dub);
        rig.set (ParamIDs::magic, 0.5f);
        rig.set (ParamIDs::autoGain, 0.0f);
        rig.set (ParamIDs::duck, 0.0f);
        const double ms = firstEchoMs (rig, sr);
        report ("P4", "manual tempo without a host (100 BPM)", std::abs (ms - 450.0) < 3.0, juce::String (ms, 1) + " ms (expected 450.0)");
    }
}

void p5Throw()
{
    const double sr = 48000.0;
    const auto phrase = sig::vocal (sr, 1.0, 7);
    Vec in (phrase); in.resize ((size_t) (sr * 4.0), 0.0f);
    double tail[2] = {};
    for (int k = 0; k < 2; ++k)
    {
        Rig rig (sr);
        rig.set (ParamIDs::flavour, (float) charm::dub);
        rig.set (ParamIDs::magic, 0.15f);
        rig.set (ParamIDs::autoGain, 0.0f);
        std::vector<Vec> out ((size_t) 2);
        const size_t half = (size_t) (0.9 * sr);
        if (k == 1) rig.set (ParamIDs::throwFx, 1.0f);
        auto a = rig.run (Vec (in.begin(), in.begin() + (long) half), Vec (in.begin(), in.begin() + (long) half));
        rig.set (ParamIDs::throwFx, 0.0f);
        auto b = rig.run (Vec (in.begin() + (long) half, in.end()), Vec (in.begin() + (long) half, in.end()));
        tail[k] = rms (b[0], (size_t) (0.4 * sr), (size_t) (2.5 * sr));
    }
    const double gainDb = dbOf (tail[1] / std::max (tail[0], 1e-12));
    report ("P5", "THROW: echo tail after release is much louder", gainDb > 6.0, juce::String (gainDb, 1) + " dB more tail than without");
}

void p6Bypass()
{
    const double sr = 48000.0;
    const auto in = sig::pad (sr, 3.0);
    Rig rig (sr);
    rig.set (ParamIDs::flavour, (float) charm::dream);
    rig.set (ParamIDs::magic, 0.8f);
    auto a = rig.run (Vec (in.begin(), in.begin() + (long) sr), Vec (in.begin(), in.begin() + (long) sr));
    rig.set (ParamIDs::bypass, 1.0f);
    auto b = rig.run (Vec (in.begin() + (long) sr, in.end()), Vec (in.begin() + (long) sr, in.end()));
    {
        // once the fade is over the engine must idle (no telemetry frames)
        charm::CharmTelemetry t;
        rig.p->pullTelemetry (t);
        rig.run (Vec (in.begin(), in.begin() + 4096), Vec (in.begin(), in.begin() + 4096));
        report ("P6", "engine idles while bypassed", ! rig.p->pullTelemetry (t));
    }
    // after the 20 ms crossfade the output must equal the input exactly
    double err = 0;
    size_t firstBad = 0;
    for (size_t i = (size_t) (0.05 * sr); i < b[0].size(); ++i)
    {
        const double d = std::abs (b[0][i] - in[(size_t) sr + i]);
        if (d > 0.0 && firstBad == 0) firstBad = i;
        err = std::max (err, d);
    }
    if (firstBad > 0) std::printf ("    first deviating sample %d\n", (int) firstBad);
    report ("P6", "bypassed output == input (bit exact after the fade)", err == 0.0, "max deviation " + juce::String (err, 9));
    // click check: the largest sample step during the fade vs. the material's own largest step
    double maxStep = 0, ownStep = 0;
    for (size_t i = 1; i < (size_t) (0.04 * sr); ++i) maxStep = std::max (maxStep, (double) std::abs (b[0][i] - b[0][i - 1]));
    for (size_t i = 1; i < in.size(); ++i) ownStep = std::max (ownStep, (double) std::abs (in[i] - in[i - 1]));
    report ("P6", "bypass crossfade is click-free", maxStep < 4.0 * ownStep + 0.01,
            "max step " + juce::String (maxStep, 4) + " vs material " + juce::String (ownStep, 4));
}

void p7Layouts()
{
    const double sr = 48000.0;
    const auto in = sig::guitar (sr, 2.0);
    {
        Rig rig (sr, 512, 1, 2);
        rig.set (ParamIDs::flavour, (float) charm::wide);
        rig.set (ParamIDs::magic, 0.7f);
        auto out = rig.run (in, in);
        double diff = 0; for (size_t i = 0; i < in.size(); ++i) diff += std::abs (out[0][i] - out[1][i]);
        report ("P7", "mono in -> stereo out: finite and actually stereo", finite (out[0]) && finite (out[1]) && diff > 1.0,
                "sum |L-R| = " + juce::String (diff, 1));
    }
    {
        Rig rig (sr, 512, 1, 1);
        rig.set (ParamIDs::flavour, (float) charm::tapeEcho);
        rig.set (ParamIDs::magic, 0.7f);
        auto out = rig.run (in, in);
        report ("P7", "mono -> mono: finite and bounded", finite (out[0]) && peak (out[0]) <= 1.0, "peak " + juce::String (dbOf (peak (out[0])), 1) + " dBFS");
    }
}

void p8Duck()
{
    const double sr = 48000.0;
    // dense vocal phrases with gaps: wet under the phrases must drop with Mix-Ready on
    const auto in = sig::vocal (sr, 6.0, 2);
    double wetUnder[2] = {};
    for (int k = 0; k < 2; ++k)
    {
        Rig rig (sr);
        rig.set (ParamIDs::flavour, (float) charm::dream);
        rig.set (ParamIDs::magic, 0.6f);
        rig.set (ParamIDs::autoGain, 0.0f);
        rig.set (ParamIDs::duck, k == 0 ? 0.0f : 1.0f);
        auto out = rig.run (in, in);
        double e = 0; size_t cnt = 0;
        for (size_t i = (size_t) (2.0 * sr); i < in.size(); ++i)
            if (std::abs (in[i]) > 0.02f) { const double w = out[0][i] - in[i]; e += w * w; ++cnt; }
        wetUnder[k] = std::sqrt (e / (double) std::max<size_t> (1, cnt));
    }
    const double red = dbOf (wetUnder[1] / wetUnder[0]);
    report ("P8", "Mix-Ready pulls the wet down under the dry signal", red < -3.0, juce::String (red, 1) + " dB wet while the vocal sings");
}

void p9Cpu()
{
    const double sr = 48000.0;
    const auto in = sig::fullMix (sr, quick ? 4.0 : 10.0);
    double worst = 0;
    juce::String detail;
    for (int f = 0; f < charm::numFlavours; ++f)
    {
        Rig rig (sr);
        rig.set (ParamIDs::flavour, (float) f);
        rig.set (ParamIDs::magic, 1.0f);
        rig.run (Vec (in.begin(), in.begin() + (long) sr), Vec (in.begin(), in.begin() + (long) sr));   // warm up
        const auto t0 = juce::Time::getMillisecondCounterHiRes();
        rig.run (in, in);
        const double ms = juce::Time::getMillisecondCounterHiRes() - t0;
        const double pct = 100.0 * ms / (1000.0 * (double) in.size() / sr);
        worst = std::max (worst, pct);
        detail << charm::flavourName (f) << " " << juce::String (pct, 2) << "%  ";
    }
    report ("P9", "CPU < 5 % of one core at MAGIC 1 (every flavour)", worst < 5.0, detail);
}

void p10Alloc()
{
    const double sr = 48000.0;
    Rig rig (sr);
    rig.set (ParamIDs::flavour, (float) charm::crystal);
    rig.set (ParamIDs::magic, 0.9f);
    const auto in = sig::fullMix (sr, 1.0);
    rig.run (in, in);
    juce::AudioBuffer<float> io (2, 512);
    juce::MidiBuffer midi;
    long allocs = 0;
    for (int b = 0; b < 200; ++b)
    {
        io.copyFrom (0, 0, in.data() + (b % 50) * 512, 512);
        io.copyFrom (1, 0, in.data() + (b % 50) * 512, 512);
        if (b == 60) rig.set (ParamIDs::flavour, (float) charm::dub);
        if (b == 90) rig.set (ParamIDs::bypass, 1.0f);
        if (b == 120) rig.set (ParamIDs::bypass, 0.0f);
        if (b == 150) rig.set (ParamIDs::throwFx, 1.0f);
        alloc::count = 0;
        alloc::watching = true;
        rig.p->processBlock (io, midi);
        alloc::watching = false;
        allocs += alloc::count.load();
    }
    report ("P10", "no heap allocation in processBlock (incl. flavour, bypass, throw)", allocs == 0, juce::String (allocs) + " allocations in 200 blocks");
}

void p11State()
{
    Rig a;
    a.set (ParamIDs::flavour, 2.0f);
    a.set (ParamIDs::magic, 0.66f);
    a.set (ParamIDs::tone, -0.4f);
    a.set (ParamIDs::variation, 0.37f);
    a.set (ParamIDs::output, -3.0f);
    juce::MemoryBlock st;
    a.p->getStateInformation (st);
    Rig b;
    b.p->setStateInformation (st.getData(), (int) st.getSize());
    bool same = true;
    for (auto* id : { ParamIDs::flavour, ParamIDs::magic, ParamIDs::tone, ParamIDs::variation, ParamIDs::output })
        same = same && std::abs (a.p->getAPVTS().getParameter (id)->getValue() - b.p->getAPVTS().getParameter (id)->getValue()) < 1e-6f;
    report ("P11", "state round trip restores every parameter", same);

    auto& pm = b.p->getPresets();
    auto& um = b.p->getUndoManager();
    um.clearUndoHistory();
    const float before = b.p->getAPVTS().getParameter (ParamIDs::magic)->getValue();
    pm.load (3);
    const auto& pr = pm.getPreset (3);
    float expectMagic = 0; for (auto& [id, v] : pr.values) if (id == "MAGIC") expectMagic = v;
    const float loaded = b.p->getAPVTS().getRawParameterValue (ParamIDs::magic)->load();
    report ("P11", "preset load applies its values (" + pr.name + ")", std::abs (loaded - expectMagic) < 1e-4f, juce::String (loaded, 3));
    um.undo();
    const float after = b.p->getAPVTS().getParameter (ParamIDs::magic)->getValue();
    report ("P11", "preset load undoes in one step", std::abs (after - before) < 1e-6f, juce::String (after, 3) + " vs " + juce::String (before, 3));
    report ("P11", "factory presets present", pm.getNumFactoryPresets() >= 10, juce::String (pm.getNumFactoryPresets()));
}

bool waitFor (std::function<bool()> cond, double seconds)
{
    const auto t0 = juce::Time::getMillisecondCounterHiRes();
    while (juce::Time::getMillisecondCounterHiRes() - t0 < seconds * 1000.0)
    {
        if (cond()) return true;
        juce::MessageManager::getInstance()->runDispatchLoopUntil (20);
    }
    return cond();
}

void p12Listen()
{
    const double sr = 48000.0;
    struct Case { const char* name; Vec audio; };
    std::vector<Case> cases;
    cases.push_back ({ "vocal", sig::vocal (sr, 9.0, 11) });
    cases.push_back ({ "drums 120 BPM", sig::drums (sr, 9.0, 120.0, 4) });
    cases.push_back ({ "pad", sig::pad (sr, 9.0) });
    for (auto& c : cases)
    {
        Rig rig (sr, 512, 2, 2, false);
        rig.set (ParamIDs::flavour, (float) charm::grit);
        rig.set (ParamIDs::magic, 0.9f);
        rig.p->getUndoManager().clearUndoHistory();
        rig.run (c.audio, c.audio);   // the analyser hears the history
        rig.p->startListening();
        const bool done = waitFor ([&] { return rig.p->getListenState() == CharmAudioProcessor::ListenState::done; }, 5.0);
        waitFor ([] { return false; }, 0.1);   // let the async update apply the suggestion
        const auto rep = rig.p->getLastReport();
        const auto msg = rig.p->getListenMessage();
        report ("P12", juce::String ("Listen answers from history: ") + c.name, done && msg.isNotEmpty(),
                juce::String (charm::Analyzer::className (rep.sourceClass)) + ", " + juce::String (rep.bpm, 1) + " BPM -> "
                    + charm::flavourName ((int) std::lround (rig.p->getAPVTS().getRawParameterValue (ParamIDs::flavour)->load())) + " "
                    + juce::String (rig.p->getAPVTS().getRawParameterValue (ParamIDs::magic)->load(), 2) + " | " + msg);
        if (juce::String (c.name) == "drums 120 BPM")
            report ("P12", "standalone: detected tempo adopted (drums)", std::abs (rig.p->getAPVTS().getRawParameterValue (ParamIDs::bpm)->load() - 120.0f) < 1.5f,
                    juce::String (rig.p->getAPVTS().getRawParameterValue (ParamIDs::bpm)->load(), 1) + " BPM");
        rig.p->getUndoManager().undo();
        report ("P12", "Listen undoes in one step", std::abs (rig.p->getAPVTS().getRawParameterValue (ParamIDs::magic)->load() - 0.9f) < 1e-3f
                                                         && (int) rig.p->getAPVTS().getRawParameterValue (ParamIDs::flavour)->load() == charm::grit);
    }
    {
        Rig rig (sr, 512, 2, 2, false);
        rig.p->startListening();
        Vec silence ((size_t) (sr * 0.1), 0.0f);
        const bool failed = waitFor ([&]
        {
            rig.run (silence, silence);
            return rig.p->getListenState() == CharmAudioProcessor::ListenState::failed;
        }, 30.0);
        report ("P12", "Listen on silence reports that it heard nothing", failed, rig.p->getListenMessage());
    }
}

void p13Rates()
{
    for (double sr : { 44100.0, 88200.0, 96000.0, 192000.0 })
    {
        Rig rig (sr, 256);
        rig.head.bpm = 120.0;
        rig.set (ParamIDs::flavour, (float) charm::crystal);
        rig.set (ParamIDs::magic, 1.0f);
        const auto in = sig::fullMix (sr, 2.0);
        auto out = rig.run (in, in);
        bool ok = finite (out[0]) && finite (out[1]) && peak (out[0]) <= 1.0;
        Rig rig2 (sr, 256);
        rig2.set (ParamIDs::flavour, (float) charm::dub);
        rig2.set (ParamIDs::magic, 0.5f);
        rig2.set (ParamIDs::autoGain, 0.0f);
        rig2.set (ParamIDs::duck, 0.0f);
        const double ms = firstEchoMs (rig2, sr);
        report ("P13", "sample rate " + juce::String (sr / 1000.0, 1) + " kHz: bounded, echo on time", ok && std::abs (ms - 375.0) < 3.0,
                juce::String (ms, 1) + " ms");
    }
}

void p14Torture()
{
    const double sr = 48000.0;
    Rig rig (sr, 128);
    const auto in = sig::fullMix (sr, quick ? 4.0 : 10.0);
    juce::AudioBuffer<float> io (2, 128);
    juce::MidiBuffer midi;
    juce::Random r (17);
    bool ok = true;
    double pk = 0;
    for (size_t pos = 0; pos + 128 <= in.size(); pos += 128)
    {
        const double t = (double) pos / sr;
        rig.set (ParamIDs::magic, (float) (0.5 + 0.5 * std::sin (t * 3.1)));
        if ((pos / 128) % 190 == 0) rig.set (ParamIDs::flavour, (float) r.nextInt (6));
        if ((pos / 128) % 97 == 0) rig.set (ParamIDs::tone, r.nextFloat() * 2 - 1);
        if ((pos / 128) % 211 == 0) rig.set (ParamIDs::variation, r.nextFloat());
        if ((pos / 128) % 333 == 0) rig.set (ParamIDs::throwFx, r.nextBool() ? 1.0f : 0.0f);
        io.copyFrom (0, 0, in.data() + pos, 128);
        io.copyFrom (1, 0, in.data() + pos, 128);
        rig.p->processBlock (io, midi);
        for (int c = 0; c < 2; ++c)
            for (int i = 0; i < 128; ++i)
            {
                const float v = io.getSample (c, i);
                ok = ok && std::isfinite (v);
                pk = std::max (pk, (double) std::abs (v));
            }
    }
    report ("P14", "automation torture: sweeps, flavour hops, throws", ok && pk <= 1.0, "peak " + juce::String (dbOf (pk), 1) + " dBFS");
}

void p15Editor()
{
    const double sr = 48000.0;
    const juce::File outDir (juce::SystemStats::getEnvironmentVariable ("CHARM_SNAPSHOT_DIR",
                             juce::File::getSpecialLocation (juce::File::tempDirectory).getFullPathName()));
    outDir.createDirectory();
    auto save = [&] (juce::Component& c, const juce::String& name, float scale = 1.0f)
    {
        auto img = c.createComponentSnapshot (c.getLocalBounds(), true, scale);
        juce::PNGImageFormat png;
        auto f = outDir.getChildFile (name);
        f.deleteFile();
        if (auto os = f.createOutputStream()) png.writeImageToStream (img, *os);
        return f;
    };

    const auto in = sig::fullMix (sr, 4.0);
    for (int f = 0; f < charm::numFlavours; ++f)
    {
        Rig rig (sr);
        rig.set (ParamIDs::flavour, (float) f);
        rig.set (ParamIDs::magic, 0.3f + 0.1f * (float) f);
        std::unique_ptr<juce::AudioProcessorEditor> ed (rig.p->createEditor());
        auto* ce = dynamic_cast<CharmAudioProcessorEditor*> (ed.get());
        const int chunk = (int) (sr / 60.0);
        for (size_t pos = 0; pos + (size_t) chunk <= in.size(); pos += (size_t) chunk)
        {
            rig.run (Vec (in.begin() + (long) pos, in.begin() + (long) pos + chunk), Vec (in.begin() + (long) pos, in.begin() + (long) pos + chunk));
            if (ce != nullptr) ce->refreshFromProcessor();
        }
        if (f == 0)
        {
            rig.p->startListening();
            waitFor ([&] { return rig.p->getListenState() == CharmAudioProcessor::ListenState::done; }, 3.0);
            waitFor ([] { return false; }, 0.1);
            if (ce != nullptr) for (int k = 0; k < 30; ++k) ce->refreshFromProcessor();
        }
        auto file = save (*ed, "charm_" + juce::String (charm::flavourName (f)).removeCharacters (" ").toLowerCase() + ".png");
        report ("P15", juce::String ("editor renders: ") + charm::flavourName (f), file.existsAsFile(), file.getFullPathName());

        if (f == 1)
        {
            auto f2 = save (*ed, "charm_dream_2x.png", 2.0f);
            report ("P15", "editor renders at 2x", f2.existsAsFile(), f2.getFullPathName());
            // paint into one preallocated image, like a host's repaint (no per-frame image allocation)
            juce::Image frame (juce::Image::ARGB, ed->getWidth(), ed->getHeight(), true);
            const int frames = 30;
            double best = 1.0e9, sum = 0.0;
            for (int i = 0; i < frames; ++i)
            {
                if (ce != nullptr) ce->refreshFromProcessor();
                const auto f0 = juce::Time::getMillisecondCounterHiRes();
                {
                    juce::Graphics g (frame);
                    ed->paintEntireComponent (g, true);
                }
                const double ms = juce::Time::getMillisecondCounterHiRes() - f0;
                best = std::min (best, ms);
                sum += ms;
            }
            const double avg = sum / frames;
            std::printf ("    editor frame: mean %.2f ms, best %.2f ms\n", avg, best);
            // per-component breakdown (children of the scaled canvas)
            if (auto* canvas = ed->getChildComponent (0))
                for (auto* child : canvas->getChildren())
                {
                    juce::Image ci (juce::Image::ARGB, juce::jmax (1, child->getWidth()), juce::jmax (1, child->getHeight()), true);
                    const auto c0 = juce::Time::getMillisecondCounterHiRes();
                    for (int i = 0; i < 10; ++i)
                    {
                        if (ce != nullptr) ce->refreshFromProcessor();
                        juce::Graphics g (ci);
                        child->paintEntireComponent (g, true);
                    }
                    std::printf ("    paint %-16s %6.2f ms\n", typeid (*child).name(), (juce::Time::getMillisecondCounterHiRes() - c0) / 10.0);
                }
            report ("P15", "full editor repaint < 6 ms at 1x (software renderer)", avg < 6.0, juce::String (avg, 2) + " ms per frame");
        }
    }
}
} // namespace

//==============================================================================
int main (int argc, char** argv)
{
    juce::ScopedJuceInitialiser_GUI juceInit;
    juce::String filter;
    for (int i = 1; i < argc; ++i)
    {
        const juce::String a (argv[i]);
        if (a == "--quick") quick = true; else filter = a;
    }
    struct T { const char* name; void (*fn)(); };
    const T tests[] = {
        { "P1", p1Transparency }, { "P2", p2Grid }, { "P3", p3Loudness }, { "P4", p4Tempo }, { "P5", p5Throw },
        { "P6", p6Bypass }, { "P7", p7Layouts }, { "P8", p8Duck }, { "P9", p9Cpu }, { "P10", p10Alloc },
        { "P11", p11State }, { "P12", p12Listen }, { "P13", p13Rates }, { "P14", p14Torture }, { "P15", p15Editor },
    };
    for (const auto& t : tests)
    {
        if (filter.isNotEmpty() && ! juce::String (t.name).equalsIgnoreCase (filter)) continue;
        std::printf ("\n%s\n", t.name);
        t.fn();
    }
    std::printf ("\n%d passed, %d failed\n", passes, failures);
    return failures == 0 ? 0 : 1;
}
