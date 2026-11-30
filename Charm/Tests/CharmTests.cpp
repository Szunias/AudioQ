/*
    CHARM processor test suite: measured, not just "does it run".

      P1  transparency at MAGIC 0 (every flavour)                P9  CPU per flavour (MAGIC 1, 48 kHz / 512)
      P2  every flavour x MAGIC x TONE: finite, bounded, no DC    P10 no heap allocation in processBlock
      P3  loudness match (auto gain) per flavour                  P11 state round trip, presets, undo
      P4  tempo sync: echo lands on the beat division             P12 Listen assistant end to end (+ undo)
      P5  THROW sends a phrase and the tail rings out             P13 sample rates 8 .. 192 kHz (none repaired, echo on time)
      P6  bypass: exact when bypassed, click-free crossfade       P14 automation torture (sweeps + flavour hops)
      P7  mono -> mono, mono -> stereo layouts                    P15 editor renders + paint time (snapshots)
      P8  Mix-Ready ducking reduces wet under the dry signal      P16 regressions of the review rounds
                                                                  P17 editor: local dialogs, preset rescans, menus,
                                                                      keyboard access, repaint areas, tooltips

    Usage: CharmTests [--quick] [filter]
*/

#include "PluginProcessor.h"
#include "PluginEditor.h"
#include "CharmSignals.h"
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <ctime>
#include <thread>
#include <new>
#include <typeinfo>
#if JUCE_LINUX
 #include <dlfcn.h>
#endif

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
// Metrics a NaN cannot hide behind: std::max (m, NaN) keeps m, so an all-NaN output would otherwise read as
// silent (peak 0) or identical (max difference 0, i.e. -600 dBFS) and pass every identity / silence check.
double peak (const Vec& v)
{
    double p = 0;
    for (auto x : v) p = std::isfinite (x) ? std::max (p, (double) std::abs (x)) : INFINITY;
    return p;
}
/** max |a[i] - b[i]| over the first n samples (inf if either side is not finite). */
double maxAbsDiff (const Vec& a, const Vec& b, size_t n, size_t offsetB = 0)
{
    double m = 0;
    for (size_t i = 0; i < n; ++i)
    {
        const double d = std::abs ((double) a[i] - (double) b[i + offsetB]);
        m = std::isfinite (d) ? std::max (m, d) : INFINITY;
    }
    return m;
}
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
        const double err = std::max (maxAbsDiff (out[0], in, in.size()), maxAbsDiff (out[1], in, in.size()));
        report ("P1", juce::String ("MAGIC 0 is transparent: ") + charm::flavourName (f), dbOf (err) < -90.0,
                "max deviation " + juce::String (dbOf (err), 1) + " dBFS");
    }
}

void p2Grid()
{
    const double sr = 48000.0;
    const auto in = sig::fullMix (sr, quick ? 1.5 : 3.0);
    int bad = 0, runs = 0;
    uint32_t repaired = 0;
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
                repaired += rig.p->getRepairedSampleCount();   // the output stage zeroes NaN / inf: "finite" alone cannot fail
                if (! finite (out[0]) || ! finite (out[1]) || pk > 1.0 || std::abs (dc) > 0.01 || rig.p->getRepairedSampleCount() != 0) ++bad;
            }
    report ("P2", "flavour x MAGIC x TONE grid: finite, <= 0 dBFS, no DC, nothing repaired", bad == 0,
            juce::String (runs) + " runs, worst peak " + juce::String (dbOf (worstPeak), 1) + " dBFS, worst DC " + juce::String (worstDc, 4)
                + ", " + juce::String ((juce::int64) repaired) + " samples repaired");
}

/** BS.1770 loudness (LUFS) of L/R over [from, end): one meter window spanning exactly that part. */
double lufsFrom (const Vec& L, const Vec& R, size_t from, double sr)
{
    charm::LoudnessMeter m;
    m.prepare (sr, (double) (L.size() - from) / sr);
    m.process (L.data(), R.data(), (int) L.size());
    return m.shortTermLufs();
}

void p3Loudness()
{
    // On a full mix the effect barely moves the level (auto gain off changes it by < 0.2 dB), so a broken auto
    // gain would pass there. A dry vocal with Mix-Ready off gets several LU louder at MAGIC 1 in the reverb
    // flavours: auto gain off must miss by >= 3 LU (the case is valid), on must land within 1 LU.
    const double sr = 48000.0;
    const auto in = sig::vocal (sr, 8.0, 3);
    const size_t a = (size_t) (4.0 * sr);
    const double inLufs = lufsFrom (in, in, a, sr);
    int exercised = 0;
    for (int f = 0; f < charm::numFlavours; ++f)
    {
        double d[2] {};
        for (int ag = 0; ag < 2; ++ag)
        {
            Rig rig (sr);
            rig.set (ParamIDs::flavour, (float) f);
            rig.set (ParamIDs::magic, 1.0f);
            rig.set (ParamIDs::duck, 0.0f);
            rig.set (ParamIDs::autoGain, (float) ag);
            auto out = rig.run (in, in);
            d[ag] = finite (out[0]) && finite (out[1]) ? lufsFrom (out[0], out[1], a, sr) - inLufs : 999.0;
        }
        const bool works = std::abs (d[0]) >= 3.0;
        exercised += works ? 1 : 0;
        report ("P3", juce::String ("auto gain holds the loudness (vocal, MAGIC 1): ") + charm::flavourName (f),
                std::abs (d[1]) <= 1.0 && (! works || std::abs (d[1]) < std::abs (d[0]) - 2.0),
                "out - in " + juce::String (d[1], 2) + " LU (auto gain off: " + juce::String (d[0], 2) + " LU)");
    }
    report ("P3", "the case is valid: >= 2 flavours change the loudness by >= 3 LU on their own", exercised >= 2, juce::String (exercised));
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
        if (! (d <= 0.0) && firstBad == 0) firstBad = i;
        err = std::isfinite (d) ? std::max (err, d) : INFINITY;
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

/** Milliseconds of CPU time used by the calling thread (wall time on Windows, whose thread clock is too coarse):
    timing gates must not count time spent waiting for a core behind other jobs on a busy machine. */
double cpuMs()
{
#if defined (CLOCK_THREAD_CPUTIME_ID)
    timespec ts {};
    if (clock_gettime (CLOCK_THREAD_CPUTIME_ID, &ts) == 0)
        return (double) ts.tv_sec * 1000.0 + (double) ts.tv_nsec * 1.0e-6;
#endif
    return juce::Time::getMillisecondCounterHiRes();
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
        // best of three segments of thread CPU time: a spike from another process cannot fail the gate
        const size_t seg = in.size() / 3;
        double bestMs = 1.0e300;
        for (int k = 0; k < 3; ++k)
        {
            const Vec part (in.begin() + (long) (seg * (size_t) k), in.begin() + (long) (seg * (size_t) (k + 1)));
            const double t0 = cpuMs();
            rig.run (part, part);
            bestMs = std::min (bestMs, cpuMs() - t0);
        }
        const double pct = 100.0 * bestMs / (1000.0 * (double) seg / sr);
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

Vec sine (double sr, double seconds, double hz, float amp);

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
    cases.push_back ({ "drums 95 BPM", sig::drums (sr, 9.0, 95.0, 4) });   // (not the BPM default of 120)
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
        if (juce::String (c.name) == "drums 95 BPM")
            report ("P12", "no host clock (no playhead): detected tempo adopted", std::abs (rig.p->getAPVTS().getRawParameterValue (ParamIDs::bpm)->load() - 95.0f) < 1.5f,
                    juce::String (rig.p->getAPVTS().getRawParameterValue (ParamIDs::bpm)->load(), 1) + " BPM");
        rig.p->getUndoManager().undo();
        report ("P12", "Listen undoes in one step", std::abs (rig.p->getAPVTS().getRawParameterValue (ParamIDs::magic)->load() - 0.9f) < 1e-3f
                                                         && (int) rig.p->getAPVTS().getRawParameterValue (ParamIDs::flavour)->load() == charm::grit);
    }
    {
        // Tempo adoption follows what the host actually delivers, not the SYNC switch alone (SYNC is on in all
        // three): a playhead without a BPM (VST3 hosts without kTempoValid, video editors) adopts like no
        // playhead at all; a host that sends a tempo keeps the BPM parameter where it is.
        const auto drums = sig::drums (sr, 9.0, 95.0, 4);
        for (int hostSendsTempo = 0; hostSendsTempo < 2; ++hostSendsTempo)
        {
            Rig rig (sr);
            rig.head.hasTempo = hostSendsTempo != 0;
            rig.head.bpm = 120.0;
            rig.run (drums, drums);
            rig.p->startListening();
            const bool done = waitFor ([&] { return rig.p->getListenState() == CharmAudioProcessor::ListenState::done; }, 5.0);
            waitFor ([] { return false; }, 0.1);
            const auto rep = rig.p->getLastReport();
            const float bpm = rig.p->getAPVTS().getRawParameterValue (ParamIDs::bpm)->load();
            const bool heard = done && rep.bpmConfidence >= 0.35f && std::abs (rep.bpm - 95.0f) < 1.5f;   // adoption was on offer
            const juce::String detail = "heard " + juce::String (rep.bpm, 1) + " BPM (confidence " + juce::String (rep.bpmConfidence, 2)
                                        + "), BPM parameter " + juce::String (bpm, 1);
            if (hostSendsTempo)
                report ("P12", "host sends a tempo (SYNC on): the BPM parameter is left alone", heard && std::abs (bpm - 120.0f) < 1.0e-3f, detail);
            else
                report ("P12", "playhead without a tempo (SYNC on): detected tempo adopted", heard && std::abs (bpm - 95.0f) < 1.5f, detail);
        }
    }
    {
        // Cancel while an analysis is in flight: the result must not be applied when the analysis returns
        // (holding the analysis lock stands in for a slow analysis on a loaded machine)
        Rig rig (sr, 512, 2, 2, false);
        rig.set (ParamIDs::flavour, (float) charm::grit);
        rig.set (ParamIDs::magic, 0.9f);
        const auto drums = sig::drums (sr, 9.0, 120.0, 4);
        rig.run (drums, drums);
        rig.p->getUndoManager().clearUndoHistory();
        {
            const juce::ScopedLock sl (rig.p->getAnalysisLockForTests());
            rig.p->startListening();
            juce::Thread::sleep (300);   // the Listen thread wakes and blocks in its analysis
            rig.p->cancelListening();
        }
        waitFor ([] { return false; }, 0.8);   // the analysis returns; any async update runs
        const auto state = rig.p->getListenState();
        const float magic = rig.p->getAPVTS().getRawParameterValue (ParamIDs::magic)->load();
        const int flavour = (int) std::lround (rig.p->getAPVTS().getRawParameterValue (ParamIDs::flavour)->load());
        report ("P12", "Cancel during an analysis: nothing is applied", state == CharmAudioProcessor::ListenState::idle
                    && std::abs (magic - 0.9f) < 1e-4f && flavour == charm::grit && ! rig.p->getUndoManager().canUndo(),
                "state " + juce::String ((int) state) + ", MAGIC " + juce::String (magic, 2) + ", flavour " + juce::String (flavour)
                    + ", undo '" + rig.p->getUndoManager().getUndoDescription() + "'");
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
        report ("P12", "Listen on silence reports that it heard nothing", failed
                    && rig.p->getListenFailure() == CharmAudioProcessor::ListenFailure::noSignal, rig.p->getListenMessage());
    }

    // After the press (silent history), Listen waits until the music has played for 3 s since its first sound,
    // pauses included: sparse parts and phrases with breaths get an answer, not "no signal". Audio is fed in
    // 0.25 s chunks with short pauses so the Listen thread sees it arrive.
    const auto feedUntilAnswer = [] (Rig& rig, const Vec& audio, double maxSeconds)
    {
        const size_t chunk = (size_t) (0.25 * rig.sr);
        double fed = 0.0;
        for (size_t pos = 0; fed < maxSeconds; pos += chunk, fed += 0.25)
        {
            Vec part (chunk, 0.0f);
            for (size_t i = 0; i < chunk && pos + i < audio.size(); ++i) part[i] = audio[pos + i];
            rig.run (part, part);
            waitFor ([] { return false; }, 0.06);
            const auto st = rig.p->getListenState();
            if (st == CharmAudioProcessor::ListenState::done || st == CharmAudioProcessor::ListenState::failed) break;
        }
        waitFor ([&] { return rig.p->getListenState() != CharmAudioProcessor::ListenState::listening; }, 1.0);
        return std::make_pair (rig.p->getListenState(), fed);
    };
    {
        // a dry snare-like hit (0.3 s of decaying noise) every 1.33 s: about a quarter of the time has signal
        Rig rig (sr, 512, 2, 2, false);
        Vec sparse ((size_t) (8.0 * sr), 0.0f);
        juce::Random rnd (11);
        for (double t0 = 0.0; t0 < 8.0; t0 += 1.333)
            for (size_t i = 0; i < (size_t) (0.3 * sr); ++i)
            {
                const size_t k = (size_t) (t0 * sr) + i;
                if (k < sparse.size()) sparse[k] = 0.5f * (rnd.nextFloat() * 2.0f - 1.0f) * std::exp (-(float) i / (float) (0.05 * sr));
            }
        rig.p->startListening();
        const auto [state, fed] = feedUntilAnswer (rig, sparse, 10.0);
        report ("P12", "Listen answers sparse material (a hit every 1.33 s)", state == CharmAudioProcessor::ListenState::done,
                "state " + juce::String ((int) state) + " after " + juce::String (fed, 2) + " s");
    }
    {
        // a 2 s phrase, then a 4 s breath: answered from the phrase, not "no signal" after the pause
        Rig rig (sr, 512, 2, 2, false);
        auto phrase = sig::vocal (sr, 2.0, 7);
        phrase.resize ((size_t) (6.0 * sr), 0.0f);
        rig.p->startListening();
        const auto [state, fed] = feedUntilAnswer (rig, phrase, 7.0);
        report ("P12", "Listen answers a phrase followed by a pause", state == CharmAudioProcessor::ListenState::done,
                "state " + juce::String ((int) state) + " after " + juce::String (fed, 2) + " s");
    }
    {
        // a click (0.3 s of loud noise) and then silence: never enough to decide - the settings stay as they were
        Rig rig (sr, 512, 2, 2, false);
        rig.set (ParamIDs::flavour, (float) charm::grit);
        rig.set (ParamIDs::magic, 0.9f);
        Vec burst ((size_t) (8.0 * sr), 0.0f);
        juce::Random rnd (5);
        for (size_t i = 0; i < (size_t) (0.3 * sr); ++i) burst[i] = 0.3f * (rnd.nextFloat() * 2.0f - 1.0f);
        rig.p->startListening();
        const auto [state, fed] = feedUntilAnswer (rig, burst, 8.0);
        const float magic = rig.p->getAPVTS().getRawParameterValue (ParamIDs::magic)->load();
        report ("P12", "a click followed by silence is not enough: Listen fails and changes nothing",
                state == CharmAudioProcessor::ListenState::failed && rig.p->getListenFailure() == CharmAudioProcessor::ListenFailure::notEnough
                    && std::abs (magic - 0.9f) < 1.0e-4f,
                "state " + juce::String ((int) state) + " after " + juce::String (fed, 2) + " s, MAGIC " + juce::String (magic, 2));
    }
    {
        // audible to the signal gate (peaks above -60 dBFS) but below the analyser's -60 dBFS RMS floor: it never
        // becomes readable, and the failure says so instead of claiming nothing arrived
        Rig rig (sr, 512, 2, 2, false);
        const auto faint = sine (sr, 14.0, 1000.0, 0.0012f);
        rig.p->startListening();
        const auto [state, fed] = feedUntilAnswer (rig, faint, 14.0);
        report ("P12", "Listen on a signal too quiet to read reports 'not enough', not 'no signal'",
                state == CharmAudioProcessor::ListenState::failed && rig.p->getListenFailure() == CharmAudioProcessor::ListenFailure::notEnough,
                "state " + juce::String ((int) state) + " after " + juce::String (fed, 2) + " s: " + rig.p->getListenMessage());
    }
}

void p13Rates()
{
    // 8 and 11.025 kHz (voice, telephony, game audio projects) put Mix-Ready's 6 kHz crossover above Nyquist
    for (double sr : { 8000.0, 11025.0, 22050.0, 44100.0, 88200.0, 96000.0, 192000.0 })
    {
        {
            // every flavour at the default MAGIC and at 1: finite and bounded, and (since the output stage turns NaN /
            // inf into 0 and the knee holds a runaway under 0 dBFS, which alone would pass a diverging module) nothing
            // repaired, no sample dropped to 0 and the full mix's level kept (auto gain on)
            const auto in = sig::fullMix (sr, 1.5);
            int bad = 0, runs = 0;
            size_t zeroed = 0;
            uint32_t repaired = 0;
            double worstLevel = 0;
            for (int f = 0; f < charm::numFlavours; ++f)
                for (float m : { 0.4f, 1.0f })
                {
                    Rig rig (sr, 256);
                    rig.set (ParamIDs::flavour, (float) f);
                    rig.set (ParamIDs::magic, m);
                    auto out = rig.run (in, in);
                    ++runs;
                    size_t z = 0;
                    for (size_t i = 0; i < in.size(); ++i)   // (|x| > 0 rather than x != 0: -Wfloat-equal)
                        if (std::abs (in[i]) > 0.0f) z += (std::abs (out[0][i]) > 0.0f ? 0u : 1u) + (std::abs (out[1][i]) > 0.0f ? 0u : 1u);
                    const double level = std::max (std::abs (dbOf (rms (out[0]) / rms (in))), std::abs (dbOf (rms (out[1]) / rms (in))));
                    worstLevel = std::isfinite (level) ? std::max (worstLevel, level) : INFINITY;
                    zeroed += z;
                    repaired += rig.p->getRepairedSampleCount();
                    if (! finite (out[0]) || ! finite (out[1]) || peak (out[0]) > 1.0 || peak (out[1]) > 1.0
                        || rig.p->getRepairedSampleCount() != 0 || z != 0 || ! (level < 1.5)) ++bad;
                }
            report ("P13", "sample rate " + juce::String (sr / 1000.0, 3) + " kHz: every flavour finite, <= 0 dBFS, nothing repaired, level kept", bad == 0,
                    juce::String (runs - bad) + " of " + juce::String (runs) + " runs; " + juce::String ((juce::int64) repaired) + " repaired, "
                        + juce::String ((juce::int64) zeroed) + " zeroed, worst out/in " + juce::String (worstLevel, 2) + " dB");
        }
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
        report ("P13", "sample rate " + juce::String (sr / 1000.0, 3) + " kHz: bounded, echo on time", ok && std::abs (ms - 375.0) < 3.0,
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
    const uint32_t repaired = rig.p->getRepairedSampleCount();   // (a repaired NaN would leave as a finite 0)
    report ("P14", "automation torture: sweeps, flavour hops, throws (nothing repaired)", ok && pk <= 1.0 && repaired == 0,
            "peak " + juce::String (dbOf (pk), 1) + " dBFS, " + juce::String ((juce::int64) repaired) + " samples repaired");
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
        auto file = save (*ed, "charm_" + juce::String (charm::flavourName (f)).removeCharacters (" ").toLowerCase() + ".png");
        report ("P15", juce::String ("editor renders: ") + charm::flavourName (f), file.existsAsFile(), file.getFullPathName());
        if (f == 0)
        {
            // the Listen result card (Listen sets the flavour, so this comes after the Tape Echo snapshot)
            rig.p->startListening();
            waitFor ([&] { return rig.p->getListenState() == CharmAudioProcessor::ListenState::done; }, 3.0);
            waitFor ([] { return false; }, 0.1);
            if (ce != nullptr) for (int k = 0; k < 30; ++k) ce->refreshFromProcessor();
            auto done = save (*ed, "charm_listen_done.png", 2.0f);
            report ("P15", "Listen result renders", done.existsAsFile(), done.getFullPathName());
        }

        if (f == 1)
        {
            auto f2 = save (*ed, "charm_dream_2x.png", 2.0f);
            report ("P15", "editor renders at 2x", f2.existsAsFile(), f2.getFullPathName());
            // paint into one preallocated image, like a host's repaint (no per-frame image allocation)
            juce::Image frame (juce::Image::ARGB, ed->getWidth(), ed->getHeight(), true);
            // thread CPU time per frame; the gate takes the best of three batch medians, so a stretch of heavy load
            // from other processes (which also slows the thread itself through shared cores) cannot fail it
            const int frames = 30;
            double avg = 1.0e300, best = 1.0e300;
            for (int batch = 0; batch < 3; ++batch)
            {
                std::vector<double> times;
                for (int i = 0; i < frames / 3; ++i)
                {
                    if (ce != nullptr) ce->refreshFromProcessor();
                    const double f0 = cpuMs();
                    {
                        juce::Graphics g (frame);
                        ed->paintEntireComponent (g, true);
                    }
                    times.push_back (cpuMs() - f0);
                }
                std::sort (times.begin(), times.end());
                avg = std::min (avg, times[times.size() / 2]);
                best = std::min (best, times.front());
            }
            std::printf ("    editor frame: best batch median %.2f ms, best frame %.2f ms\n", avg, best);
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
        // the Listen key's other states, for visual checks: listening (part way through music) and nothing heard.
        // Progress counts only audio with signal: 2 s of silence leave it at 0, 1.2 s of music take it to 40 % of the
        // 3 s of fresh audio Listen waits for once the history (silent here) did not answer.
        Rig rig (sr);
        std::unique_ptr<juce::AudioProcessorEditor> ed (rig.p->createEditor());
        auto* ce = dynamic_cast<CharmAudioProcessorEditor*> (ed.get());
        rig.p->startListening();
        const Vec silence ((size_t) (2.0 * sr), 0.0f);
        rig.run (silence, silence);
        waitFor ([] { return false; }, 0.4);
        const float afterSilence = rig.p->getListenProgress();
        const auto music = sig::fullMix (sr, 1.2);
        rig.run (music, music);
        waitFor ([] { return false; }, 0.4);
        const float afterMusic = rig.p->getListenProgress();
        report ("P15", "Listen progress counts only audio with signal", afterSilence < 0.01f && std::abs (afterMusic - 0.4f) < 0.05f,
                juce::String (afterSilence, 2) + " after 2 s of silence, " + juce::String (afterMusic, 2) + " after 1.2 s of music");
        if (ce != nullptr) for (int k = 0; k < 12; ++k) ce->refreshFromProcessor();
        const bool listening = rig.p->getListenState() == CharmAudioProcessor::ListenState::listening;
        auto f1 = save (*ed, "charm_listening.png", 2.0f);
        report ("P15", "Listen key renders while listening", listening && f1.existsAsFile(), f1.getFullPathName());
    }
    {
        // nothing heard: silence only (music followed by silence is answered from the music, by design)
        Rig rig (sr);
        std::unique_ptr<juce::AudioProcessorEditor> ed (rig.p->createEditor());
        auto* ce = dynamic_cast<CharmAudioProcessorEditor*> (ed.get());
        rig.p->startListening();
        const Vec silence ((size_t) (4.0 * sr), 0.0f);
        rig.run (silence, silence);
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
                const double err = std::max (maxAbsDiff (out[0], in, in.size()), maxAbsDiff (out[1], in, in.size()));
                worst = std::max (worst, std::isfinite (err) ? dbOf (err) : INFINITY);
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
        const double err = maxAbsDiff (outs[0], outs[1], outs[0].size());
        report ("P16", "2048-sample host blocks == 4 x 512 (prepared for 512)", dbOf (err) < -100.0 && finite (outs[0]), juce::String (dbOf (err), 1) + " dB");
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
            for (auto* prm : a.getParameters())   // (THROW is momentary: a session restores it released)
                if (prm != a.getBypassParameter() && prm != a.getAPVTS().getParameter (ParamIDs::throwFx))
                    prm->setValueNotifyingHost (r.nextFloat());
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
            if (! (d <= 1e-7) && first < 0) first = (int) i;
            err = std::isfinite (d) ? std::max (err, d) : INFINITY;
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
            {
                const double d = std::abs (outs[0][i] - outs[1][i] * 100.0f);
                worst = std::isfinite (d) ? std::max (worst, dbOf (d)) : INFINITY;
            }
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

    // ---- fourth review round
    {
        // the metrics above see a NaN: an all-NaN "output" is neither silent nor identical to its input
        const Vec in (64, 0.5f), nanOut (64, std::numeric_limits<float>::quiet_NaN());
        report ("P16", "peak / max-difference metrics flag NaN output (no -600 dBFS pass)",
                ! (dbOf (peak (nanOut)) < -120.0) && ! (dbOf (maxAbsDiff (nanOut, in, in.size())) < -90.0));
    }
    {
        // the Output trim applies from the first sample after prepareToPlay() and after reset() (it used to
        // glide from unity over 20 ms: the first block of a bounce or a transport restart up to 24 dB too loud)
        const auto tone = sine (sr, 0.2, 1000.0, 0.5f);   // -6 dBFS
        double worst = 0;
        juce::String at;
        for (float outDb : { -24.0f, 12.0f })
            for (int ag = 0; ag < 2; ++ag)
                for (int viaReset = 0; viaReset < 2; ++viaReset)
                {
                    Rig rig (sr);
                    rig.set (ParamIDs::magic, 0.0f);
                    rig.set (ParamIDs::autoGain, (float) ag);
                    if (viaReset)
                    {
                        rig.run (tone, tone);   // playing at 0 dB, then a new trim and the host's reset (stop / locate)
                        rig.set (ParamIDs::output, outDb);
                        rig.p->reset();
                    }
                    else
                    {
                        rig.set (ParamIDs::output, outDb);
                        rig.p->prepareToPlay (sr, 512);
                    }
                    auto out = rig.run (slice (tone, 0, 512), slice (tone, 0, 512));
                    const double g = dbOf (rms (out[0], 0, 48) / rms (tone, 0, 48));   // the first 1 ms
                    const double e = std::isfinite (g) ? std::abs (g - (double) outDb) : INFINITY;
                    if (e >= worst) { worst = e; at = juce::String (outDb, 0) + " dB " + (viaReset ? "after reset()" : "after prepareToPlay()") + ", first ms at " + juce::String (g, 2) + " dB"; }
                }
        report ("P16", "Output trim applies from the first sample (prepare / reset, auto gain on / off)", worst < 0.1, "worst: " + at);
    }
    {
        // a host restoring a session on another thread: the old session's undo steps must not survive into it
        Rig src;
        src.set (ParamIDs::magic, 0.1f);
        juce::MemoryBlock st;
        src.p->getStateInformation (st);
        Rig rig;
        auto& um = rig.p->getUndoManager();
        um.clearUndoHistory();
        auto* magicP = rig.p->getAPVTS().getParameter (ParamIDs::magic);
        magicP->beginChangeGesture(); magicP->setValueNotifyingHost (0.9f); magicP->endChangeGesture();
        const bool hadStep = um.canUndo();
        std::thread host ([&] { rig.p->setStateInformation (st.getData(), (int) st.getSize()); });
        host.join();
        waitFor ([&] { return ! um.canUndo(); }, 1.0);
        report ("P16", "a state restored off the message thread clears the undo history", hadStep && ! um.canUndo(),
                "MAGIC " + juce::String (rig.p->getAPVTS().getRawParameterValue (ParamIDs::magic)->load(), 2)
                    + ", undo '" + um.getUndoDescription() + "'");
    }
    {
        // THROW is momentary: a session saved while it is held reopens with it released (new and old sessions)
        Rig a;
        a.set (ParamIDs::throwFx, 1.0f);
        juce::MemoryBlock st;
        a.p->getStateInformation (st);
        Rig b;
        b.p->setStateInformation (st.getData(), (int) st.getSize());
        const float fromNew = b.p->getAPVTS().getRawParameterValue (ParamIDs::throwFx)->load();
        auto xml = juce::AudioProcessor::getXmlFromBinary (st.getData(), (int) st.getSize());
        for (auto* e : xml->getChildWithTagNameIterator ("PARAM"))
            if (e->getStringAttribute ("id") == ParamIDs::throwFx) e->setAttribute ("value", 1.0);   // as older versions saved it
        juce::MemoryBlock old;
        juce::AudioProcessor::copyXmlToBinary (*xml, old);
        Rig c;
        c.p->setStateInformation (old.getData(), (int) old.getSize());
        const float fromOld = c.p->getAPVTS().getRawParameterValue (ParamIDs::throwFx)->load();
        report ("P16", "THROW is not restored latched from a session", fromNew < 0.5f && fromOld < 0.5f,
                "new session " + juce::String (fromNew, 0) + ", old session " + juce::String (fromOld, 0));
    }

    // ---- fifth review round
    {
        // The first block after prepare / reset starts the dry width at its target as well. MAGIC 0 cannot show it
        // (the width there is 1, its reset value): MAGIC 1 in flavours that widen the body, with a side signal above
        // the 180 Hz mono split. Reference: the same block after the processor idled at these settings.
        const size_t len = 512, win = 48;   // the first 1 ms
        Vec inL (len), inR (len);
        for (size_t i = 0; i < len; ++i)
        {
            const double t = (double) i / sr;
            const float mid = 0.25f * (float) std::sin (juce::MathConstants<double>::twoPi * 440.0 * t + 0.7);
            const float side = 0.15f * (float) std::sin (juce::MathConstants<double>::twoPi * 2500.0 * t + 0.3);
            inL[i] = mid + side; inR[i] = mid - side;
        }
        auto sideToMidDb = [win] (const Vec& L, const Vec& R)
        {
            double m = 0, d = 0;
            for (size_t i = 0; i < win; ++i) { const double a = 0.5 * (L[i] + R[i]), b = 0.5 * (L[i] - R[i]); m += a * a; d += b * b; }
            return 10.0 * std::log10 ((d + 1e-30) / (m + 1e-30));
        };
        double worst = 0;
        juce::String at;
        for (int f : { (int) charm::crystal, (int) charm::wide })
        {
            auto setUp = [f] (Rig& r, float magic) { r.set (ParamIDs::flavour, (float) f); r.set (ParamIDs::magic, magic); };
            Rig ref (sr);
            setUp (ref, 1.0f);
            ref.run (Vec ((size_t) (0.5 * sr), 0.0f), Vec ((size_t) (0.5 * sr), 0.0f));
            auto o = ref.run (inL, inR);
            const double want = sideToMidDb (o[0], o[1]);

            Rig prepared (sr);
            setUp (prepared, 1.0f);
            prepared.p->prepareToPlay (sr, 512);
            o = prepared.run (inL, inR);
            const double afterPrepare = sideToMidDb (o[0], o[1]);

            Rig used (sr);
            setUp (used, 0.0f);   // width 1 until the host's reset
            const auto mix = sig::fullMix (sr, 0.5);
            used.run (mix, mix);
            used.set (ParamIDs::magic, 1.0f);
            used.p->reset();
            o = used.run (inL, inR);
            const double afterReset = sideToMidDb (o[0], o[1]);

            for (double got : { afterPrepare, afterReset })
            {
                const double e = std::isfinite (got) ? std::abs (got - want) : INFINITY;
                if (e >= worst) { worst = e; at = juce::String (charm::flavourName (f)) + ": side/mid " + juce::String (got, 2) + " dB vs settled " + juce::String (want, 2); }
            }
        }
        report ("P16", "the dry width applies from the first sample (MAGIC 1, prepare / reset)", worst < 0.05, "worst: " + at);
    }
    {
        // A NaN / inf burst from upstream (a broken plugin before CHARM) leaves as silence, never as NaN / inf, is
        // counted, and leaves no module poisoned: the rest of the take plays at the clean render's level
        const auto clean = sig::fullMix (sr, 2.0);
        Vec dirty (clean);
        const size_t burst = 64;
        for (size_t i = 24000; i < 24000 + burst; ++i)
            dirty[i] = (i & 1) ? std::numeric_limits<float>::quiet_NaN() : std::numeric_limits<float>::infinity();
        bool ok = true;
        double worstTail = 0;
        uint32_t most = 0;
        for (int f = 0; f < charm::numFlavours; ++f)
        {
            Rig a (sr), b (sr);
            for (auto* r : { &a, &b }) { r->set (ParamIDs::flavour, (float) f); r->set (ParamIDs::magic, 0.6f); }
            const auto o = a.run (dirty, dirty);
            const auto ref = b.run (clean, clean);
            const uint32_t fixedCount = a.p->getRepairedSampleCount();
            const double tail = dbOf (rms (o[0], (size_t) sr) / rms (ref[0], (size_t) sr));   // the last second
            ok = ok && finite (o[0]) && finite (o[1]) && fixedCount >= burst && fixedCount <= 4 * burst
                    && b.p->getRepairedSampleCount() == 0 && std::abs (tail) < 0.5;
            worstTail = std::isfinite (tail) ? std::max (worstTail, std::abs (tail)) : INFINITY;
            most = std::max (most, fixedCount);
        }
        report ("P16", "a NaN / inf burst at the input leaves as silence (counted); nothing stays poisoned", ok,
                "up to " + juce::String ((juce::int64) most) + " samples repaired (burst " + juce::String ((int) burst) + " x 2 channels), last second within "
                    + juce::String (worstTail, 2) + " dB of a clean render");
    }
}

//==============================================================================
// P17: editor regressions (dialogs, presets across instances, menus, keyboard, repaint areas, tooltips)
juce::Component* findByTitle (juce::Component& root, const juce::String& title)
{
    if (root.getTitle() == title) return &root;
    for (auto* c : root.getChildren())
        if (auto* f = findByTitle (*c, title)) return f;
    return nullptr;
}
juce::Component* findByName (juce::Component& root, const juce::String& name)
{
    if (root.getName() == name) return &root;
    for (auto* c : root.getChildren())
        if (auto* f = findByName (*c, name)) return f;
    return nullptr;
}
template <typename T> T* findOfType (juce::Component& root)
{
    if (auto* t = dynamic_cast<T*> (&root)) return t;
    for (auto* c : root.getChildren())
        if (auto* f = findOfType<T> (*c)) return f;
    return nullptr;
}
void click (juce::Component* c)
{
    if (auto* b = dynamic_cast<juce::Button*> (c))
        if (b->onClick) b->onClick();
}
bool hasPreset (PresetManager& pm, const juce::String& name)
{
    for (int i = pm.getNumFactoryPresets(); i < pm.getNumPresets(); ++i)
        if (pm.getPreset (i).name == name) return true;
    return false;
}
/** Collects the rectangles a component asks to have repainted (JUCE hands every repaint to the cached image). */
struct DirtyRecorder : juce::CachedComponentImage
{
    juce::RectangleList<int> dirty;
    bool all = false;
    void paint (juce::Graphics&) override {}
    bool invalidateAll() override { all = true; return true; }
    bool invalidate (const juce::Rectangle<int>& r) override { dirty.add (r); return true; }
    void releaseResources() override {}
};

void p17Editor()
{
    const double sr = 48000.0;
    auto pump = [] (double seconds) { waitFor ([] { return false; }, seconds); };

    // ---- this part saves and deletes presets: into the suite's scratch folder (set up in main), never into the
    //      real user library, which a CHARM open in a DAW on this machine reads (and where an aborted run would
    //      leave them behind)
    {
        const auto library = juce::File::getSpecialLocation (juce::File::userApplicationDataDirectory)
                                 .getChildFile ("Szunio").getChildFile ("CHARM").getChildFile ("Presets");
        const auto folder = PresetManager::getUserPresetFolder();
        report ("P17", "test presets go to a scratch folder, not the user preset library",
                folder != library && ! folder.isAChildOf (library) && folder.isAChildOf (juce::File::getSpecialLocation (juce::File::tempDirectory))
                    && PresetManager::userPresetFileFor ("x").isAChildOf (folder),
                folder.getFullPathName());
    }

    // ---- dialogs are local to their editor (app-modal ones froze every other CHARM instance in the host)
    {
        Rig a (sr), b (sr);
        std::unique_ptr<juce::AudioProcessorEditor> ea (a.p->createEditor()), eb (b.p->createEditor());
        ea->setVisible (true);   // (as a host shows it; hit-testing starts at a visible editor)
        eb->setVisible (true);
        auto* ha = findOfType<HeaderBar> (*ea);
        ha->showSaveDialog();
        auto* dlg = ha->getOpenDialog();
        auto* magic = findOfType<MagicKnob> (*ea);
        const auto atKnob = ea->getComponentAt (ea->getLocalPoint (magic, magic->getLocalBounds().getCentre()));
        report ("P17", "Save dialog blocks only its own editor (not another instance, nothing app-modal)",
                dlg != nullptr && ! eb->isCurrentlyBlockedByAnotherModalComponent() && ! ea->isCurrentlyBlockedByAnotherModalComponent()
                    && ! dlg->isCurrentlyModal() && ea->isParentOf (dlg) && (atKnob == dlg || dlg->isParentOf (atKnob)),
                juce::String ("other editor blocked: ") + (eb->isCurrentlyBlockedByAnotherModalComponent() ? "yes" : "no"));

        // keyboard: Return in the name field saves, Escape cancels (nothing written)
        const auto tag = "CharmTests " + juce::String::toHexString (juce::Random::getSystemRandom().nextInt());
        const auto saved = PresetManager::userPresetFileFor (tag + " Return"), cancelled = PresetManager::userPresetFileFor (tag + " Escape");
        auto* field = dlg != nullptr ? findOfType<juce::TextEditor> (*dlg) : nullptr;
        if (field != nullptr)
        {
            field->setText (tag + " Return");
            field->keyPressed (juce::KeyPress (juce::KeyPress::returnKey));
            waitFor ([&] { return ha->getOpenDialog() == nullptr; }, 1.0);
        }
        const bool returnSaved = field != nullptr && ha->getOpenDialog() == nullptr && saved.existsAsFile()
                                 && a.p->getPresets().getCurrentName() == tag + " Return";
        ha->showSaveDialog();
        if (auto* f2 = ha->getOpenDialog() != nullptr ? findOfType<juce::TextEditor> (*ha->getOpenDialog()) : nullptr)
        {
            f2->setText (tag + " Escape");
            f2->keyPressed (juce::KeyPress (juce::KeyPress::escapeKey));
            waitFor ([&] { return ha->getOpenDialog() == nullptr; }, 1.0);
        }
        const bool escapeCancelled = ha->getOpenDialog() == nullptr && ! cancelled.existsAsFile();
        ha->showAbout();
        const bool aboutOpen = ha->getOpenDialog() != nullptr;
        if (aboutOpen) ha->getOpenDialog()->keyPressed (juce::KeyPress (juce::KeyPress::escapeKey));
        report ("P17", "dialog keys: Return saves, Escape cancels (Save and About)", returnSaved && escapeCancelled && aboutOpen && ha->getOpenDialog() == nullptr);
        saved.deleteFile();
        cancelled.deleteFile();

        // the editor is deleted (host closes the window) with a dialog open: nothing dangles, nothing stays blocked
        ha->showSaveDialog();
        ea.reset();
        pump (0.1);
        std::unique_ptr<juce::AudioProcessorEditor> ea2 (a.p->createEditor());
        auto* ha2 = findOfType<HeaderBar> (*ea2);
        ha2->showAbout();
        const bool again = ha2->getOpenDialog() != nullptr;
        ea2.reset();   // ... and closed while its dialog's own close is still pending
        pump (0.1);
        report ("P17", "editor deleted with a dialog open: clean, other instances unaffected",
                again && ! eb->isCurrentlyBlockedByAnotherModalComponent());
    }

    // ---- popup menus use the CHARM look (the menu window takes the menu's look and feel, not the target's)
    {
        Rig a (sr);
        std::unique_ptr<juce::AudioProcessorEditor> ed (a.p->createEditor());
        bool themed = true;
        juce::String detail;
        for (const char* button : { "Preset", "Menu" })
        {
            click (findByName (*ed, button));
            auto* mcm = juce::ModalComponentManager::getInstance();
            auto* menu = mcm->getNumModalComponents() > 0 ? mcm->getModalComponent (0) : nullptr;
            const bool ok = menu != nullptr && dynamic_cast<CharmLookAndFeel*> (&menu->getLookAndFeel()) != nullptr
                         && menu->findColour (juce::PopupMenu::backgroundColourId) == Theme::bg2;
            themed = themed && ok;
            detail << button << ": " << (menu == nullptr ? juce::String ("no menu")
                                                         : menu->findColour (juce::PopupMenu::backgroundColourId).toDisplayString (true)) << "  ";
            juce::PopupMenu::dismissAllActiveMenus();
            pump (0.05);
        }
        report ("P17", "preset and main menus are drawn with the CHARM look and feel", themed, detail);
    }

    // ---- presets saved by another instance appear (menu, next / previous), selection kept by identity,
    //      a detached session attaches once its file appears
    {
        const auto tag = "CharmTests " + juce::String::toHexString (juce::Random::getSystemRandom().nextInt());
        auto file = [&] (const char* suffix) { return PresetManager::userPresetFileFor (tag + suffix); };
        auto cleanup = [&] { for (auto* sfx : { " A", " B", " C", " D" }) file (sfx).deleteFile(); };
        cleanup();
        Rig a (sr), b (sr), c (sr), d (sr);
        std::unique_ptr<juce::AudioProcessorEditor> eb (b.p->createEditor()), ec (c.p->createEditor()), ed (d.p->createEditor());
        auto& pa = a.p->getPresets();
        auto& pb = b.p->getPresets();

        pa.saveUser (tag + " B");
        const bool unknownBefore = ! hasPreset (pb, tag + " B");
        click (findByName (*eb, "Preset"));   // opening the menu rescans
        juce::PopupMenu::dismissAllActiveMenus();
        pump (0.05);
        const bool listed = hasPreset (pb, tag + " B");
        report ("P17", "a preset saved in another instance is in the menu", unknownBefore && listed);

        for (int i = 0; i < pb.getNumPresets(); ++i)
            if (pb.getPreset (i).name == tag + " B") pb.load (i);
        pa.saveUser (tag + " A");   // sorts before B: B's index moves
        click (findByName (*eb, "Preset"));
        juce::PopupMenu::dismissAllActiveMenus();
        pump (0.05);
        const auto& sel = pb.getPreset (pb.getCurrentIndex());
        report ("P17", "a rescan keeps the selected preset (by file, not by index)",
                hasPreset (pb, tag + " A") && ! pb.isDetached() && sel.file == file (" B"), pb.getCurrentName());

        auto& pc = c.p->getPresets();
        pa.saveUser (tag + " C");
        const bool cUnknown = ! hasPreset (pc, tag + " C");
        click (findByName (*ec, "Next preset"));
        report ("P17", "Next / Previous reach presets saved elsewhere", cUnknown && hasPreset (pc, tag + " C"));

        juce::MemoryBlock st;
        a.p->getStateInformation (st);
        auto xml = juce::AudioProcessor::getXmlFromBinary (st.getData(), (int) st.getSize());
        xml->setAttribute ("presetName", tag + " D");
        xml->setAttribute ("presetFactory", false);
        juce::AudioProcessor::copyXmlToBinary (*xml, st);
        d.p->setStateInformation (st.getData(), (int) st.getSize());
        auto& pd = d.p->getPresets();
        const bool detachedFirst = pd.isDetached();
        pa.saveUser (tag + " D");
        auto* ced = dynamic_cast<CharmAudioProcessorEditor*> (ed.get());
        for (int k = 0; k < 70 && ced != nullptr; ++k) ced->refreshFromProcessor();   // ~1 s of the header's poll
        report ("P17", "a detached session attaches when its preset file appears", detachedFirst && ! pd.isDetached()
                    && pd.getPreset (pd.getCurrentIndex()).file == file (" D"), pd.getCurrentName());
        cleanup();
    }

    // ---- keyboard: every fine-tune control is reachable with Tab and operable with keys
    {
        Rig rig (sr);
        std::unique_ptr<juce::AudioProcessorEditor> ed (rig.p->createEditor());
        auto traverser = ed->createKeyboardFocusTraverser();
        const auto order = traverser->getAllComponents (ed.get());
        juce::StringArray missing;
        for (const char* title : { "Tone", "Mix", "Mix-Ready", "Output", "Tempo", "Throw" })
        {
            auto* c = findByTitle (*ed, title);
            if (c == nullptr || std::find (order.begin(), order.end(), c) == order.end()) missing.add (title);
        }
        report ("P17", "Tab reaches Tone, Mix, Mix-Ready, Output, Tempo and Throw", missing.isEmpty(),
                missing.isEmpty() ? juce::String (order.size()) + " focusable controls" : "missing: " + missing.joinIntoString (", "));

        auto& ap = rig.p->getAPVTS();
        auto& um = rig.p->getUndoManager();
        um.clearUndoHistory();
        auto plain = [&] (const char* id) { return ap.getRawParameterValue (id)->load(); };
        auto key = [] (juce::Component* c, int code) { return c != nullptr && c->keyPressed (juce::KeyPress (code)); };
        auto* tone = findByTitle (*ed, "Tone");
        const float tone0 = plain (ParamIDs::tone);
        for (int i = 0; i < 3; ++i) key (tone, juce::KeyPress::rightKey);
        const float tone1 = plain (ParamIDs::tone);
        pump (0.6);   // the key burst ends: one gesture
        const bool oneStep = um.canUndo() && um.getUndoDescription() == "Change Tone";
        um.undo();
        const bool toneOk = std::abs (tone1 - tone0 - 0.06f) < 1.0e-3f && oneStep && std::abs (plain (ParamIDs::tone) - tone0) < 1.0e-6f;

        auto* out = findByTitle (*ed, "Output");
        key (out, juce::KeyPress::homeKey);
        const float outMin = plain (ParamIDs::output);
        key (out, juce::KeyPress::endKey);
        const float outMax = plain (ParamIDs::output);
        key (out, juce::KeyPress::deleteKey);
        const bool outOk = outMin < -23.9f && outMax > 23.9f && std::abs (plain (ParamIDs::output)) < 1.0e-3f;

        auto* tempo = findByTitle (*ed, "Tempo");
        rig.set (ParamIDs::sync, 0.0f);
        const float bpm0 = plain (ParamIDs::bpm);
        key (tempo, juce::KeyPress::pageUpKey);
        const bool bpmUp = std::abs (plain (ParamIDs::bpm) - bpm0 - 10.0f) < 1.0e-3f;
        key (tempo, juce::KeyPress::returnKey);
        auto* typed = tempo != nullptr ? findOfType<juce::TextEditor> (*tempo) : nullptr;
        const bool editorOpens = typed != nullptr && typed->isVisible();

        auto* pad = findByTitle (*ed, "Throw");
        key (pad, juce::KeyPress::spaceKey);
        const float held = plain (ParamIDs::throwFx);
        if (pad != nullptr) pad->keyStateChanged (false);   // the key went up
        const bool throwOk = held > 0.5f && plain (ParamIDs::throwFx) < 0.5f;
        pump (0.6);
        report ("P17", "keys: arrows (one undo step), Home / End / Delete, Page Up, Return types, Space throws",
                toneOk && outOk && bpmUp && editorOpens && throwOk,
                "tone +" + juce::String (tone1 - tone0, 3) + (oneStep ? " (1 step)" : " (not 1 step)") + ", output " + juce::String (outMin, 1) + " / "
                    + juce::String (outMax, 1) + ", tempo +" + juce::String (plain (ParamIDs::bpm) - bpm0, 1) + ", throw " + juce::String (held, 0));

        // under host sync the tempo field reads the host's tempo to a screen reader, read-only
        charm::CharmTelemetry t;
        t.hostTempo = true; t.bpm = 124.0f;
        if (auto* panel = findOfType<ControlPanel> (*ed)) panel->setTelemetry (t);
        auto handler = tempo != nullptr ? tempo->createAccessibilityHandler() : nullptr;
        auto* value = handler != nullptr ? handler->getValueInterface() : nullptr;
        report ("P17", "tempo field under host sync: screen reader gets the host tempo, read-only",
                value != nullptr && value->isReadOnly() && value->getCurrentValueAsString().contains ("124.0"),
                value != nullptr ? "'" + value->getCurrentValueAsString() + "'" : juce::String ("no value interface"));
    }

    // ---- bottom strip: what it asks to repaint covers everything that changes (the bar captions change colour)
    {
        BottomStrip strip;
        strip.setBounds (0, 0, 852, 54);
        strip.setVisible (true);
        auto* rec = new DirtyRecorder();
        strip.setCachedComponentImage (rec);   // (owned by the strip)
        charm::CharmTelemetry idle, busy;
        idle.inDb = idle.outDb = -100.0f; idle.inLufs = idle.outLufs = -70.0f;
        busy = idle;
        busy.drive = 0.8f; busy.echo = 0.6f; busy.space = 0.7f; busy.motion = 0.5f; busy.width = 0.6f;
        for (int k = 0; k < 10; ++k) strip.setTelemetry (idle);
        auto screen = strip.createComponentSnapshot (strip.getLocalBounds());
        int worstDiff = 0;
        for (const auto* phase : { &busy, &idle })
        {
            for (int frame = 0; frame < 25; ++frame)
            {
                rec->dirty.clear(); rec->all = false;
                juce::Thread::sleep (40);
                strip.setTelemetry (*phase);
                if (! rec->all && rec->dirty.isEmpty()) continue;
                const auto full = strip.createComponentSnapshot (strip.getLocalBounds());
                juce::Graphics g (screen);   // what a host repaints: only the invalidated areas
                if (! rec->all) g.reduceClipRegion (rec->dirty);
                g.drawImageAt (full, 0, 0);
            }
            const auto truth = strip.createComponentSnapshot (strip.getLocalBounds());
            int differing = 0;
            for (int y = 0; y < truth.getHeight(); ++y)
                for (int x = 0; x < truth.getWidth(); ++x)
                {
                    const auto p = screen.getPixelAt (x, y), q = truth.getPixelAt (x, y);
                    if (std::abs ((int) p.getRed() - (int) q.getRed()) + std::abs ((int) p.getGreen() - (int) q.getGreen())
                        + std::abs ((int) p.getBlue() - (int) q.getBlue()) > 6) ++differing;
                }
            worstDiff = std::max (worstDiff, differing);
        }
        report ("P17", "bottom strip: incremental repaints match a full repaint (MAGIC up, then back to 0)", worstDiff == 0,
                juce::String (worstDiff) + " stale pixels");
    }

    // ---- tooltips are drawn with the layout their box was sized for (no squashed single line in a 2-line box)
    {
        Rig rig (sr);
        std::unique_ptr<juce::AudioProcessorEditor> ed (rig.p->createEditor());
        juce::StringArray tips;
        std::function<void (juce::Component&)> collect = [&] (juce::Component& c)
        {
            if (auto* tc = dynamic_cast<juce::TooltipClient*> (&c))
                if (tc->getTooltip().isNotEmpty()) tips.addIfNotAlreadyThere (tc->getTooltip());
            for (auto* ch : c.getChildren()) collect (*ch);
        };
        collect (*ed);
        CharmLookAndFeel lnf;
        auto inkRows = [] (const juce::Image& img)   // rows holding the (bright) text ink
        {
            int top = img.getHeight(), bottom = -1;
            for (int y = 0; y < img.getHeight(); ++y)
                for (int x = 0; x < img.getWidth(); ++x)
                    if (img.getPixelAt (x, y).getBrightness() > 0.55f) { top = std::min (top, y); bottom = std::max (bottom, y); break; }
            return juce::Range<int> (top, bottom + 1);
        };
        auto render = [&] (const juce::String& tip, juce::Rectangle<int>& box)
        {
            box = lnf.getTooltipBounds (tip, { 0, 0 }, { 0, 0, 4000, 4000 });
            juce::Image img (juce::Image::ARGB, box.getWidth(), box.getHeight(), true);
            juce::Graphics g (img);
            lnf.drawTooltip (g, tip, box.getWidth(), box.getHeight());
            return img;
        };
        juce::Rectangle<int> box;
        const int oneLineInk = inkRows (render ("Hg", box)).getLength();
        int bad = 0, multi = 0;
        juce::String worst;
        for (const auto& tip : tips)
        {
            juce::AttributedString s;   // the box's own sizing layout (balanced, 260 units)
            s.append (tip, Theme::font (12.5f));
            juce::TextLayout tl;
            tl.createLayoutWithBalancedLineLengths (s, 260.0f);
            const auto img = render (tip, box);
            const auto ink = inkRows (img);
            const bool fits = ink.getStart() >= 2 && ink.getEnd() <= box.getHeight() - 2;
            const bool usesLines = tl.getNumLines() < 2 || ink.getLength() > oneLineInk * 3 / 2;
            if (tl.getNumLines() >= 2) ++multi;
            if (! fits || ! usesLines)
            {
                ++bad;
                worst = tip.substring (0, 40) + "... (" + juce::String (tl.getNumLines()) + " lines, ink " + juce::String (ink.getLength()) + " px)";
            }
        }
        report ("P17", "every UI tooltip is drawn on the lines its box was sized for", bad == 0 && multi > 0 && tips.size() > 10,
                juce::String (tips.size()) + " tips, " + juce::String (multi) + " multi-line" + (bad > 0 ? ", bad: " + worst : juce::String()));
    }
}
} // namespace

//==============================================================================
#if JUCE_LINUX
/** Bare Xvfb (xvfb-run, CI) runs no window manager, so the EWMH atoms JUCE looks up "only if they exist" are missing:
    JUCE then sets window properties with atom 0 and the X server aborts the process (BadAtom) as soon as a popup
    menu opens (P17). Interning them first, as any window manager does at start-up, lets windows open as on a
    desktop. libX11 is loaded at run time (JUCE does the same), and the connection stays open: Xvfb resets, dropping
    the atoms, when its last client disconnects. */
void internWindowManagerAtoms()
{
    if (juce::SystemStats::getEnvironmentVariable ("DISPLAY", {}).isEmpty()) return;
    void* x11 = dlopen ("libX11.so.6", RTLD_LAZY | RTLD_LOCAL);
    if (x11 == nullptr) return;
    using OpenFn = void* (*) (const char*);
    using InternFn = unsigned long (*) (void*, const char*, int);
    using SyncFn = int (*) (void*, int);
    auto openDisplay = reinterpret_cast<OpenFn> (dlsym (x11, "XOpenDisplay"));
    auto intern = reinterpret_cast<InternFn> (dlsym (x11, "XInternAtom"));
    auto sync = reinterpret_cast<SyncFn> (dlsym (x11, "XSync"));
    if (openDisplay == nullptr || intern == nullptr || sync == nullptr) return;
    void* display = openDisplay (nullptr);
    if (display == nullptr) return;
    for (const char* n : { "WM_PROTOCOLS", "WM_TAKE_FOCUS", "WM_DELETE_WINDOW", "_NET_WM_PING", "WM_CHANGE_STATE", "WM_STATE",
                           "_NET_WM_WINDOW_TYPE", "_NET_WM_STATE", "_NET_WM_STATE_HIDDEN", "_NET_WM_WINDOW_TYPE_NORMAL",
                           "_NET_WM_WINDOW_TYPE_COMBO", "_NET_WM_STATE_SKIP_TASKBAR", "_NET_WM_WINDOW_TYPE_DIALOG", "_MOTIF_WM_HINTS",
                           "_NET_WM_NAME", "_NET_WM_ICON", "_NET_FRAME_EXTENTS", "_NET_WM_STATE_ABOVE", "_NET_WM_STATE_FULLSCREEN",
                           "_NET_WM_STATE_MAXIMIZED_VERT", "_NET_WM_STATE_MAXIMIZED_HORZ", "_NET_WM_WINDOW_TYPE_DROPDOWN_MENU",
                           "_NET_WM_WINDOW_TYPE_POPUP_MENU", "_NET_WM_WINDOW_TYPE_TOOLTIP", "_NET_WM_WINDOW_TYPE_NOTIFICATION",
                           "_NET_WM_WINDOW_OPACITY", "_NET_WM_STATE_MODAL", "_NET_SUPPORTED" })
        intern (display, n, 0);
    sync (display, 0);
}
#endif

int main (int argc, char** argv)
{
   #if JUCE_LINUX
    internWindowManagerAtoms();
   #endif
    juce::ScopedJuceInitialiser_GUI juceInit;
    juce::String filter;
    for (int i = 1; i < argc; ++i)
    {
        const juce::String a (argv[i]);
        if (a == "--quick") quick = true; else filter = a;
    }
    // Presets go to a scratch folder, never into the real user library (~/.config, %APPDATA%, ~/Library): a CHARM
    // open in a DAW on this machine would list the test presets, and an aborted run would leave them behind.
    const auto presetDir = juce::File::getSpecialLocation (juce::File::tempDirectory)
                               .getNonexistentChildFile ("CharmTests-presets-" + juce::String::toHexString (juce::Random::getSystemRandom().nextInt()), {}, false);
    presetDir.createDirectory();
    PresetManager::setUserPresetFolderForTests (presetDir);
    struct T { const char* name; void (*fn)(); };
    const T tests[] = {
        { "P1", p1Transparency }, { "P2", p2Grid }, { "P3", p3Loudness }, { "P4", p4Tempo }, { "P5", p5Throw },
        { "P6", p6Bypass }, { "P7", p7Layouts }, { "P8", p8Duck }, { "P9", p9Cpu }, { "P10", p10Alloc },
        { "P11", p11State }, { "P12", p12Listen }, { "P13", p13Rates }, { "P14", p14Torture }, { "P15", p15Editor },
        { "P16", p16Review }, { "P17", p17Editor },
    };
    for (const auto& t : tests)
    {
        if (filter.isNotEmpty() && ! juce::String (t.name).equalsIgnoreCase (filter)) continue;
        std::printf ("\n%s\n", t.name);
        t.fn();
    }
    PresetManager::setUserPresetFolderForTests ({});
    presetDir.deleteRecursively();
    std::printf ("\n%d passed, %d failed\n", passes, failures);
    return failures == 0 ? 0 : 1;
}
