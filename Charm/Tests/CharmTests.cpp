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
#include <cstdlib>
#include <thread>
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
    report ("P6", "bypassed output == input (bit exact after the fade)", err <= 0.0, "max deviation " + juce::String (err, 9));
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

/** CPU gates are specified for a quiet machine; shared CI runners set AUDIOQ_CPU_GATE_SCALE (1..4) for headroom. */
double cpuGateScale()
{
    if (const char* e = std::getenv ("AUDIOQ_CPU_GATE_SCALE"))
    {
        const double v = std::atof (e);
        if (v >= 1.0 && v <= 4.0) return v;
    }
    return 1.0;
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
    if (cpuGateScale() > 1.0) detail << " (gate x" << juce::String (cpuGateScale(), 1) << " on a shared runner)";
    report ("P9", "CPU < 5 % of one core at MAGIC 1 (every flavour)", worst < 5.0 * cpuGateScale(), detail);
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
            report ("P15", "full editor repaint < 6 ms at 1x (software renderer)", avg < 6.0 * cpuGateScale(), juce::String (avg, 2) + " ms per frame");
        }
    }

    {
        // the Listen key's other states, for visual checks: listening (half way, on silence) and nothing heard
        Rig rig (sr);
        std::unique_ptr<juce::AudioProcessorEditor> ed (rig.p->createEditor());
        auto* ce = dynamic_cast<CharmAudioProcessorEditor*> (ed.get());
        rig.p->startListening();
        const Vec silence ((size_t) (3.2 * sr), 0.0f);
        rig.run (silence, silence);
        waitFor ([] { return false; }, 0.4);
        if (ce != nullptr) for (int k = 0; k < 12; ++k) ce->refreshFromProcessor();
        const bool listening = rig.p->getListenState() == CharmAudioProcessor::ListenState::listening;
        auto f1 = save (*ed, "charm_listening.png", 2.0f);
        report ("P15", "Listen key renders while listening", listening && f1.existsAsFile(), f1.getFullPathName());
        const Vec more ((size_t) (10.0 * sr), 0.0f);
        rig.run (more, more);
        waitFor ([&] { return rig.p->getListenState() == CharmAudioProcessor::ListenState::failed; }, 3.0);
        if (ce != nullptr) for (int k = 0; k < 12; ++k) ce->refreshFromProcessor();
        auto f2 = save (*ed, "charm_listen_failed.png", 2.0f);
        report ("P15", "Listen key renders 'nothing heard'", rig.p->getListenState() == CharmAudioProcessor::ListenState::failed && f2.existsAsFile(),
                f2.getFullPathName());
    }
}

//==============================================================================
// P16: regressions for the confirmed findings of the adversarial review (one check per finding)
Vec sine (double sr, double seconds, double hz, float amp)
{
    Vec v ((size_t) (sr * seconds));
    for (size_t i = 0; i < v.size(); ++i) v[i] = amp * (float) std::sin (2.0 * juce::MathConstants<double>::pi * hz * (double) i / sr);
    return v;
}
Vec slice (const Vec& v, size_t a, size_t b) { return Vec (v.begin() + (long) a, v.begin() + (long) std::min (b, v.size())); }

/** Energy of the third difference (an HF / click detector) over [a, b). */
double hfEnergyDb (const Vec& v, size_t a, size_t b)
{
    double e = 0;
    for (size_t i = std::max<size_t> (a, 3); i < std::min (b, v.size()); ++i)
    {
        const double d = (double) v[i] - 3.0 * v[i - 1] + 3.0 * v[i - 2] - v[i - 3];
        e += d * d;
    }
    return 10.0 * std::log10 (e + 1e-30);
}

void p16Review()
{
    const double sr = 48000.0;

    // ---- NaN in a well-formed state / preset must never reach the DSP
    {
        Rig donor;
        juce::MemoryBlock st;
        donor.p->getStateInformation (st);
        auto xml = juce::AudioProcessor::getXmlFromBinary (st.getData(), (int) st.getSize());
        for (auto* e : xml->getChildWithTagNameIterator ("PARAM"))
            if (e->getStringAttribute ("id") == "MAGIC" || e->getStringAttribute ("id") == "MIX" || e->getStringAttribute ("id") == "TONE")
                e->setAttribute ("value", "nan");
        xml->setAttribute ("uiScale", "nan");
        juce::MemoryBlock bad;
        juce::AudioProcessor::copyXmlToBinary (*xml, bad);
        Rig rig (sr);
        rig.p->setStateInformation (bad.getData(), (int) bad.getSize());
        const float m = rig.p->getAPVTS().getRawParameterValue (ParamIDs::magic)->load();
        const float x = rig.p->getAPVTS().getRawParameterValue (ParamIDs::mix)->load();
        const auto in = sig::vocal (sr, 1.0, 3);
        auto out = rig.run (in, in);
        report ("P16", "NaN values in a session state are replaced (no crash, finite out)",
                std::isfinite (m) && std::isfinite (x) && finite (out[0]) && finite (out[1]) && std::isfinite (rig.p->getUiScale()),
                "MAGIC " + juce::String (m, 3) + ", MIX " + juce::String (x, 3));
    }

    // ---- MAGIC 0 is an identity at any level (the safety knee must not shape the dry signal)
    {
        double worst = -300;
        for (float amp : { 1.0f, 1.41f })
            for (int f = 0; f < charm::numFlavours; ++f)
            {
                Rig rig (sr);
                rig.set (ParamIDs::flavour, (float) f);
                rig.set (ParamIDs::magic, 0.0f);
                const auto in = sine (sr, 1.0, 440.0, amp);
                auto out = rig.run (in, in);
                double err = 0;
                for (size_t i = 0; i < in.size(); ++i) err = std::max (err, (double) std::abs (out[0][i] - in[i]));
                worst = std::max (worst, dbOf (err));
            }
        report ("P16", "MAGIC 0 transparent for 0 dBFS and +3 dBFS sines", worst < -90.0, "max deviation " + juce::String (worst, 1) + " dBFS");
    }

    // ---- discrete changes are smoothed over a fixed time, not one host block
    {
        struct Case { const char* name; int flavour; float magic; const char* id; float from, to; };
        const Case cases[] = {
            { "OUTPUT 0 -> -24 dB", charm::dream, 0.5f, ParamIDs::output, 0.0f, -24.0f },
            { "MIX 1 -> 0", charm::dream, 1.0f, ParamIDs::mix, 1.0f, 0.0f },
            { "flavour Wide -> Dub", charm::wide, 1.0f, ParamIDs::flavour, (float) charm::wide, (float) charm::dub },
        };
        const size_t pre = 45 * 1024;
        for (const auto& c : cases)
        {
            double burst[2] {};
            int k = 0;
            for (int block : { 32, 1024 })
            {
                Rig rig (sr, block);
                rig.set (ParamIDs::flavour, (float) c.flavour);
                rig.set (ParamIDs::magic, c.magic);
                rig.set (ParamIDs::autoGain, 0.0f);
                rig.set (c.id, c.from);
                const auto l = sine (sr, 1.1, 110.0, 0.3f), r = sine (sr, 1.1, 165.0, 0.2f);
                rig.run (slice (l, 0, pre), slice (r, 0, pre));
                rig.set (c.id, c.to);
                auto out = rig.run (slice (l, pre, pre + 4800), slice (r, pre, pre + 4800));
                burst[k++] = hfEnergyDb (out[0], 0, 480);
            }
            report ("P16", juce::String ("click-free at 32-sample buffers: ") + c.name, burst[0] - burst[1] < 6.0,
                    "HF burst " + juce::String (burst[0], 1) + " dB (32) vs " + juce::String (burst[1], 1) + " dB (1024)");
        }
    }

    // ---- Tone glides (the wet tilt shelves do not jump)
    {
        const auto in = sine (sr, 3.0, 440.0, 0.3f);
        const size_t pre = (size_t) (2.0 * sr) / 128 * 128;
        double e[2] {};
        for (int k = 0; k < 2; ++k)
        {
            Rig rig (sr, 128);
            rig.set (ParamIDs::flavour, (float) charm::tapeEcho);
            rig.set (ParamIDs::magic, 1.0f);
            rig.set (ParamIDs::autoGain, 0.0f);
            rig.set (ParamIDs::tone, k == 0 ? -1.0f : 1.0f);
            rig.run (slice (in, 0, pre), slice (in, 0, pre));
            rig.set (ParamIDs::tone, 1.0f);
            auto out = rig.run (slice (in, pre, pre + 2400), slice (in, pre, pre + 2400));
            e[k] = hfEnergyDb (out[0], 0, 240);
        }
        report ("P16", "Tone -1 -> +1 has no click (vs. steady at +1)", e[0] - e[1] < 6.0,
                juce::String (e[0] - e[1], 1) + " dB HF in the 5 ms after the change");
    }

    // ---- THROW leaves a tail in every flavour, and does not echo the next phrase
    {
        const auto phrase = sig::vocal (sr, 1.0, 7);
        Vec in (phrase); in.resize ((size_t) (sr * 4.0), 0.0f);
        for (int f = 0; f < charm::numFlavours; ++f)
        {
            double tail[2] = {};
            for (int k = 0; k < 2; ++k)
            {
                Rig rig (sr);
                rig.set (ParamIDs::flavour, (float) f);
                rig.set (ParamIDs::magic, 0.15f);
                rig.set (ParamIDs::autoGain, 0.0f);
                const size_t half = (size_t) (0.9 * sr);
                if (k == 1) rig.set (ParamIDs::throwFx, 1.0f);
                rig.run (slice (in, 0, half), slice (in, 0, half));
                rig.set (ParamIDs::throwFx, 0.0f);
                auto b = rig.run (slice (in, half, in.size()), slice (in, half, in.size()));
                tail[k] = rms (b[0], (size_t) (0.4 * sr), (size_t) (2.5 * sr));
            }
            const double gainDb = dbOf (tail[1] / std::max (tail[0], 1e-12));
            report ("P16", juce::String ("THROW rings out after release: ") + charm::flavourName (f), gainDb > 6.0,
                    juce::String (gainDb, 1) + " dB more tail");
        }

        // phrase B starts 0.85 s after the release: at MAGIC 0 it must not be echoed. Measured after B has ended
        // (and Mix-Ready, which legitimately ducks A's thrown tail under B, has released): what remains of
        // (out with B) - (out without B) there is B's own echo.
        const auto a = sig::vocal (sr, 1.0, 7), bPhrase = sig::vocal (sr, 0.3, 11);
        const size_t bStart = (size_t) (1.6 * sr), total = (size_t) (3.6 * sr);
        const size_t w0 = (size_t) (2.3 * sr), w1 = total;
        for (int f : { (int) charm::tapeEcho, (int) charm::dub })
        {
            double leakDb[2] {};
            for (int throwA = 0; throwA < 2; ++throwA)
            {
                std::vector<Vec> outs;
                for (int withB = 0; withB < 2; ++withB)
                {
                    Vec x (total, 0.0f);
                    std::copy (a.begin(), a.end(), x.begin());
                    if (withB) for (size_t i = 0; i < bPhrase.size(); ++i) x[bStart + i] += bPhrase[i];
                    Rig rig (sr);
                    rig.set (ParamIDs::flavour, (float) f);
                    rig.set (ParamIDs::magic, 0.0f);
                    rig.set (ParamIDs::autoGain, 0.0f);
                    rig.set (ParamIDs::duck, 0.0f);   // Mix-Ready off: isolates the send (ducking of A's tail is not a leak)
                    if (throwA) rig.set (ParamIDs::throwFx, 1.0f);
                    auto p1 = rig.run (slice (x, 0, (size_t) (0.75 * sr)), slice (x, 0, (size_t) (0.75 * sr)));
                    rig.set (ParamIDs::throwFx, 0.0f);
                    auto p2 = rig.run (slice (x, (size_t) (0.75 * sr), total), slice (x, (size_t) (0.75 * sr), total));
                    Vec all (p1[0]); all.insert (all.end(), p2[0].begin(), p2[0].end());
                    outs.push_back (all);
                }
                Vec diff (total, 0.0f);
                for (size_t i = 0; i < total; ++i) diff[i] = outs[1][i] - outs[0][i];
                leakDb[throwA] = dbOf (rms (diff, w0, w1) / std::max (rms (bPhrase), 1e-12));
            }
            report ("P16", juce::String ("after a THROW the next phrase is not thrown too: ") + charm::flavourName (f), leakDb[1] < -40.0,
                    "echo of the next phrase " + juce::String (leakDb[1], 1) + " dB re the phrase (no throw: " + juce::String (leakDb[0], 1) + " dB)");
        }
    }

    // ---- undo records the user's edits only
    {
        Rig rig (sr);
        auto& um = rig.p->getUndoManager();
        um.clearUndoHistory();
        const float v0 = rig.p->getAPVTS().getRawParameterValue (ParamIDs::variation)->load();
        rig.p->surprise (false);
        um.undo();
        auto* throwP = rig.p->getAPVTS().getParameter (ParamIDs::throwFx);
        throwP->beginChangeGesture(); throwP->setValueNotifyingHost (1.0f); throwP->endChangeGesture();
        throwP->beginChangeGesture(); throwP->setValueNotifyingHost (0.0f); throwP->endChangeGesture();
        rig.set (ParamIDs::output, -6.0f);   // host automation: no gesture
        const auto in = sig::vocal (sr, 0.3, 3);
        rig.run (in, in);
        report ("P16", "THROW and host automation do not wipe Redo", um.canRedo() && um.getRedoDescription() == "Surprise",
                "redo '" + um.getRedoDescription() + "'");
        um.clearUndoHistory();
        rig.p->surprise (false);
        const float vFirst = rig.p->getAPVTS().getRawParameterValue (ParamIDs::variation)->load();
        rig.set (ParamIDs::output, -3.0f);
        rig.p->surprise (false);
        rig.set (ParamIDs::output, -9.0f);
        um.undo();
        const float vAfterOne = rig.p->getAPVTS().getRawParameterValue (ParamIDs::variation)->load();
        um.undo();
        const float v1 = rig.p->getAPVTS().getRawParameterValue (ParamIDs::variation)->load();
        report ("P16", "two Surprises under automation undo one step at a time",
                std::abs (vAfterOne - vFirst) < 1e-6f && std::abs (v1 - v0) < 1e-6f,
                "after one undo " + juce::String (vAfterOne, 4) + " (first Surprise " + juce::String (vFirst, 4)
                    + "), after two " + juce::String (v1, 4) + " vs " + juce::String (v0, 4));

        // separate user edits are separate steps (a knob, then Surprise: one undo only reverts Surprise)
        um.clearUndoHistory();
        auto* toneP = rig.p->getAPVTS().getParameter (ParamIDs::tone);
        const float toneBefore = toneP->getValue();
        toneP->beginChangeGesture(); toneP->setValueNotifyingHost (toneP->convertTo0to1 (0.5f)); toneP->endChangeGesture();
        rig.p->surprise (false);
        um.undo();
        report ("P16", "a knob edit and a Surprise are two undo steps", std::abs (toneP->getValue() - toneP->convertTo0to1 (0.5f)) < 1e-6f
                && um.canUndo() && um.getUndoDescription() == "Change Tone",
                "undo now '" + um.getUndoDescription() + "'");
        um.undo();
        report ("P16", "...and the knob edit undoes on its own", std::abs (toneP->getValue() - toneBefore) < 1e-6f);
        auto* magicP = rig.p->getAPVTS().getParameter (ParamIDs::magic);
        um.clearUndoHistory();
        magicP->beginChangeGesture();
        magicP->setValueNotifyingHost (0.2f); magicP->setValueNotifyingHost (0.6f);
        magicP->endChangeGesture();
        um.undo();
        report ("P16", "a knob drag is one undo step", um.canRedo() && std::abs (magicP->getValue() - magicP->convertTo0to1 (0.4f)) < 1e-6f,
                "'" + um.getRedoDescription() + "'");
    }

    // ---- typed values parse back (hosts call getValueForText)
    {
        Rig rig;
        auto& ap = rig.p->getAPVTS();
        auto val = [&] (const char* id, const char* text) { auto* prm = ap.getParameter (id); return prm->convertFrom0to1 (prm->getValueForText (text)); };
        const bool ok = std::abs (val (ParamIDs::mix, "50") - 0.5f) < 1e-4f
                     && std::abs (val (ParamIDs::magic, "25 %") - 0.25f) < 1e-4f
                     && std::abs (val (ParamIDs::tone, "Dark 40") + 0.4f) < 1e-4f
                     && std::abs (val (ParamIDs::tone, "Bright 70") - 0.7f) < 1e-4f
                     && std::abs (val (ParamIDs::variation, "#500") - 500.0f / 999.0f) < 1e-4f
                     && std::abs (val (ParamIDs::variation, "Original")) < 1e-9f;
        bool roundTrip = true;
        for (auto* prm : rig.p->getParameters())
            for (float v : { 0.0f, 0.13f, 0.5f, 0.77f, 1.0f })
            {
                const auto text = prm->getText (v, 64);
                const float back = prm->getValueForText (text);
                roundTrip = roundTrip && (std::abs (back - v) < 0.01f || prm->getText (back, 64) == text);
            }
        report ("P16", "typed values parse (Mix 50, Tone Dark 40, Variation #500)", ok);
        report ("P16", "every parameter's text round-trips", roundTrip);
    }

    // ---- the preset is restored by identity, and an index from another machine is clamped
    {
        Rig a;
        auto& pm = a.p->getPresets();
        int dubIndex = -1;
        for (int i = 0; i < pm.getNumFactoryPresets(); ++i) if (pm.getPreset (i).name == "Dub Throws") dubIndex = i;
        pm.load (dubIndex);
        juce::MemoryBlock st;
        a.p->getStateInformation (st);
        auto xml = juce::AudioProcessor::getXmlFromBinary (st.getData(), (int) st.getSize());
        xml->setAttribute ("preset", 0);   // the list order changed since the session was saved
        juce::MemoryBlock st2;
        juce::AudioProcessor::copyXmlToBinary (*xml, st2);
        Rig b;
        b.p->setStateInformation (st2.getData(), (int) st2.getSize());
        const bool byName = b.p->getPresets().getCurrentName() == "Dub Throws";
        xml->removeAttribute ("presetName");
        xml->setAttribute ("preset", 999);
        juce::AudioProcessor::copyXmlToBinary (*xml, st2);
        Rig c;
        c.p->setStateInformation (st2.getData(), (int) st2.getSize());
        const bool clamped = c.p->getPresets().getCurrentIndex() < c.p->getPresets().getNumPresets();
        report ("P16", "preset restored by name; stale index clamped", dubIndex >= 0 && byName && clamped,
                b.p->getPresets().getCurrentName() + ", index " + juce::String (c.p->getPresets().getCurrentIndex()));
    }

    // ---- host reset() stops the tails
    {
        Rig rig (sr);
        rig.set (ParamIDs::flavour, (float) charm::dub);
        rig.set (ParamIDs::magic, 0.9f);
        const auto burst = sig::drums (sr, 0.5, 120.0, 3);
        rig.run (burst, burst);
        rig.p->reset();
        const Vec silence ((size_t) (0.5 * sr), 0.0f);
        auto out = rig.run (silence, silence);
        report ("P16", "reset() clears the echo and reverb tails", dbOf (peak (out[0])) < -120.0, juce::String (dbOf (peak (out[0])), 1) + " dBFS");
    }

    // ---- bypass engages without a large clear in one callback, and never brings back a stale tail
    {
        for (int blocksBypassed : { 3, 400 })
        {
            Rig rig (sr);
            rig.set (ParamIDs::flavour, (float) charm::dub);
            rig.set (ParamIDs::magic, 1.0f);
            const auto in = sig::pad (sr, 1.0);
            rig.run (in, in);
            rig.set (ParamIDs::bypass, 1.0f);
            const Vec silence ((size_t) (512 * blocksBypassed), 0.0f);
            rig.run (silence, silence);
            rig.set (ParamIDs::bypass, 0.0f);
            const Vec after ((size_t) sr, 0.0f);
            auto out = rig.run (after, after);
            report ("P16", "un-bypass after " + juce::String (blocksBypassed) + " blocks plays no stale tail",
                    dbOf (peak (out[0])) < -120.0, juce::String (dbOf (peak (out[0])), 1) + " dBFS");
        }
        charm::CharmEngine e;
        e.prepare (192000.0, 64);
        const size_t total = e.delayMemorySize();
        e.resetDeferred();
        int blocks = 0;
        while (e.clearPending() && blocks < 100000) { e.clearSome (32768 + 64 * 64); ++blocks; }
        report ("P16", "192 kHz delay memory is cleared in bounded slices", ! e.clearPending() && blocks > 1,
                juce::String ((double) total * 4.0 / 1.0e6, 2) + " MB in " + juce::String (blocks) + " blocks of <= 144 KB");
    }

    // ---- mono hosts measure BS.1770 single-channel loudness
    {
        Rig rig (sr, 512, 1, 1);
        rig.set (ParamIDs::magic, 0.0f);
        const auto in = sine (sr, 2.0, 1000.0, 0.1f);   // -20 dBFS
        rig.run (in, in);
        charm::CharmTelemetry t;
        rig.p->pullTelemetry (t);
        report ("P16", "mono: a -20 dBFS 1 kHz sine reads -23 LUFS in and out",
                std::abs (t.inLufs + 23.0f) < 0.5f && std::abs (t.outLufs + 23.0f) < 0.5f,
                juce::String (t.inLufs, 2) + " / " + juce::String (t.outLufs, 2) + " LUFS");
    }

    // ---- long echoes fold together (the L/R rhythm survives a tempo crossing)
    {
        float ratio[2] {};
        int k = 0;
        for (double bpm : { 60.0, 59.9 })
        {
            Rig rig (sr);
            rig.head.bpm = bpm;
            rig.set (ParamIDs::flavour, (float) charm::dream);
            rig.set (ParamIDs::magic, 0.7f);
            const auto in = sig::vocal (sr, 0.2, 3);
            rig.run (in, in);
            charm::CharmTelemetry t;
            rig.p->pullTelemetry (t);
            ratio[k++] = t.echoMsR / std::max (t.echoMsL, 1.0f);
        }
        report ("P16", "Dream keeps its 1:2 echo rhythm across 60 BPM", std::abs (ratio[0] - ratio[1]) < 0.01f,
                juce::String (ratio[0], 3) + " vs " + juce::String (ratio[1], 3));
    }

    // ---- oversized host blocks keep the transport phase (each chunk gets its own song position)
    {
        std::vector<Vec> outs;
        for (int block : { 512, 2048 })
        {
            Rig rig (sr, 512);
            rig.set (ParamIDs::flavour, (float) charm::grit);
            rig.set (ParamIDs::magic, 1.0f);
            const auto in = sig::fullMix (sr, 2.0);
            outs.push_back (rig.run (in, in, block)[0]);
        }
        double err = 0;
        for (size_t i = 0; i < outs[0].size(); ++i) err = std::max (err, (double) std::abs (outs[0][i] - outs[1][i]));
        report ("P16", "2048-sample host blocks == 4 x 512 (prepared for 512)", dbOf (err) < -100.0, juce::String (dbOf (err), 1) + " dB");
    }

    // ---- one displayed variation number is one sound
    {
        const auto a = charm::resolve (charm::dream, 0.7f, 0.0f, 0.5f, 0.2002f);
        const auto b = charm::resolve (charm::dream, 0.7f, 0.0f, 0.5f, 0.2005f);
        const bool same = charm::exactlyEqual (a.echoBeatsL, b.echoBeatsL) && charm::exactlyEqual (a.echoBeatsR, b.echoBeatsR)
                       && charm::exactlyEqual (a.feedback, b.feedback) && charm::exactlyEqual (a.motionRateBeats, b.motionRateBeats);
        report ("P16", "variation #200 is one sound (0.2002 == 0.2005)", same);
    }

    // ---- a restored instance renders exactly like the original (no hidden state outside the parameters)
    {
        auto render = [&] (CharmAudioProcessor& p)
        {
            p.setRateAndBufferSizeDetails (48000.0, 512);
            p.prepareToPlay (48000.0, 512);
            juce::AudioBuffer<float> io (2, 512);
            juce::MidiBuffer midi;
            juce::Random r (11);
            Vec out;
            for (int b = 0; b < 94; ++b)
            {
                for (int ch = 0; ch < 2; ++ch)
                    for (int i = 0; i < 512; ++i)
                        io.setSample (ch, i, 0.3f * (r.nextFloat() * 2.0f - 1.0f)
                                             + 0.2f * (float) std::sin (2.0 * juce::MathConstants<double>::pi * 220.0 * (ch + 1) * (b * 512 + i) / 48000.0));
                p.processBlock (io, midi);
                out.insert (out.end(), io.getReadPointer (0), io.getReadPointer (0) + 512);
            }
            p.releaseResources();
            return out;
        };
        CharmAudioProcessor a;
        {
            juce::Random r (5);
            a.setRateAndBufferSizeDetails (48000.0, 512);
            a.prepareToPlay (48000.0, 512);
            for (auto* prm : a.getParameters())
                if (prm != a.getBypassParameter()) prm->setValueNotifyingHost (r.nextFloat());
            juce::AudioBuffer<float> io (2, 512);
            juce::MidiBuffer midi;
            for (int b = 0; b < 8; ++b) { io.clear(); a.processBlock (io, midi); }
            a.releaseResources();
            a.reset();
        }
        juce::MemoryBlock st;
        a.getStateInformation (st);
        CharmAudioProcessor b;
        b.setStateInformation (st.getData(), (int) st.getSize());
        const auto ra = render (a), rb = render (b);
        double err = 0;
        int first = -1;
        for (size_t i = 0; i < ra.size(); ++i)
        {
            const double d = std::abs (ra[i] - rb[i]);
            if (d > 1e-7 && first < 0) first = (int) i;
            err = std::max (err, d);
        }
        report ("P16", "a restored instance renders identically to the original", err < 1e-6,
                "max difference " + juce::String (err, 7) + (first >= 0 ? ", first at sample " + juce::String (first) : juce::String()));
    }

    // ---- second review round
    {
        // auto gain may not raise the safety knee: a boosted hot signal still stays <= 0 dBFS
        Rig rig (sr);
        rig.set (ParamIDs::flavour, (float) charm::dream);
        rig.set (ParamIDs::magic, 0.5f);
        rig.set (ParamIDs::duck, 0.0f);
        const auto in = sine (sr, 8.0, 400.0, 0.85f);
        auto out = rig.run (in, in);
        double pk = 0;
        for (size_t i = (size_t) (2.0 * sr); i < out[0].size(); ++i) pk = std::max ({ pk, (double) std::abs (out[0][i]), (double) std::abs (out[1][i]) });
        report ("P16", "auto gain boost cannot lift the safety ceiling (-1.4 dBFS sine, Dream)", pk <= 1.0 + 1e-6,
                "peak " + juce::String (dbOf (pk), 2) + " dBFS");
    }
    {
        // Wide: a phrase sung after a throw gets the flavour's normal reverb, not the throw's long decay
        const auto bPhrase = sig::vocal (sr, 0.3, 11);
        for (float magic : { 0.25f, 1.0f })
        {
            double tailE[2] {};
            for (int withThrow = 0; withThrow < 2; ++withThrow)
            {
                Rig rig (sr);
                rig.set (ParamIDs::flavour, (float) charm::wide);
                rig.set (ParamIDs::magic, magic);
                rig.set (ParamIDs::autoGain, 0.0f);
                rig.set (ParamIDs::duck, 0.0f);
                const Vec silence ((size_t) (0.75 * sr), 0.0f);
                if (withThrow) rig.set (ParamIDs::throwFx, 1.0f);
                rig.run (silence, silence);
                rig.set (ParamIDs::throwFx, 0.0f);
                const Vec gap ((size_t) (2.0 * sr), 0.0f);
                rig.run (gap, gap);
                Vec x (bPhrase); x.resize ((size_t) (3.0 * sr), 0.0f);
                auto out = rig.run (x, x);
                tailE[withThrow] = rms (out[0], (size_t) (0.6 * sr), (size_t) (3.0 * sr));
            }
            const double d = dbOf (tailE[1] / std::max (tailE[0], 1e-12));
            report ("P16", "Wide: the next phrase's reverb is not lengthened by an earlier THROW (MAGIC " + juce::String (magic, 2) + ")",
                    std::abs (d) < 3.0, juce::String (d, 1) + " dB tail vs no throw");
        }
    }
    {
        // a Surprise landing in the middle of a knob drag keeps the drag's start reachable by undo
        Rig rig (sr);
        auto& um = rig.p->getUndoManager();
        um.clearUndoHistory();
        auto* mixP = rig.p->getAPVTS().getParameter (ParamIDs::mix);
        const float start = mixP->getValue();
        mixP->beginChangeGesture();
        mixP->setValueNotifyingHost (0.6f);
        rig.p->surprise (false);
        mixP->setValueNotifyingHost (0.5f);
        mixP->endChangeGesture();
        while (um.canUndo()) um.undo();
        report ("P16", "a compound edit during a knob drag keeps the drag undoable", std::abs (mixP->getValue() - start) < 1e-6f,
                "Mix " + juce::String (mixP->getValue(), 3) + " vs " + juce::String (start, 3));
    }
    {
        // a session naming a preset that is not on this machine selects nothing (and keeps the name)
        Rig a;
        juce::MemoryBlock st;
        a.p->getStateInformation (st);
        auto xml = juce::AudioProcessor::getXmlFromBinary (st.getData(), (int) st.getSize());
        xml->setAttribute ("presetName", "Somebody Else's Sound");
        xml->setAttribute ("presetFactory", false);
        xml->setAttribute ("preset", 13);
        juce::MemoryBlock st2;
        juce::AudioProcessor::copyXmlToBinary (*xml, st2);
        Rig b;
        b.p->setStateInformation (st2.getData(), (int) st2.getSize());
        auto& pm = b.p->getPresets();
        juce::MemoryBlock st3;
        b.p->getStateInformation (st3);
        auto back = juce::AudioProcessor::getXmlFromBinary (st3.getData(), (int) st3.getSize());
        report ("P16", "a missing preset is shown by name, not replaced by another one",
                pm.isDetached() && pm.getCurrentName() == "Somebody Else's Sound" && back->getStringAttribute ("presetName") == "Somebody Else's Sound",
                pm.getCurrentName());
        xml->removeAttribute ("presetName");
        juce::AudioProcessor::copyXmlToBinary (*xml, st2);
        Rig c;
        c.p->setStateInformation (st2.getData(), (int) st2.getSize());
        report ("P16", "an old session's index into the user list is not trusted", c.p->getPresets().isDetached(),
                c.p->getPresets().getCurrentName());
        c.p->getPresets().load (2);
        report ("P16", "loading a preset ends the detached state", ! c.p->getPresets().isDetached());
    }

    // ---- third review round
    {
        // MAGIC 0 stays linear while Output glides (hot signal vs. the same signal 40 dB down, scaled back)
        double worst = -300;
        for (int startAtMinus6 = 0; startAtMinus6 < 2; ++startAtMinus6)
        {
            std::vector<Vec> outs;
            for (float amp : { 1.41f, 0.0141f })
            {
                Rig rig (sr);
                rig.set (ParamIDs::magic, 0.0f);
                rig.set (ParamIDs::autoGain, 0.0f);
                if (startAtMinus6) { rig.set (ParamIDs::output, -6.0f); rig.p->reset(); }
                const auto in = sine (sr, 1.0, 440.0, amp);
                auto a = rig.run (slice (in, 0, 24576), slice (in, 0, 24576));
                rig.set (ParamIDs::output, startAtMinus6 ? 0.0f : -6.0f);
                auto b = rig.run (slice (in, 24576, in.size()), slice (in, 24576, in.size()));
                Vec all (a[0]); all.insert (all.end(), b[0].begin(), b[0].end());
                outs.push_back (all);
            }
            for (size_t i = 0; i < outs[0].size(); ++i)
                worst = std::max (worst, dbOf (std::abs (outs[0][i] - outs[1][i] * 100.0f)));
        }
        report ("P16", "MAGIC 0 stays linear while Output glides (+3 dBFS sine)", worst < -90.0, juce::String (worst, 1) + " dBFS");
    }
    {
        // a preset load landing in the middle of a Tone drag: undoing everything gets back to the start
        Rig rig (sr);
        auto& um = rig.p->getUndoManager();
        um.clearUndoHistory();
        std::vector<float> start;
        for (auto* prm : rig.p->getParameters()) start.push_back (prm->getValue());
        auto* toneP = rig.p->getAPVTS().getParameter (ParamIDs::tone);
        toneP->beginChangeGesture();
        toneP->setValueNotifyingHost (toneP->convertTo0to1 (0.4f));
        rig.p->getPresets().load (1);
        toneP->setValueNotifyingHost (toneP->convertTo0to1 (0.2f));
        toneP->endChangeGesture();
        int steps = 0;
        while (um.canUndo() && steps < 10) { rig.p->undo(); ++steps; }
        bool same = true;
        for (int k = 0; k < rig.p->getParameters().size(); ++k)
            same = same && std::abs (rig.p->getParameters()[k]->getValue() - start[(size_t) k]) < 1e-6f;
        report ("P16", "a preset load during a drag of a parameter it sets: undo all = start", same, juce::String (steps) + " steps");
    }
    {
        // the detached state survives a save, and Next from it starts at the top of the list
        Rig a;
        juce::MemoryBlock st;
        a.p->getStateInformation (st);
        auto xml = juce::AudioProcessor::getXmlFromBinary (st.getData(), (int) st.getSize());
        xml->removeAttribute ("presetName");
        xml->setAttribute ("preset", 13);
        juce::MemoryBlock st2;
        juce::AudioProcessor::copyXmlToBinary (*xml, st2);
        Rig b;
        b.p->setStateInformation (st2.getData(), (int) st2.getSize());
        juce::MemoryBlock st3;
        b.p->getStateInformation (st3);
        Rig c;
        c.p->setStateInformation (st3.getData(), (int) st3.getSize());
        report ("P16", "a detached session stays detached after save and reopen", c.p->getPresets().isDetached(), c.p->getPresets().getCurrentName());
        c.p->getPresets().next();
        report ("P16", "Next from a detached session loads the first preset", ! c.p->getPresets().isDetached() && c.p->getPresets().getCurrentIndex() == 0);
    }
    {
        // Wide: a throw still rings out for seconds in silence (the decay hold lets go only on new input)
        const auto phrase = sig::vocal (sr, 1.0, 7);
        Vec in (phrase); in.resize ((size_t) (sr * 4.0), 0.0f);
        double late[2] {};
        for (int k = 0; k < 2; ++k)
        {
            Rig rig (sr);
            rig.set (ParamIDs::flavour, (float) charm::wide);
            rig.set (ParamIDs::magic, 0.15f);
            rig.set (ParamIDs::autoGain, 0.0f);
            const size_t half = (size_t) (0.9 * sr);
            if (k == 1) rig.set (ParamIDs::throwFx, 1.0f);
            rig.run (slice (in, 0, half), slice (in, 0, half));
            rig.set (ParamIDs::throwFx, 0.0f);
            auto b = rig.run (slice (in, half, in.size()), slice (in, half, in.size()));
            late[k] = rms (b[0], (size_t) (1.0 * sr), (size_t) (2.0 * sr));
        }
        const double d = dbOf (late[1] / std::max (late[0], 1e-12));
        report ("P16", "Wide THROW still rings 1-2 s after release", d > 20.0, juce::String (d, 1) + " dB over no throw");
    }

    {
        // a host restoring state on another thread while the UI reads the preset name (was a heap corruption)
        Rig rig;
        auto& pm = rig.p->getPresets();
        std::atomic<bool> stop { false };
        std::thread restorer ([&]
        {
            int k = 0;
            while (! stop.load())
                pm.restoreCurrent ((k++ & 1) ? "A Sound That Is Not Here" : "Another Missing Sound", false, -1);
        });
        size_t chars = 0;
        const auto t0 = juce::Time::getMillisecondCounterHiRes();
        while (juce::Time::getMillisecondCounterHiRes() - t0 < 1000.0)
            chars += (size_t) pm.getCurrentName().length() + (size_t) pm.getDetached().name.length();
        stop = true;
        restorer.join();
        report ("P16", "preset name read while another thread restores state (1 s stress)", chars > 0, juce::String ((juce::int64) chars) + " chars read");
    }

    report ("P16", "reported tail covers the worst case (>= 60 s)", Rig().p->getTailLengthSeconds() >= 60.0);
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
        { "P16", p16Review },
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
