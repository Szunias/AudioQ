/*
    GOBO engine + processor test suite.

    Every test drives the real AudioProcessor (as a host would) with
    deterministic synthetic signals and known acoustic paths, and checks a
    measurable outcome against a pass threshold.

    Usage: GoboTests [filter-substring] [--quick]
*/

#include <juce_audio_processors/juce_audio_processors.h>
#include <juce_audio_formats/juce_audio_formats.h>
#include "PluginProcessor.h"
#include "PluginEditor.h"
#include "dsp/PathAnalysis.h"
#include "dsp/RealFFT.h"
#include "ui/Controls.h"
#include "TestSignals.h"
#include "PerfGate.h"
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <functional>
#include <new>

//==============================================================================
// Allocation counter (T14): counts heap allocations made while the flag is set
// on the calling thread, and remembers the largest one (T28).
namespace alloc
{
    thread_local bool watching = false;
    std::atomic<long> count { 0 };
    std::atomic<size_t> largest { 0 };

    inline void note (std::size_t n)
    {
        if (! watching) return;
        count.fetch_add (1);
        if (n > largest.load()) largest.store (n);
    }
}

#if defined (__GNUC__) && ! defined (__clang__)
 #pragma GCC diagnostic ignored "-Wmismatched-new-delete"   // replacement new/delete pair malloc/free on purpose
#endif
void* operator new (std::size_t n)
{
    alloc::note (n);
    if (void* p = std::malloc (n == 0 ? 1 : n)) return p;
    throw std::bad_alloc();
}
void* operator new[] (std::size_t n)
{
    alloc::note (n);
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

void report (const char* test, const juce::String& what, bool ok, const juce::String& detail)
{
    (ok ? passes : failures)++;
    std::printf ("  [%s] %-4s %-58s %s\n", ok ? "PASS" : "FAIL", test, what.toRawUTF8(), detail.toRawUTF8());
    std::fflush (stdout);   // a crash must not swallow the lines before it (CI logs)
}

juce::String dB (double v) { return juce::String (v, 2) + " dB"; }

double ratioDb (double a, double b) { return 10.0 * std::log10 ((a + 1e-30) / (b + 1e-30)); }

/** Wraps the processor the way a host drives it. */
struct Rig
{
    std::unique_ptr<GoboAudioProcessor> p;
    double sr;
    int block, mainCh, scCh;

    Rig (double sampleRate, int blockSize, int mainChannels = 1, int scChannels = 2, bool prepare = true)
        : sr (sampleRate), block (blockSize), mainCh (mainChannels), scCh (scChannels)
    {
        p = std::make_unique<GoboAudioProcessor>();
        juce::AudioProcessor::BusesLayout l;
        const auto mainSet = mainCh == 1 ? juce::AudioChannelSet::mono() : juce::AudioChannelSet::stereo();
        l.inputBuses.add (mainSet);
        l.inputBuses.add (scCh == 0 ? juce::AudioChannelSet::disabled()
                                    : (scCh == 1 ? juce::AudioChannelSet::mono() : juce::AudioChannelSet::stereo()));
        l.outputBuses.add (mainSet);
        const bool ok = p->setBusesLayout (l);
        jassert (ok);
        juce::ignoreUnused (ok);
        if (prepare) this->prepare();
    }

    void prepare()
    {
        p->setRateAndBufferSizeDetails (sr, block);
        p->prepareToPlay (sr, block);
    }

    void set (const juce::String& id, float value)
    {
        auto* prm = p->getAPVTS().getParameter (id);
        jassert (prm != nullptr);
        prm->setValueNotifyingHost (prm->convertTo0to1 (value));
    }

    int latency() const { return p->getLatencySamples(); }

    /** Streams mic (mainCh vectors) and ref (scCh vectors) through processBlock. */
    std::vector<Vec> run (const std::vector<Vec>& mic, const std::vector<Vec>& ref,
                          std::function<int (int)> blockSizeAt = nullptr,
                          std::function<void (int)> beforeBlock = nullptr,
                          std::function<void (juce::AudioBuffer<float>&)> mutateInput = nullptr)
    {
        const int total = (int) mic[0].size();
        const int nch = mainCh + scCh;
        std::vector<Vec> out ((size_t) mainCh, Vec ((size_t) total, 0.0f));
        juce::AudioBuffer<float> buf (juce::jmax (1, nch), block);
        juce::MidiBuffer midi;

        for (int pos = 0; pos < total;)
        {
            int n = blockSizeAt ? blockSizeAt (pos) : block;
            n = juce::jlimit (0, block, juce::jmin (n, total - pos));
            if (beforeBlock) beforeBlock (pos);
            buf.setSize (juce::jmax (1, nch), n, false, false, true);
            for (int c = 0; c < mainCh; ++c)
                buf.copyFrom (c, 0, mic[(size_t) c].data() + pos, n);
            for (int c = 0; c < scCh; ++c)
                buf.copyFrom (mainCh + c, 0, ref[(size_t) juce::jmin (c, (int) ref.size() - 1)].data() + pos, n);
            if (mutateInput) mutateInput (buf);
            p->processBlock (buf, midi);
            for (int c = 0; c < mainCh; ++c)
                std::copy (buf.getReadPointer (c), buf.getReadPointer (c) + n, out[(size_t) c].begin() + pos);
            pos += juce::jmax (1, n);
            if (n == 0) continue;
        }
        return out;
    }
};

/** Aligns a reference signal to the output timeline (output lags input by L). */
Vec delayed (const Vec& v, int L)
{
    Vec d (v.size(), 0.0f);
    for (size_t i = (size_t) L; i < v.size(); ++i) d[i] = v[i - (size_t) L];
    return d;
}

/** ERLE over output window [t0, t1) seconds: bleed energy / residual-bleed energy. */
double erle (const Vec& out, const Vec& bleed, const Vec& target, int L, double sr, double t0, double t1)
{
    const int a = (int) (t0 * sr), b = (int) (t1 * sr);
    double eb = 0, er = 0;
    for (int i = a; i < b && i < (int) out.size(); ++i)
    {
        if (i - L < 0) continue;
        const double bl = bleed[(size_t) (i - L)];
        const double tg = target.empty() ? 0.0 : target[(size_t) (i - L)];
        const double r = out[(size_t) i] - tg;
        eb += bl * bl;
        er += r * r;
    }
    return ratioDb (eb, er);
}

double sdr (const Vec& out, const Vec& target, int L, double sr, double t0, double t1)
{
    const int a = (int) (t0 * sr), b = (int) (t1 * sr);
    double es = 0, en = 0;
    for (int i = a; i < b && i < (int) out.size(); ++i)
    {
        if (i - L < 0) continue;
        const double tg = target[(size_t) (i - L)];
        const double r = out[(size_t) i] - tg;
        es += tg * tg;
        en += r * r;
    }
    return ratioDb (es, en);
}

bool allFinite (const std::vector<Vec>& v)
{
    for (auto& ch : v) for (auto x : ch) if (! std::isfinite (x)) return false;
    return true;
}

bool matches (const char* name, const juce::String& filter) { return filter.isEmpty() || juce::String (name).containsIgnoreCase (filter); }

//==============================================================================
void tFft()
{
    for (int order = 7; order <= 14; ++order)
    {
        const int n = 1 << order;
        RealFFT mine (order);
        juce::dsp::FFT ref (order);
        juce::Random r (order);
        std::vector<float> a ((size_t) n * 2, 0.0f), b ((size_t) n * 2, 0.0f), x ((size_t) n);
        for (auto& v : x) v = r.nextFloat() * 2.0f - 1.0f;
        std::copy (x.begin(), x.end(), a.begin());
        std::copy (x.begin(), x.end(), b.begin());
        mine.forward (a.data());
        ref.performRealOnlyForwardTransform (b.data(), true);
        double maxErr = 0.0, maxMag = 0.0;
        for (int i = 0; i < n + 2; ++i) { maxErr = juce::jmax (maxErr, (double) std::abs (a[(size_t) i] - b[(size_t) i])); maxMag = juce::jmax (maxMag, (double) std::abs (b[(size_t) i])); }
        mine.inverse (a.data());
        double rt = 0.0;
        for (int i = 0; i < n; ++i) rt = juce::jmax (rt, (double) std::abs (a[(size_t) i] - x[(size_t) i]));

        const int reps = 20000 >> juce::jmax (0, order - 9);
        auto t0 = juce::Time::getMillisecondCounterHiRes();
        for (int i = 0; i < reps; ++i) { mine.forward (a.data()); mine.inverse (a.data()); }
        auto t1 = juce::Time::getMillisecondCounterHiRes();
        for (int i = 0; i < reps; ++i) { ref.performRealOnlyForwardTransform (b.data(), true); ref.performRealOnlyInverseTransform (b.data()); }
        auto t2 = juce::Time::getMillisecondCounterHiRes();
        report ("FFT", "RealFFT N=" + juce::String (n) + " matches juce::dsp::FFT", maxErr / maxMag < 1e-5 && rt < 1e-5,
                "rel err " + juce::String (maxErr / maxMag, 8) + ", round trip " + juce::String (rt, 8)
                + ", speed x" + juce::String ((t2 - t1) / juce::jmax (1e-6, t1 - t0), 2));
    }
}

void t0Transparency()
{
    const double sr = 48000.0;
    const int n = (int) (sr * 2);

    for (int mainCh : { 1, 2 })
        for (int scCh : { 0, 2 })
        {
            Rig rig (sr, 512, mainCh, scCh);
            std::vector<Vec> mic;
            for (int c = 0; c < mainCh; ++c) mic.push_back (sig::pink (n, 10 + (unsigned) c, 0.3f));
            std::vector<Vec> ref ((size_t) juce::jmax (1, scCh), Vec ((size_t) n, 0.0f));
            auto out = rig.run (mic, ref);
            const int L = rig.latency();
            double maxErr = 0.0;
            for (int c = 0; c < mainCh; ++c)
                for (int i = L; i < n; ++i)
                    maxErr = juce::jmax (maxErr, (double) std::abs (out[(size_t) c][(size_t) i] - mic[(size_t) c][(size_t) (i - L)]));
            const double errDb = 20.0 * std::log10 (maxErr + 1e-30);
            report ("T0", "transparent with " + juce::String (mainCh) + " ch main, " + (scCh ? "silent sidechain" : "no sidechain"),
                    errDb < -110.0, "peak error " + dB (errDb));
        }
}

void t11Latency()
{
    for (double sr : { 44100.0, 48000.0, 96000.0, 192000.0 })
    {
        Rig rig (sr, 256, 1, 2);
        const int n = (int) (sr * 0.5);
        Vec mic ((size_t) n, 0.0f);
        mic[1000] = 1.0f;
        auto out = rig.run ({ mic }, { Vec ((size_t) n, 0.0f), Vec ((size_t) n, 0.0f) });
        int peak = 0;
        for (int i = 0; i < n; ++i) if (std::abs (out[0][(size_t) i]) > std::abs (out[0][(size_t) peak])) peak = i;
        report ("T11", "impulse at reported latency @ " + juce::String (sr / 1000.0, 1) + " kHz",
                peak == 1000 + rig.latency() && std::abs (out[0][(size_t) peak] - 1.0f) < 1e-4f,
                "latency " + juce::String (rig.latency()) + " (" + juce::String (rig.latency() * 1000.0 / sr, 1) + " ms), peak at +" + juce::String (peak - 1000));
    }
}

struct Scenario
{
    Vec ref, bleed, target, mic;
};

Scenario makeScenario (double sr, double seconds, const Vec& path, double targetDb, bool beatRef, unsigned seed)
{
    Scenario s;
    const int n = (int) (sr * seconds);
    if (beatRef)
    {
        auto b = sig::beat (sr, n, seed);
        s.ref = sig::add (b.first, b.second, 1.0f);
        for (auto& x : s.ref) x *= 0.5f;
    }
    else
    {
        s.ref = sig::pink (n, seed, 0.2f);
    }
    s.bleed = sig::convolve (s.ref, path);
    if (targetDb > -200.0)
    {
        s.target = sig::voice (sr, n, seed + 1);
        sig::scaleTo (s.target, s.bleed, targetDb);
    }
    s.mic = s.target.empty() ? s.bleed : sig::add (s.bleed, s.target);
    return s;
}

void t1Convergence()
{
    const double sr = 48000.0;
    auto path = sig::roomPath (sr, 4.1, 0.35, 50.0, -18.0f, 7);
    auto sc = makeScenario (sr, quick ? 6.0 : 10.0, path, -300.0, false, 1);

    Rig rig (sr, 512, 1, 1);
    rig.set (ids::residual, 0.0f);
    rig.set (ids::pathLength, 60.0f);
    auto out = rig.run ({ sc.mic }, { sc.ref });
    const int L = rig.latency();
    const double e1 = erle (out[0], sc.bleed, {}, L, sr, 1.0, 1.5);
    const double eAvg = erle (out[0], sc.bleed, {}, L, sr, 3.0, quick ? 6.0 : 10.0);
    report ("T1", "convergence: ERLE >= 20 dB at 1 s", e1 >= 20.0, dB (e1));
    report ("T1", "steady state: ERLE >= 30 dB (3 s .. end)", eAvg >= 30.0, dB (eAvg));

    std::vector<float> ir;
    if (rig.p->getEngine().copyLatestImpulseResponse (0, 0, ir))
    {
        const int la = juce::roundToInt (0.003 * sr);   // default lookahead 3 ms
        double num = 0, den = 0;
        for (int i = 0; i < (int) ir.size(); ++i)
        {
            const double t = (i - la >= 0 && i - la < (int) path.size()) ? path[(size_t) (i - la)] : 0.0;
            num += (t - ir[(size_t) i]) * (t - ir[(size_t) i]);
            den += t * t;
        }
        const double mis = ratioDb (num, den);
        report ("T1", "identification: normalized misalignment <= -25 dB", mis <= -25.0, dB (mis));
    }
    else report ("T1", "identification: model published", false, "no model");
}

void t2LongRoom()
{
    const double sr = 48000.0;
    auto path = sig::roomPath (sr, 4.1, 0.35, 400.0, -18.0f, 9);
    auto sc = makeScenario (sr, quick ? 8.0 : 12.0, path, -300.0, false, 2);
    const double t1 = quick ? 8.0 : 12.0;

    Rig a (sr, 512, 1, 1);
    a.set (ids::residual, 0.0f);
    a.set (ids::pathLength, 120.0f);
    auto outA = a.run ({ sc.mic }, { sc.ref });
    const double lin = erle (outA[0], sc.bleed, {}, a.latency(), sr, t1 - 4.0, t1);
    report ("T2", "long room path (RT60 0.35 s, 120 ms model): linear ERLE >= 15 dB", lin >= 15.0, dB (lin));

    Rig b (sr, 512, 1, 1);
    b.set (ids::residual, 1.0f);
    b.set (ids::pathLength, 120.0f);
    auto outB = b.run ({ sc.mic }, { sc.ref });
    const double tot = erle (outB[0], sc.bleed, {}, b.latency(), sr, t1 - 4.0, t1);
    report ("T2", "long room path + residual 100 %: total reduction >= 25 dB", tot >= 25.0, dB (tot));
}

/** Offline Wiener (least-squares) FIR from ref to bleed, trained on [0, trainSec): the best
    static linear filter any canceller could learn from this excitation. Returns its SDR
    on the evaluation window when subtracted from mic. Levinson-Durbin on autocorrelations. */
double wienerOracleSdr (const Vec& ref, const Vec& bleed, const Vec& target, double sr, double trainSec,
                        double t0, double t1, double taps)
{
    const int L = (int) (taps * sr), ntr = juce::jmin ((int) ref.size(), (int) (trainSec * sr));
    std::vector<double> rxx ((size_t) L, 0.0), rxd ((size_t) L, 0.0);
    for (int lag = 0; lag < L; ++lag)
    {
        double a = 0, b = 0;
        for (int i = lag; i < ntr; ++i) { a += (double) ref[(size_t) i] * ref[(size_t) (i - lag)]; b += (double) bleed[(size_t) i] * ref[(size_t) (i - lag)]; }
        rxx[(size_t) lag] = a; rxd[(size_t) lag] = b;
    }
    rxx[0] *= 1.0 + 1e-9;
    std::vector<double> w ((size_t) L, 0.0), f ((size_t) L, 0.0), bk ((size_t) L, 0.0), nf ((size_t) L), nbk ((size_t) L);
    f[0] = bk[0] = 1.0 / rxx[0];
    w[0] = rxd[0] / rxx[0];
    for (int n = 1; n < L; ++n)
    {
        double ef = 0, eb = 0, ew = 0;
        for (int i = 0; i < n; ++i) { ef += rxx[(size_t) (n - i)] * f[(size_t) i]; eb += rxx[(size_t) (i + 1)] * bk[(size_t) i]; }
        const double den = 1.0 - ef * eb;
        for (int i = 0; i <= n; ++i)
        {
            const double fi = i < n ? f[(size_t) i] : 0.0, bi = i > 0 ? bk[(size_t) (i - 1)] : 0.0;
            nf[(size_t) i] = (fi - ef * bi) / den; nbk[(size_t) i] = (bi - eb * fi) / den;
        }
        for (int i = 0; i <= n; ++i) { f[(size_t) i] = nf[(size_t) i]; bk[(size_t) i] = nbk[(size_t) i]; }
        for (int i = 0; i < n; ++i) ew += rxx[(size_t) (n - i)] * w[(size_t) i];
        for (int i = 0; i <= n; ++i) w[(size_t) i] += (rxd[(size_t) n] - ew) * bk[(size_t) i];
    }
    double es = 0, en = 0;
    for (int i = (int) (t0 * sr); i < (int) (t1 * sr) && i < (int) ref.size(); ++i)
    {
        double y = 0;
        for (int j = 0; j < L && j <= i; ++j) y += w[(size_t) j] * ref[(size_t) (i - j)];
        const double r = bleed[(size_t) i] - y;
        const double tg = target.empty() ? 0.0 : target[(size_t) i];
        es += tg * tg; en += r * r;
    }
    return ratioDb (es, en);
}

/** Runs GOBO on the scenario with the given residual amount, logs the post-stage gains, and
    returns the target-energy-weighted mean |gain| (dB) the clean target would receive in
    target-active frames from tStart on. */
double targetDeviationWithResidual (const Scenario& sc, double sr, float residual, double tStart)
{
    Rig rig (sr, 512, 1, 2);
    rig.set (ids::pathLength, 60.0f);
    rig.set (ids::refMode, 1.0f);
    rig.set (ids::residual, residual);
    auto& eng = rig.p->getEngine();
    const int hop = eng.getHop(), N = 4 * hop;
    const auto& L = eng.getBandLayout();
    const int nb = L.numBands;
    const int frames = (int) sc.mic.size() / hop + 2;
    std::vector<float> log ((size_t) (frames * nb), 0.0f);
    eng.setDebugGainLog (log.data(), (int) log.size());
    rig.run ({ sc.mic }, { sc.ref, sc.ref });
    const int logged = eng.getDebugGainLogCount() / nb;
    eng.setDebugGainLog (nullptr, 0);
    if (std::getenv ("DUMPBANDS"))
    {
        auto& tb = rig.p->getTelemetry();
        tb.acquire();
        const auto& t = tb.front();
        for (int b = 0; b < t.numBands; ++b)
            std::printf ("  lr %9.3g ", eng.getBandLocalRatio (b)), std::printf ("  band %2d %7.0f Hz  ceiling %5.1f dB  removed %5.1f  resGain %6.2f  local %d  bleed %6.1f\n", b, t.bandHz[(size_t) b], t.ceilingDb[(size_t) b], t.removedDb[(size_t) b], t.residualGainDb[(size_t) b], (int) t.localDominant[(size_t) b], t.bleedDb[(size_t) b]);
        std::printf ("  erle %.1f conf %.2f removed %.1f\n", t.erleDb, t.confidence, t.removedTotalDb);
        const auto& dg = eng.getCanceller().getDiagnostics (0);
        for (int k = 0; k <= hop; k += 16) std::printf ("   k%3d %6.0f Hz psiE %9.3g psiS %9.3g model %9.3g\n", k, k * sr / (2.0 * hop), dg.psiE[(size_t) k], dg.psiS[(size_t) k], dg.modelPow[(size_t) k]);
    }

    const int dmax = (int) std::ceil (GoboEngine::kMaxLookaheadMs * 0.001 * sr);
    juce::dsp::FFT fft ((int) std::round (std::log2 ((double) N)));
    std::vector<float> buf ((size_t) N * 2), bins ((size_t) (N / 2 + 1)), band ((size_t) BandLayout::kMaxBands);
    double wsum = 0.0, dsum = 0.0;
    for (int j = 0; j < logged; ++j)
    {
        const int end = (j + 1) * hop - dmax;          // frame j covers input [end - N, end)
        if (end - N < (int) (tStart * sr)) continue;
        std::fill (buf.begin(), buf.end(), 0.0f);
        for (int i = 0; i < N; ++i)
        {
            const int idx = end - N + i;
            const float w = std::sqrt (0.5f - 0.5f * std::cos (2.0f * juce::MathConstants<float>::pi * (float) i / (float) N));
            buf[(size_t) i] = (idx >= 0 && idx < (int) sc.target.size()) ? sc.target[(size_t) idx] * w : 0.0f;
        }
        fft.performRealOnlyForwardTransform (buf.data(), true);
        for (int k = 0; k <= N / 2; ++k) bins[(size_t) k] = buf[(size_t) (2 * k)] * buf[(size_t) (2 * k)] + buf[(size_t) (2 * k + 1)] * buf[(size_t) (2 * k + 1)];
        L.pool (bins.data(), band.data());
        float mx = 0.0f;
        for (int b = 0; b < nb; ++b) mx = juce::jmax (mx, band[(size_t) b]);
        for (int b = 0; b < nb; ++b)
            if (band[(size_t) b] > mx * 1.0e-3f && mx > 1.0e-12f)   // target-active band (within 30 dB of the frame peak)
            {
                wsum += band[(size_t) b];
                dsum += band[(size_t) b] * std::abs ((double) log[(size_t) (j * nb + b)]);
            }
    }
    return wsum > 0.0 ? dsum / wsum : 0.0;
}

void t3TargetTransparency()
{
    const double sr = 48000.0;
    const double secs = quick ? 12.0 : 20.0;
    auto path = sig::roomPath (sr, 4.1, 0.35, 50.0, -18.0f, 7);
    auto sc = makeScenario (sr, secs, path, 0.0, true, 3);

    Rig rig (sr, 512, 1, 2);
    rig.set (ids::residual, 0.0f);
    rig.set (ids::pathLength, 60.0f);
    rig.set (ids::refMode, 1.0f);   // mono sum
    auto out = rig.run ({ sc.mic }, { sc.ref, sc.ref });
    const double s = sdr (out[0], sc.target, rig.latency(), sr, secs - 5.0, secs);
    const double in = sdr (delayed (sc.mic, rig.latency()), sc.target, rig.latency(), sr, secs - 5.0, secs);

    // What any linear filter can learn from this reference (oracle: clean bleed, trained offline)
    const double oracle = wienerOracleSdr (sc.ref, sc.bleed, sc.target, sr, secs - 5.0, secs - 5.0, secs, 0.06);
    report ("T3", "vocal + beat bleed (0 dB), linear only: SDR >= 15 dB", s >= 15.0,
            "in " + dB (in) + " -> out " + dB (s) + "  (offline Wiener bound " + dB (oracle) + ")");

    // Same take with the residual stage at its default: apply the logged post-stage gains to
    // the clean vocal alone and measure its ERB-band level deviation on vocal-active frames.
    const double dev = targetDeviationWithResidual (sc, sr, 0.6f, secs - 8.0);
    report ("T3", "residual 60 %: vocal band-level deviation <= 1.0 dB", dev <= 1.0, dB (dev));
}

void t4DoubleTalk()
{
    const double sr = 48000.0;
    auto path = sig::roomPath (sr, 4.1, 0.35, 50.0, -18.0f, 7);
    const double secs = quick ? 8.0 : 12.0;
    auto sc = makeScenario (sr, secs, path, 10.0, true, 4);

    Rig rig (sr, 512, 1, 2);
    rig.set (ids::residual, 0.0f);
    rig.set (ids::pathLength, 60.0f);
    rig.set (ids::refMode, 1.0f);
    auto out = rig.run ({ sc.mic }, { sc.ref, sc.ref });
    const int L = rig.latency();
    const Vec micAl = delayed (sc.mic, L);

    double worst = -100.0;
    const int win = (int) (0.1 * sr);
    for (int a = L; a + win < (int) out[0].size(); a += win)
        worst = juce::jmax (worst, ratioDb (sig::energy (out[0], a, a + win), sig::energy (micAl, a, a + win)));
    report ("T4", "double talk from t = 0 (+10 dB vocal): never louder than +0.3 dB", worst <= 0.3, "worst 100 ms window " + dB (worst));

    const double e = erle (out[0], sc.bleed, sc.target, L, sr, secs - 3.0, secs);
    report ("T4", "double talk: ERLE >= 10 dB by the end", e >= 10.0, dB (e));
}

void t5CloseMic()
{
    const double sr = 48000.0;
    const int n = (int) (sr * (quick ? 8.0 : 12.0));
    // hat mic picks up the snare, snare mic picks up the hat
    auto hat = sig::white (n, 21, 0.2f);
    {
        using C = juce::dsp::IIR::Coefficients<float>;
        juce::dsp::IIR::Filter<float> hp (C::makeHighPass (sr, 5000.0));
        for (int i = 0; i < n; ++i)
        {
            const double t = std::fmod (i / sr, 0.163);
            hat[(size_t) i] = hp.processSample (hat[(size_t) i]) * (float) std::exp (-t * 40.0);
        }
    }
    auto snare = sig::voice (sr, n, 22, 190.0);
    sig::scaleTo (snare, hat, 6.0);

    Vec a ((size_t) (0.02 * sr), 0.0f), b ((size_t) (0.02 * sr), 0.0f);
    sig::addTap (a, sr, 1.2, juce::Decibels::decibelsToGain (-12.0f));
    sig::addTap (a, sr, 3.1, juce::Decibels::decibelsToGain (-20.0f));
    sig::addTap (b, sr, 0.9, juce::Decibels::decibelsToGain (-10.0f));

    const Vec hatInSnareMic = sig::convolve (hat, a);
    const Vec snareMic = sig::add (snare, hatInSnareMic);
    const Vec hatMic   = sig::add (hat, sig::convolve (snare, b));

    Rig rig (sr, 512, 1, 1);
    rig.set (ids::residual, 0.0f);
    rig.set (ids::pathLength, 20.0f);
    rig.set (ids::sourceType, 1.0f);   // close mic
    auto out = rig.run ({ snareMic }, { hatMic });
    const int L = rig.latency();
    const double t1 = n / sr;

    // decompose: run the same processor state on each component is not possible,
    // so measure the wanted source via a fresh hold-mode pass with the learned model.
    juce::MemoryBlock state;
    rig.p->getStateInformation (state);
    Rig h (sr, 512, 1, 1, false);
    h.p->setStateInformation (state.getData(), (int) state.getSize());
    h.set (ids::adaptMode, 2.0f);
    h.prepare();
    auto snareOnly = h.run ({ snare }, { sig::convolve (snare, b) });
    h.prepare();
    auto hatOnly = h.run ({ hatInSnareMic }, { hat });

    const double snareChange = ratioDb (sig::energy (snareOnly[0], (int) ((t1 - 4) * sr), (int) (t1 * sr)),
                                        sig::energy (delayed (snare, L), (int) ((t1 - 4) * sr), (int) (t1 * sr)));
    const double hatRed = ratioDb (sig::energy (delayed (hatInSnareMic, L), (int) ((t1 - 4) * sr), (int) (t1 * sr)),
                                   sig::energy (hatOnly[0], (int) ((t1 - 4) * sr), (int) (t1 * sr)));
    report ("T5", "close-mic cross-bleed: wanted source changes <= 1 dB", std::abs (snareChange) <= 1.0, dB (snareChange));
    report ("T5", "close-mic cross-bleed: hat bleed reduced >= 10 dB", hatRed >= 10.0, dB (hatRed));
    juce::ignoreUnused (out);
}

void t6TrackHold()
{
    const double sr = 48000.0;
    const double secs = 12.0, jump = 8.0;
    const int n = (int) (sr * secs), j = (int) (sr * jump);
    auto ref = sig::pink (n, 31, 0.2f);
    auto p1 = sig::roomPath (sr, 2.0, 0.2, 40.0, -18.0f, 5);
    auto p2 = sig::roomPath (sr, 2.6, 0.2, 40.0, -18.0f, 5);
    auto b1 = sig::convolve (ref, p1), b2 = sig::convolve (ref, p2);
    Vec bleed ((size_t) n);
    for (int i = 0; i < n; ++i) bleed[(size_t) i] = i < j ? b1[(size_t) i] : b2[(size_t) i];

    {
        Rig rig (sr, 512, 1, 1);
        rig.set (ids::residual, 0.0f);
        rig.set (ids::pathLength, 60.0f);
        auto out = rig.run ({ bleed }, { ref });
        const double e = erle (out[0], bleed, {}, rig.latency(), sr, jump + 1.5, jump + 2.0);
        report ("T6", "track: path jump 2.0 -> 2.6 ms, ERLE >= 20 dB within 1.5 s", e >= 20.0, dB (e));
    }
    {
        Rig rig (sr, 512, 1, 1);
        rig.set (ids::residual, 0.0f);
        rig.set (ids::pathLength, 60.0f);
        juce::MemoryBlock before, after;
        auto out = rig.run ({ bleed }, { ref }, nullptr, [&] (int pos)
        {
            if (pos >= (int) (6.0 * sr) && pos < (int) (6.0 * sr) + 512) rig.set (ids::adaptMode, 2.0f);
            if (pos >= (int) (7.5 * sr) && pos < (int) (7.5 * sr) + 512) rig.p->getStateInformation (before);
        });
        rig.p->getStateInformation (after);
        report ("T6", "hold: model bit-identical across the path jump", before.getSize() > 0 && before == after,
                juce::String ((int) before.getSize()) + " bytes");
    }
    {
        Rig rig (sr, 512, 1, 1);
        rig.set (ids::adaptMode, 1.0f);       // learn
        rig.set (ids::learnTime, 2.0f);
        auto out = rig.run ({ Vec (bleed.begin(), bleed.begin() + (long) (sr * 4)) }, { Vec (ref.begin(), ref.begin() + (long) (sr * 4)) });
        report ("T6", "learn: locks into hold after learn time", rig.p->getEngine().isLearnComplete(), "");
    }
}

void t7PartialReduction()
{
    const double sr = 48000.0;
    auto path = sig::roomPath (sr, 4.1, 0.35, 50.0, -18.0f, 7);
    auto sc = makeScenario (sr, quick ? 6.0 : 8.0, path, -300.0, false, 6);
    const double t1 = quick ? 6.0 : 8.0;

    for (float r : { -6.0f, -12.0f, -24.0f })
    {
        Rig rig (sr, 512, 1, 1);
        rig.set (ids::residual, 0.0f);
        rig.set (ids::pathLength, 60.0f);
        rig.set (ids::reduction, r);
        auto out = rig.run ({ sc.mic }, { sc.ref });
        const int L = rig.latency();
        const double att = ratioDb (sig::energy (out[0], (int) ((t1 - 3) * sr), (int) (t1 * sr)),
                                    sig::energy (delayed (sc.bleed, L), (int) ((t1 - 3) * sr), (int) (t1 * sr)));
        report ("T7", "partial reduction " + juce::String (r, 0) + " dB is exact (+-0.5 dB)", std::abs (att - r) <= 0.5, "measured " + dB (att));
    }
}

void t8LateReference()
{
    const double sr = 48000.0;
    const int n = (int) (sr * 8.0);
    auto ref = sig::pink (n, 41, 0.2f);
    auto path = sig::roomPath (sr, 0.5, 0.15, 30.0, -18.0f, 3);
    auto bleed = sig::convolve (ref, path);
    const Vec lateRef = delayed (ref, (int) std::round (0.0025 * sr));   // bleed leads the reference by 2.0 ms

    for (int la : { 2, 0 })
    {
        Rig rig (sr, 512, 1, 1);
        rig.set (ids::residual, 0.0f);
        rig.set (ids::pathLength, 40.0f);
        rig.set (ids::lookahead, (float) la);
        auto out = rig.run ({ bleed }, { lateRef });
        const double e = erle (out[0], bleed, {}, rig.latency(), sr, 5.0, 8.0);
        if (la == 2)
            report ("T8", "reference 2 ms late, lookahead 3 ms: ERLE >= 25 dB", e >= 25.0, dB (e));
        else
        {
            std::vector<float> ir;
            rig.p->getEngine().copyLatestImpulseResponse (0, 0, ir);
            auto a = PathAnalysis::analyse (ir.data(), (int) ir.size(), 1, sr, 0);
            if (std::getenv ("DUMPIR")) { double tot = 0; for (auto v : ir) tot += v * v; for (int i = 0; i < 80; ++i) std::printf ("%d:%.4f ", i, ir[(size_t) i]); std::printf ("\n total %.4g\n", tot); }
            report ("T8", "reference 2 ms late, lookahead 0: flagged (before window / unclear path)", a.startsBeforeWindow || a.unclear,
                    "ERLE " + dB (e) + ", peak tap " + juce::String (a.peakIndex) + ", clarity " + dB (a.clarityDb));
        }
    }
}

void t9PathReadout()
{
    const double sr = 48000.0;
    const int n = (int) (sr * (quick ? 5.0 : 8.0));
    auto ref = sig::pink (n, 51, 0.2f);

    for (double d : { 0.5, 3.0, 12.0, 40.0 })
        for (bool inv : { false, true })
        {
            Vec path ((size_t) (0.08 * sr), 0.0f);
            sig::addTap (path, sr, d, inv ? -0.125f : 0.125f);
            auto bleed = sig::convolve (ref, path);
            Rig rig (sr, 512, 1, 1);
            rig.set (ids::residual, 0.0f);
            rig.set (ids::pathLength, 80.0f);
            rig.run ({ bleed }, { ref });
            std::vector<float> ir;
            rig.p->getEngine().copyLatestImpulseResponse (0, 0, ir);
            auto a = PathAnalysis::analyse (ir.data(), (int) ir.size(), 1, sr, juce::roundToInt (0.003 * sr));
            const bool ok = a.valid && std::abs (a.delayMs - d) <= 0.05 && a.inverted == inv && std::abs (a.peakDb - (-18.06)) <= 1.0;
            report ("T9", "path readout " + juce::String (d, 1) + " ms" + (inv ? " inverted" : ""), ok,
                    juce::String (a.delayMs, 3) + " ms, " + (a.inverted ? "-" : "+") + ", " + dB (a.peakDb) + ", " + juce::String (a.distanceM, 2) + " m");
        }

    // Export IR: the learned path written as a 32-bit float WAV that reads back with the tap where it
    // belongs - at the real path delay, with the lookahead window removed and the reference offset added
    for (float offsetMs : { 0.0f, 2.0f })
    {
        Vec path ((size_t) (0.08 * sr), 0.0f);
        sig::addTap (path, sr, 3.0, 0.125f);
        auto bleed = sig::convolve (ref, path);
        Rig rig (sr, 512, 1, 1);
        rig.set (ids::residual, 0.0f);
        rig.set (ids::pathLength, 80.0f);
        rig.set (ids::refOffset, offsetMs);
        rig.run ({ bleed }, { ref });
        const auto file = juce::File::getSpecialLocation (juce::File::tempDirectory)
                              .getNonexistentChildFile ("gobo_ir_export", ".wav");
        const bool written = rig.p->exportImpulseResponse (file);
        juce::WavAudioFormat wav;
        std::unique_ptr<juce::AudioFormatReader> rd (wav.createReaderFor (file.createInputStream().release(), true));
        bool ok = written && rd != nullptr && rd->bitsPerSample == 32 && rd->usesFloatingPointData && rd->lengthInSamples > 0;
        int peakAt = -1;
        if (ok)
        {
            juce::AudioBuffer<float> b ((int) rd->numChannels, (int) rd->lengthInSamples);
            rd->read (&b, 0, b.getNumSamples(), 0, true, true);
            float best = 0.0f;
            for (int i = 0; i < b.getNumSamples(); ++i)
                if (std::abs (b.getSample (0, i)) > best) { best = std::abs (b.getSample (0, i)); peakAt = i; }
        }
        rd.reset();
        file.deleteFile();
        const int expected = juce::roundToInt (0.003 * sr);
        report ("T9", "Export IR: 32-bit float WAV, tap at the path delay (offset " + juce::String (offsetMs, 0) + " ms)",
                ok && std::abs (peakAt - expected) <= 1,
                juce::String (written ? "written" : "not written") + ", peak at " + juce::String (peakAt) + " (expected " + juce::String (expected) + ")");
    }

    // RT60 on a synthetic exponential tail
    {
        auto path = sig::roomPath (sr, 2.0, 0.2, 240.0, -12.0f, 13, false, 1.0);
        auto bleed = sig::convolve (ref, path);
        Rig rig (sr, 512, 1, 1);
        rig.set (ids::residual, 0.0f);
        rig.set (ids::pathLength, 250.0f);
        rig.run ({ bleed }, { ref });
        std::vector<float> ir;
        rig.p->getEngine().copyLatestImpulseResponse (0, 0, ir);
        auto a = PathAnalysis::analyse (ir.data(), (int) ir.size(), 1, sr, juce::roundToInt (0.003 * sr));
        auto t = PathAnalysis::analyse (path.data(), (int) path.size(), 1, sr, 0);
        report ("T9", "RT60 readout within 15 % of the true path", a.rt60 > 0 && std::abs (a.rt60 - t.rt60) / t.rt60 <= 0.15,
                juce::String (a.rt60, 3) + " s (true " + juce::String (t.rt60, 3) + " s)");
    }
}

void t10Invariance()
{
    const double sr = 48000.0;
    auto path = sig::roomPath (sr, 4.1, 0.35, 50.0, -18.0f, 7);
    auto sc = makeScenario (sr, 4.0, path, 0.0, true, 8);

    std::vector<Vec> reference;
    bool allSame = true;
    juce::String detail;
    for (int bs : { 512, 1, 17, 64, 333, 4096, -1 })
    {
        Rig rig (sr, bs > 0 ? bs : 2048, 1, 2);
        juce::Random r (99);
        auto out = rig.run ({ sc.mic }, { sc.ref, sc.ref }, bs > 0 ? std::function<int (int)> (nullptr)
                                                                    : std::function<int (int)> ([&] (int) { return 1 + r.nextInt (2048); }));
        if (reference.empty()) { reference = out; continue; }
        double maxDiff = 0.0;
        for (size_t i = 0; i < out[0].size(); ++i) maxDiff = juce::jmax (maxDiff, (double) std::abs (out[0][i] - reference[0][i]));
        if (maxDiff != 0.0) { allSame = false; detail << "bs " << bs << " diff " << maxDiff << "; "; }
    }
    report ("T10", "bit-identical output for block sizes 1/17/64/333/512/4096/random", allSame, detail);

    double base = 0.0;
    for (double rate : { 48000.0, 44100.0, 88200.0, 96000.0, 176400.0, 192000.0 })
    {
        if (quick && rate > 100000.0) continue;
        auto p = sig::roomPath (rate, 4.1, 0.35, 50.0, -18.0f, 7);
        auto s = makeScenario (rate, 6.0, p, -300.0, false, 1);
        Rig rig (rate, 512, 1, 1);
        rig.set (ids::residual, 0.0f);
        rig.set (ids::pathLength, 60.0f);
        auto out = rig.run ({ s.mic }, { s.ref });
        const double e = erle (out[0], s.bleed, {}, rig.latency(), rate, 3.0, 6.0);
        if (rate == 48000.0) base = e;
        report ("T10", "convergence at " + juce::String (rate / 1000.0, 1) + " kHz (>= 28 dB)", e >= 28.0, dB (e) + " (48k: " + dB (base) + ")");
    }
}

void t10bOversizeBlocks()
{
    // Some hosts send blocks larger than announced in prepareToPlay; output must stay identical.
    const double sr = 48000.0;
    auto path = sig::roomPath (sr, 4.1, 0.35, 50.0, -18.0f, 7);
    auto sc = makeScenario (sr, 3.0, path, 0.0, true, 9);
    Rig ref (sr, 512, 1, 2);
    auto a = ref.run ({ sc.mic }, { sc.ref, sc.ref });

    GoboAudioProcessor p;
    juce::AudioProcessor::BusesLayout l;
    l.inputBuses.add (juce::AudioChannelSet::mono());
    l.inputBuses.add (juce::AudioChannelSet::stereo());
    l.outputBuses.add (juce::AudioChannelSet::mono());
    p.setBusesLayout (l);
    p.setRateAndBufferSizeDetails (sr, 64);
    p.prepareToPlay (sr, 64);                       // announces 64...
    const int n = (int) sc.mic.size(), big = 3000;  // ...delivers 3000
    juce::AudioBuffer<float> buf (3, big);
    juce::MidiBuffer midi;
    Vec out ((size_t) n, 0.0f);
    for (int pos = 0; pos < n; pos += big)
    {
        const int m = juce::jmin (big, n - pos);
        buf.setSize (3, m, false, false, true);
        buf.copyFrom (0, 0, sc.mic.data() + pos, m);
        buf.copyFrom (1, 0, sc.ref.data() + pos, m);
        buf.copyFrom (2, 0, sc.ref.data() + pos, m);
        p.processBlock (buf, midi);
        std::copy (buf.getReadPointer (0), buf.getReadPointer (0) + m, out.begin() + pos);
    }
    double maxDiff = 0.0;
    for (int i = 0; i < n; ++i) maxDiff = juce::jmax (maxDiff, (double) std::abs (out[(size_t) i] - a[0][(size_t) i]));
    report ("T10", "blocks larger than announced: identical output", maxDiff == 0.0, "max diff " + juce::String (maxDiff));
}

void t12Adversarial()
{
    const double sr = 48000.0;
    const int n = (int) (sr * 6.0);
    auto voice = sig::voice (sr, n, 61);
    sig::scaleTo (voice, sig::pink (n, 1, 0.2f), 0.0);
    auto noise = sig::white (n, 62, 0.3f);
    Vec inverted (voice);
    for (auto& x : inverted) x = -x;
    auto other = sig::pink (n, 63, 0.2f);
    auto bleedOther = sig::convolve (other, sig::roomPath (sr, 3.0, 0.2, 40.0, -12.0f, 4));
    Vec switching ((size_t) n);
    for (int i = 0; i < n; ++i) switching[(size_t) i] = ((i / (int) (0.5 * sr)) % 2 == 0) ? other[(size_t) i] : noise[(size_t) i];

    struct Case { const char* name; Vec mic, ref; };
    std::vector<Case> cases {
        { "reference = copy of target", voice, voice },
        { "reference = inverted target", voice, inverted },
        { "reference = uncorrelated noise +20 dB", voice, sig::white (n, 64, 3.0f) },
        { "reference switches source every 0.5 s", bleedOther, switching },
    };

    for (auto& c : cases)
    {
        Rig rig (sr, 512, 1, 1);
        rig.set (ids::residual, 0.0f);
        auto out = rig.run ({ c.mic }, { c.ref });
        const Vec micAl = delayed (c.mic, rig.latency());
        double worst = -100.0;
        const int win = (int) (0.2 * sr);
        for (int a = rig.latency(); a + win < n; a += win)
            if (sig::energy (micAl, a, a + win) > 1e-9)
                worst = juce::jmax (worst, ratioDb (sig::energy (out[0], a, a + win), sig::energy (micAl, a, a + win)));
        report ("T12", juce::String ("never worse: ") + c.name, worst <= 0.5, "worst 200 ms " + dB (worst));
    }
}

void t13Robustness()
{
    const double sr = 48000.0;
    const int n = (int) (sr * (quick ? 10.0 : 30.0));
    Vec mic ((size_t) n), ref ((size_t) n);
    float noiseLo = 1.0f, noiseHi = -1.0f;
    for (int i = 0; i < n; ++i)
    {
        const int seg = (i / (int) sr) % 6;
        const float sq = ((i / 50) % 2) ? 1.0f : -1.0f;
        switch (seg)
        {
            case 0: mic[(size_t) i] = 0.0f; ref[(size_t) i] = 0.0f; break;                    // silence
            case 1: mic[(size_t) i] = 1.0f; ref[(size_t) i] = -1.0f; break;                   // DC
            case 2: mic[(size_t) i] = sq; ref[(size_t) i] = sq; break;                        // full-scale square
            case 3: mic[(size_t) i] = 1e-39f * sq; ref[(size_t) i] = 1e-38f; break;           // denormals
            case 4: mic[(size_t) i] = 0.3f * std::sin (i * 0.01f); ref[(size_t) i] = 0.5f * sq; break;
            default:   // pseudo-noise in [-0.5, 0.5); unsigned: i * 7919 overflows an int after 5.6 s (UB)
                mic[(size_t) i] = (float) (((unsigned) i * 7919u) % 1000u) / 1000.0f - 0.5f; ref[(size_t) i] = mic[(size_t) i];
                noiseLo = juce::jmin (noiseLo, mic[(size_t) i]); noiseHi = juce::jmax (noiseHi, mic[(size_t) i]);
                break;
        }
    }
    report ("T13", "soak input: pseudo-noise segments stay in [-0.5, 0.5)", noiseLo >= -0.5f && noiseHi < 0.5f,
            juce::String (noiseLo, 3) + " .. " + juce::String (noiseHi, 3));

    Rig rig (sr, 256, 2, 2);
    juce::Random r (5);
    auto& params = rig.p->getParameters();
    auto out = rig.run ({ mic, ref }, { ref, mic }, nullptr,
        [&] (int)
        {
            auto* p = params[r.nextInt (params.size())];
            p->setValueNotifyingHost (r.nextFloat());
        },
        [&] (juce::AudioBuffer<float>& b)
        {
            if (r.nextInt (50) == 0)
                b.setSample (r.nextInt (b.getNumChannels()), r.nextInt (juce::jmax (1, b.getNumSamples())),
                             r.nextBool() ? std::numeric_limits<float>::quiet_NaN() : std::numeric_limits<float>::infinity());
        });
    float peak = 0.0f;
    for (auto& ch : out) for (auto x : ch) if (std::isfinite (x)) peak = juce::jmax (peak, std::abs (x));
    report ("T13", "soak: silence/DC/square/denormals/NaN/Inf + random automation", allFinite (out), "peak " + juce::String (peak, 2));
}

void t14RealtimeSafety()
{
    const double sr = 48000.0;
    Rig rig (sr, 256, 2, 2);
    const int n = (int) (sr * 10.0);
    auto b = sig::beat (sr, n, 71);
    auto mic = sig::convolve (b.first, sig::roomPath (sr, 3.0, 0.2, 40.0, -18.0f, 2));
    juce::Random r (3);
    auto& params = rig.p->getParameters();

    alloc::count = 0;
    rig.run ({ mic, mic }, { b.first, b.second }, nullptr,
        [&] (int pos)
        {
            alloc::watching = false;
            if ((pos / 256) % 20 == 0)
            {
                auto* p = params[r.nextInt (params.size())];
                p->setValueNotifyingHost (r.nextFloat());
            }
            if ((pos / 256) % 333 == 0)
            {
                rig.p->startLearn();
                rig.p->resetPath();
            }
            alloc::watching = true;
        });
    alloc::watching = false;
    report ("T14", "zero heap allocations inside processBlock (10 s, automation)", alloc::count.load() == 0,
            juce::String (alloc::count.load()) + " allocations");
}

void t15StateRecall()
{
    const double sr = 48000.0;
    auto path = sig::roomPath (sr, 4.1, 0.35, 50.0, -18.0f, 7);
    auto learn = makeScenario (sr, 6.0, path, -300.0, true, 81);
    auto test  = makeScenario (sr, 10.0, path, 0.0, true, 82);

    Rig a (sr, 512, 1, 2);
    a.set (ids::pathLength, 60.0f);
    a.run ({ learn.mic }, { learn.ref, learn.ref });
    a.set (ids::adaptMode, 2.0f);   // hold
    a.run ({ Vec (learn.mic.begin(), learn.mic.begin() + 48000) }, { Vec (learn.ref.begin(), learn.ref.begin() + 48000), Vec (learn.ref.begin(), learn.ref.begin() + 48000) });

    juce::MemoryBlock state;
    a.p->getStateInformation (state);

    Rig b (sr, 512, 1, 2, false);
    b.p->setStateInformation (state.getData(), (int) state.getSize());
    b.prepare();
    a.prepare();   // fresh signal history on both

    auto outA = a.run ({ test.mic }, { test.ref, test.ref });
    auto outB = b.run ({ test.mic }, { test.ref, test.ref });
    double maxDiff = 0.0;
    for (size_t i = 0; i < outA[0].size(); ++i) maxDiff = juce::jmax (maxDiff, (double) std::abs (outA[0][i] - outB[0][i]));
    const double e = erle (outB[0], test.bleed, test.target, b.latency(), sr, 1.0, 10.0);
    report ("T15", "state recall in hold: restored instance is bit-identical", maxDiff == 0.0,
            juce::String ((int) state.getSize() / 1024) + " KiB state, max diff " + juce::String (maxDiff) + ", ERLE " + dB (e));
}

void t15bParamRecall()
{
    juce::Random r (17);
    auto ap = std::make_unique<GoboAudioProcessor>();   // heap: ~425 KB each (Windows' main stack is 1 MB)
    auto& a = *ap;
    for (auto* p : a.getParameters())
        if (p != a.getBypassParameter())
            p->setValueNotifyingHost (r.nextFloat());
    juce::MemoryBlock state;
    a.getStateInformation (state);
    auto bp = std::make_unique<GoboAudioProcessor>();
    auto& b = *bp;
    b.setStateInformation (state.getData(), (int) state.getSize());
    int bad = 0;
    for (int i = 0; i < a.getParameters().size(); ++i)
        if (std::abs (a.getParameters()[i]->getValue() - b.getParameters()[i]->getValue()) > 1e-4f)
        {
            ++bad;
            std::printf ("    %s: %.4f vs %.4f\n", a.getParameters()[i]->getName (32).toRawUTF8(), a.getParameters()[i]->getValue(), b.getParameters()[i]->getValue());
        }
    report ("T15", "all parameters restored by setStateInformation", bad == 0, juce::String (bad) + " mismatches, " + juce::String ((int) state.getSize()) + " bytes");
}


void t19Nonlinear()
{
    const double sr = 48000.0;
    const double secs = quick ? 10.0 : 14.0;
    const int n = (int) (sr * secs);
    auto b = sig::beat (sr, n, 191);
    Vec ref = sig::add (b.first, b.second);
    for (auto& x : ref) x *= 0.5f;
    // overdriven monitor: soft clip before the room
    Vec driven (ref);
    const float k = std::tanh (1.5f);
    float pk = 0.0f;
    for (auto x : ref) pk = juce::jmax (pk, std::abs (x));
    for (auto& x : driven) x = std::tanh (1.5f * x / pk) / k * pk;
    auto bleed = sig::convolve (driven, sig::roomPath (sr, 4.1, 0.35, 120.0, -18.0f, 7));

    for (float res : { 0.0f, 0.6f })
    {
        Rig rig (sr, 512, 1, 1);
        rig.set (ids::pathLength, 120.0f);
        rig.set (ids::residual, res);
        auto out = rig.run ({ bleed }, { ref });
        const double e = erle (out[0], bleed, {}, rig.latency(), sr, secs - 4.0, secs);
        if (res == 0.0f) report ("T19", "overdriven speaker: linear ERLE >= 15 dB", e >= 15.0, dB (e));
        else             report ("T19", "overdriven speaker + residual 60 %: total >= 20 dB", e >= 20.0, dB (e));
    }
}

void t20MovingPath()
{
    const double sr = 48000.0;
    const double secs = 12.0;
    const int n = (int) (sr * secs);
    auto ref = sig::pink (n, 201, 0.2f);
    // direct delay modulated 2.0 -> 2.4 -> 2.0 ms over 6 s (windowed-sinc fractional delay)
    Vec bleed ((size_t) n, 0.0f);
    const float g = juce::Decibels::decibelsToGain (-18.0f);
    for (int i = 0; i < n; ++i)
    {
        const double t = i / sr;
        const double d = (2.2 - 0.2 * std::cos (2.0 * juce::MathConstants<double>::pi * t / 6.0)) * 0.001 * sr;
        const int i0 = (int) std::floor (i - d);
        double acc = 0.0;
        for (int j = i0 - 16; j <= i0 + 16; ++j)
        {
            if (j < 0 || j >= n) continue;
            const double x = (i - d) - j;
            const double sinc = std::abs (x) < 1e-9 ? 1.0 : std::sin (juce::MathConstants<double>::pi * x) / (juce::MathConstants<double>::pi * x);
            const double w = 0.5 + 0.5 * std::cos (juce::MathConstants<double>::pi * x / 17.0);
            acc += ref[(size_t) j] * sinc * w;
        }
        bleed[(size_t) i] = (float) acc * g;
    }
    {
        // the speaker/room band-limits the bleed (as in every other path)
        using C = juce::dsp::IIR::Coefficients<float>;
        juce::dsp::IIR::Filter<float> hp (C::makeHighPass (sr, 80.0)), lp (C::makeLowPass (sr, 8000.0));
        for (auto& v : bleed) v = lp.processSample (hp.processSample (v));
    }
    auto voice = sig::voice (sr, n, 202);
    sig::scaleTo (voice, bleed, -6.0);
    auto mic = sig::add (bleed, voice);

    Rig rig (sr, 512, 1, 1);
    rig.set (ids::residual, 0.0f);
    rig.set (ids::pathLength, 40.0f);
    rig.set (ids::speed, 1.0f);   // moving performers: fastest tracking
    auto out = rig.run ({ mic }, { ref });
    std::vector<double> e;
    for (double t = 2.0; t + 0.5 <= secs; t += 0.5)
        e.push_back (erle (out[0], bleed, voice, rig.latency(), sr, t, t + 0.5));
    std::sort (e.begin(), e.end());
    const double med = e[e.size() / 2];
    report ("T20", "moving singer (0.2 ms/s, Speed 100 %): median ERLE >= 14 dB", med >= 14.0, dB (med));

    const Vec micAl = delayed (mic, rig.latency());
    double worst = -100.0;
    const int win = (int) (0.2 * sr);
    for (int a = rig.latency(); a + win < n; a += win)
        worst = juce::jmax (worst, ratioDb (sig::energy (out[0], a, a + win), sig::energy (micAl, a, a + win)));
    report ("T20", "moving singer: never louder than +0.5 dB", worst <= 0.5, dB (worst));
}

void t21AutoRef()
{
    const double sr = 48000.0;
    const double secs = 16.0;
    const int n = (int) (sr * secs);
    auto pl = sig::roomPath (sr, 3.0, 0.2, 60.0, -18.0f, 3);
    auto pr = sig::roomPath (sr, 5.5, 0.2, 60.0, -20.0f, 4);

    // (i) correlated stereo reference: stays mono-sum
    {
        auto x = sig::pink (n, 211, 0.2f);
        Vec xr (x);
        for (size_t i = 0; i < xr.size(); ++i) xr[i] = 0.98f * x[i] + 0.02f * x[(i * 7919) % xr.size()];
        auto bleed = sig::add (sig::convolve (x, pl), sig::convolve (xr, pr));
        Rig rig (sr, 512, 1, 2);
        rig.set (ids::residual, 0.0f);
        rig.run ({ bleed }, { x, xr });
        auto& tb = rig.p->getTelemetry(); tb.acquire();
        report ("T21", "auto: correlated stereo reference stays mono-sum", tb.front().refModeInEffect == 0,
                "C_LR " + juce::String (tb.front().refCoherence, 3));
    }
    // (ii) decorrelated stereo reference with distinct paths: promotes to dual and beats mono
    {
        auto l = sig::pink (n, 212, 0.2f), r = sig::pink (n, 213, 0.2f);
        auto bleed = sig::add (sig::convolve (l, pl), sig::convolve (r, pr));
        double eAuto = 0, eMono = 0;
        int mode = -1;
        for (int m : { 0, 1 })
        {
            Rig rig (sr, 512, 1, 2);
            rig.set (ids::residual, 0.0f);
            rig.set (ids::refMode, (float) m);
            auto out = rig.run ({ bleed }, { l, r });
            const double e = erle (out[0], bleed, {}, rig.latency(), sr, secs - 3.0, secs);
            if (m == 0) { eAuto = e; auto& tb = rig.p->getTelemetry(); tb.acquire(); mode = tb.front().refModeInEffect; }
            else eMono = e;
        }
        report ("T21", "auto: decorrelated reference promotes to dual, ERLE >= mono + 6 dB", mode == 1 && eAuto >= eMono + 6.0,
                "auto " + dB (eAuto) + " vs mono " + dB (eMono));
    }
}

void t22OffsetFinder()
{
    const double sr = 48000.0;
    for (double offMs : { 37.0, 187.0, 480.0, -6.0 })
    {
        const double secs = 16.0;
        const int n = (int) (sr * secs);
        auto ref = sig::pink (n, 221, 0.2f);
        auto bl = sig::convolve (ref, sig::roomPath (sr, 0.0, 0.15, 40.0, -16.0f, 5));
        Vec bleed ((size_t) n, 0.0f), refIn ((size_t) n, 0.0f);
        const int o = (int) std::round (std::abs (offMs) * 0.001 * sr);
        for (int i = 0; i < n; ++i)
        {
            bleed[(size_t) i] = offMs >= 0 ? (i >= o ? bl[(size_t) (i - o)] : 0.0f) : bl[(size_t) i];
            refIn[(size_t) i] = offMs >= 0 ? ref[(size_t) i] : (i >= o ? ref[(size_t) (i - o)] : 0.0f);
        }
        Rig rig (sr, 512, 1, 1);
        rig.set (ids::residual, 0.0f);
        rig.set (ids::pathLength, 40.0f);
        rig.p->startOffsetSearch();
        const int half = n / 2;
        rig.run ({ Vec (bleed.begin(), bleed.begin() + half) }, { Vec (refIn.begin(), refIn.begin() + half) });
        for (int k = 0; k < 50 && rig.p->getOffsetStatus().stage == OffsetFinder::Stage::analysing; ++k)
            juce::Thread::sleep (20);
        const auto st = rig.p->getOffsetStatus();
        const bool found = st.stage == OffsetFinder::Stage::found && std::abs (st.lagMs - offMs) <= 0.25;
        rig.p->applyFoundOffset();
        auto out = rig.run ({ Vec (bleed.begin() + half, bleed.end()) }, { Vec (refIn.begin() + half, refIn.end()) });
        const Vec tail (bleed.begin() + half, bleed.end());
        const double e = erle (out[0], tail, {}, rig.latency(), sr, 4.0, secs / 2.0);
        report ("T22", "offset finder " + juce::String (offMs, 0) + " ms: detected +-0.25 ms, ERLE >= 25 dB after Apply",
                found && e >= 25.0, "found " + juce::String (st.lagMs, 2) + " ms (PSR " + juce::String (st.psrDb, 1) + " dB), ERLE " + dB (e));
    }
}

void t22bAutoOffset()
{
    // Nobody presses anything: the watchdog notices the missing path and measures the offset.
    const double sr = 48000.0;
    const int n = (int) (sr * 16.0);
    auto ref = sig::pink (n, 222, 0.2f);
    auto bl = sig::convolve (ref, sig::roomPath (sr, 2.0, 0.15, 40.0, -16.0f, 6));
    const Vec bleed = delayed (bl, (int) std::round (0.187 * sr));
    Rig rig (sr, 512, 1, 1);
    const int chunk = (int) (sr * 0.1);
    for (int pos = 0; pos + chunk <= n; pos += chunk)
    {
        rig.run ({ Vec (bleed.begin() + pos, bleed.begin() + pos + chunk) }, { Vec (ref.begin() + pos, ref.begin() + pos + chunk) });
        rig.p->housekeepingTick();   // what the 10 Hz timer does
        if (rig.p->getOffsetStatus().stage == OffsetFinder::Stage::analysing)
            for (int k = 0; k < 50 && rig.p->getOffsetStatus().stage == OffsetFinder::Stage::analysing; ++k) juce::Thread::sleep (10);
    }
    const auto st = rig.p->getOffsetStatus();
    report ("T22", "watchdog finds a 187 ms record offset by itself", st.stage == OffsetFinder::Stage::found && std::abs (st.lagMs - 189.0) <= 0.5,
            "found " + juce::String (st.lagMs, 2) + " ms, automatic " + juce::String (rig.p->wasOffsetSearchAutomatic() ? "yes" : "no"));
}

//==============================================================================
// T27: regressions for the multi-agent review findings
Vec taps (double sr, std::initializer_list<std::pair<double, float>> msGain, int len)
{
    Vec h ((size_t) len, 0.0f);
    for (auto [ms, g] : msGain) { const int i = (int) std::lround (ms * 0.001 * sr); if (i < len) h[(size_t) i] += g; }
    return h;
}

GoboTelemetry latestTelemetry (Rig& rig)
{
    auto& tb = rig.p->getTelemetry();
    tb.acquire();
    return tb.front();
}

void t27Regressions()
{
    const double sr = 48000.0;
    // (a) dragging REF_OFFSET in Hold, then back: the learned path must survive (no double shifts)
    {
        const int n = (int) (sr * 14.0);
        auto ref = sig::pink (n, 301, 0.2f);
        auto bleed = sig::convolve (ref, sig::roomPath (sr, 3.0, 0.2, 40.0, -14.0f, 31));
        Rig rig (sr, 256, 1, 1);
        rig.set (ids::residual, 0.0f);
        rig.set (ids::pathLength, 60.0f);
        const int learnN = (int) (sr * 6.0);
        rig.run ({ Vec (bleed.begin(), bleed.begin() + learnN) }, { Vec (ref.begin(), ref.begin() + learnN) });
        rig.set (ids::adaptMode, (float) GoboParams::hold);
        const int segN = (int) (sr * 2.0);
        auto before = rig.run ({ Vec (bleed.begin() + learnN, bleed.begin() + learnN + segN) }, { Vec (ref.begin() + learnN, ref.begin() + learnN + segN) });
        const double e0 = erle (before[0], Vec (bleed.begin() + learnN, bleed.begin() + learnN + segN), {}, rig.latency(), sr, 0.5, 2.0);
        // drag 0 -> 2 ms and back in 0.1 ms steps, one step per 256-sample block (faster than the 4-hop sweep)
        int step = 0;
        const int dragN = 41 * 256;
        rig.run ({ Vec (bleed.begin() + learnN + segN, bleed.begin() + learnN + segN + dragN) },
                 { Vec (ref.begin() + learnN + segN, ref.begin() + learnN + segN + dragN) }, nullptr,
                 [&] (int) { const int k = step++; const float ms = (float) (k <= 20 ? k : 40 - k) * 0.1f; rig.set (ids::refOffset, juce::jmax (0.0f, ms)); });
        const int a = learnN + segN + dragN;
        auto after = rig.run ({ Vec (bleed.begin() + a, bleed.begin() + a + segN) }, { Vec (ref.begin() + a, ref.begin() + a + segN) });
        const double e1 = erle (after[0], Vec (bleed.begin() + a, bleed.begin() + a + segN), {}, rig.latency(), sr, 0.5, 2.0);
        report ("T27", "Hold: dragging Ref Offset away and back keeps the path", e1 >= e0 - 1.5 && e0 > 15.0,
                "ERLE before " + dB (e0) + ", after " + dB (e1));
    }
    // (b) sample-rate change: the learned path is converted, not dropped, and Hold moves to Track
    {
        auto pathAt = [] (double rate) { return taps (rate, { { 4.0, 0.25f }, { 9.0, -0.12f }, { 17.0, 0.06f } }, (int) (0.05 * rate)); };
        Rig rig (sr, 512, 1, 1);
        rig.set (ids::residual, 0.0f);
        rig.set (ids::pathLength, 40.0f);
        const int n48 = (int) (sr * 8.0);
        auto ref48 = sig::pink (n48, 302, 0.2f);
        rig.run ({ sig::convolve (ref48, pathAt (sr)) }, { ref48 });
        rig.set (ids::adaptMode, (float) GoboParams::hold);
        rig.run ({ Vec ((size_t) 4096, 0.0f) }, { Vec ((size_t) 4096, 0.0f) });
        rig.sr = 96000.0;
        rig.prepare();
        rig.p->housekeepingTick();
        const int mode = juce::roundToInt (rig.p->getAPVTS().getRawParameterValue (ids::adaptMode)->load());
        const int n96 = (int) (96000.0 * 1.0);
        auto ref96 = sig::pink (n96, 303, 0.2f);
        auto bl96 = sig::convolve (ref96, pathAt (96000.0));
        auto out = rig.run ({ bl96 }, { ref96 });
        const double eConv = erle (out[0], bl96, {}, rig.latency(), 96000.0, 0.1, 0.5);
        Rig fresh (96000.0, 512, 1, 1);
        fresh.set (ids::residual, 0.0f);
        fresh.set (ids::pathLength, 40.0f);
        auto outF = fresh.run ({ bl96 }, { ref96 });
        const double eFresh = erle (outF[0], bl96, {}, fresh.latency(), 96000.0, 0.1, 0.5);
        report ("T27", "48 -> 96 kHz: path converted (beats a fresh start), Hold -> Track", mode == GoboParams::track && eConv >= 15.0 && eConv > eFresh + 6.0,
                "ERLE 0.1-0.5 s converted " + dB (eConv) + " vs fresh " + dB (eFresh) + ", mode " + juce::String (mode));
    }
    // (c) entering Learn from a preset / host after a finished pass is not flipped straight back to Hold
    {
        const int n = (int) (sr * 6.0);
        auto ref = sig::pink (n, 304, 0.2f);
        auto bleed = sig::convolve (ref, sig::roomPath (sr, 3.0, 0.2, 30.0, -14.0f, 32));
        Rig rig (sr, 512, 1, 1);
        rig.set (ids::learnTime, 2.0f);
        rig.p->startLearn();
        rig.run ({ bleed }, { ref });
        rig.p->housekeepingTick();
        const int afterPass = juce::roundToInt (rig.p->getAPVTS().getRawParameterValue (ids::adaptMode)->load());
        rig.set (ids::adaptMode, (float) GoboParams::learn);   // like a preset or the host's generic UI
        rig.p->housekeepingTick();                              // before any audio block
        const int afterReentry = juce::roundToInt (rig.p->getAPVTS().getRawParameterValue (ids::adaptMode)->load());
        report ("T27", "Learn entered from a preset stays in Learn", afterPass == GoboParams::hold && afterReentry == GoboParams::learn,
                "after pass " + juce::String (afterPass) + ", after re-entry " + juce::String (afterReentry));
    }
    // (d) Hold keeps the local-source estimates live: confidence and the residual stage stay on while the performer plays
    {
        const int n = (int) (sr * 14.0);
        auto ref = sig::pink (n, 305, 0.2f);
        auto bleed = sig::convolve (ref, sig::roomPath (sr, 3.0, 0.3, 60.0, -14.0f, 33));
        auto voice = sig::voice (sr, n, 306);
        for (int i = 0; i < n / 2; ++i) voice[(size_t) i] = 0.0f;   // bleed-only first half (learn there)
        auto mic = sig::add (bleed, voice, 2.0f);
        Rig rig (sr, 512, 1, 1);
        rig.set (ids::learnTime, 4.0f);
        rig.p->startLearn();
        rig.run ({ Vec (mic.begin(), mic.begin() + n / 2) }, { Vec (ref.begin(), ref.begin() + n / 2) });
        rig.p->housekeepingTick();
        rig.run ({ Vec (mic.begin() + n / 2, mic.end()) }, { Vec (ref.begin() + n / 2, ref.end()) });
        const auto t = latestTelemetry (rig);
        report ("T27", "Hold with the performer playing: confidence and estimates stay live", t.confidence >= 0.5f,
                "confidence " + juce::String (t.confidence, 2) + ", ERLE est " + juce::String (t.erleDb, 1) + " dB");
    }
    // (e) A/B slots survive a save / restore
    {
        Rig a (sr, 512, 1, 1);
        a.set (ids::reduction, -12.0f);
        a.p->selectAbSlot (1);
        a.set (ids::reduction, -30.0f);
        juce::MemoryBlock st;
        a.p->getStateInformation (st);
        Rig b (sr, 512, 1, 1);
        b.p->setStateInformation (st.getData(), (int) st.getSize());
        const bool slotOk = b.p->getAbSlot() == 1;
        b.p->selectAbSlot (0);
        const float redA = b.p->getAPVTS().getRawParameterValue (ids::reduction)->load();
        report ("T27", "A/B slots and the active slot are saved", slotOk && std::abs (redA + 12.0f) < 0.01f,
                "slot " + juce::String (b.p->getAbSlot()) + ", A reduction " + juce::String (redA, 1));
    }
    // (f) offset search on a reverberant path (early reflections must not count as rivals)
    {
        const int n = (int) (sr * 16.0);
        auto ref = sig::pink (n, 307, 0.2f);
        auto bl = delayed (sig::convolve (ref, sig::roomPath (sr, 3.0, 0.35, 120.0, -14.0f, 34)), (int) std::lround (0.120 * sr));
        Rig rig (sr, 512, 1, 1);
        rig.p->startOffsetSearch();
        rig.run ({ Vec (bl.begin(), bl.begin() + n / 2) }, { Vec (ref.begin(), ref.begin() + n / 2) });
        for (int k = 0; k < 100 && rig.p->getOffsetStatus().stage == OffsetFinder::Stage::analysing; ++k) juce::Thread::sleep (20);
        const auto st = rig.p->getOffsetStatus();
        report ("T27", "offset search on a reverberant room (RT60 0.35 s, 120 ms)", st.stage == OffsetFinder::Stage::found && std::abs (st.lagMs - 123.0) <= 0.5,
                "found " + juce::String (st.lagMs, 2) + " ms, PSR " + juce::String (st.psrDb, 1) + " dB");
    }
}

//==============================================================================
// T28: regressions for the second audit (presets, undo, state, test hygiene)
float plainValue (GoboAudioProcessor& p, const juce::String& id)
{
    auto* prm = dynamic_cast<juce::RangedAudioParameter*> (p.getAPVTS().getParameter (id));
    return prm->convertFrom0to1 (prm->getValue());
}

bool same (float a, float b) { return std::abs (a - b) < 1.0e-4f; }

/** User presets go to a scratch folder for the lifetime of this object, never to the user's own. */
struct ScopedPresetFolder
{
    juce::File dir { juce::File::getSpecialLocation (juce::File::tempDirectory).getNonexistentChildFile ("GoboTestPresets", {}) };
    ScopedPresetFolder()  { dir.createDirectory(); PresetManager::setUserPresetFolderForTesting (dir); }
    ~ScopedPresetFolder() { PresetManager::setUserPresetFolderForTesting ({}); dir.deleteRecursively(); }
};

int presetIndex (PresetManager& pm, const juce::String& name)
{
    for (int i = 0; i < pm.getNumPresets(); ++i)
        if (pm.getPreset (i).name == name) return i;
    return -1;
}

/** A knob drag through the real control (SliderAttachment: one gesture, one undo transaction). */
void dragKnob (ArcKnob& knob, double value)
{
    juce::Slider::ScopedDragNotification drag (knob.getSlider());
    knob.getSlider().setValue (value, juce::sendNotificationSync);
}

void t28AuditRegressions()
{
    const double sr = 48000.0;
    // (a) the bleed arrives 6 ms before the reference, so Apply measures the alignment into Lookahead (10 ms).
    //     Apply is its own undo step, and loading a preset (Lookahead 3 ms) must not shorten it.
    {
        const double secs = 24.0;
        const int n = (int) (sr * secs);
        auto ref = sig::pink (n, 221, 0.2f);
        auto bleed = sig::convolve (ref, sig::roomPath (sr, 0.0, 0.15, 40.0, -16.0f, 5));
        const int o = (int) std::lround (0.006 * sr);
        Vec refIn ((size_t) n, 0.0f);
        for (int i = o; i < n; ++i) refIn[(size_t) i] = ref[(size_t) (i - o)];
        const int seg = n / 3;
        auto part = [seg] (const Vec& v, int k) { return Vec (v.begin() + k * seg, v.begin() + (k + 1) * seg); };

        Rig rig (sr, 512, 1, 1);
        auto& apvts = rig.p->getAPVTS();
        auto& um = rig.p->getUndoManager();
        ArcKnob residual (apvts, ids::residual, "Residual", {});
        dragKnob (residual, 0.0);   // the user turns Residual to 0 %
        rig.p->startOffsetSearch();
        rig.run ({ part (bleed, 0) }, { part (refIn, 0) });
        for (int k = 0; k < 100 && rig.p->getOffsetStatus().stage == OffsetFinder::Stage::analysing; ++k) juce::Thread::sleep (20);
        rig.p->applyFoundOffset();
        const float laApplied = plainValue (*rig.p, ids::lookahead);
        juce::ignoreUnused (apvts.copyState());   // what the APVTS timer does
        um.undo();
        const float laUndone = plainValue (*rig.p, ids::lookahead), resUndone = plainValue (*rig.p, ids::residual);
        um.redo();
        report ("T28", "Apply offset is one undo step (the Residual drag before it stays)",
                same (laApplied, 3.0f) && same (laUndone, 2.0f) && same (resUndone, 0.0f) && same (plainValue (*rig.p, ids::lookahead), 3.0f),
                "Lookahead idx " + juce::String (laApplied, 0) + ", after Undo " + juce::String (laUndone, 0) + " with Residual "
                    + juce::String (resUndone, 2));

        rig.run ({ part (bleed, 1) }, { part (refIn, 1) });
        rig.p->getPresets().load (0);   // "Beat over Monitors (Vocal)": Lookahead 3 ms
        const float laPreset = plainValue (*rig.p, ids::lookahead);
        const bool shownEdited = rig.p->getPresets().isCurrentModified();
        rig.set (ids::residual, 0.0f);   // the linear stage only
        auto out = rig.run ({ part (bleed, 2) }, { part (refIn, 2) });
        const double e = erle (out[0], part (bleed, 2), {}, rig.latency(), sr, 4.0, secs / 3.0);
        report ("T28", "a preset keeps the measured Lookahead (bleed 6 ms early): ERLE >= 25 dB", same (laPreset, 3.0f) && e >= 25.0,
                "Lookahead idx " + juce::String (laPreset, 0) + ", ERLE " + dB (e));
        report ("T28", "the header shows that preset as loaded, not edited", ! shownEdited, rig.p->getPresets().getCurrentName());
    }

    // (b) Hold in user presets: saved as Track; a stored Hold starts in Track when there is no learned path
    {
        ScopedPresetFolder folder;
        const int n = (int) (sr * 12.0);
        auto ref = sig::pink (n, 7, 0.2f);
        auto bleed = sig::convolve (ref, sig::roomPath (sr, 3.0, 0.15, 40.0, -16.0f, 5));
        auto runTicking = [&] (Rig& r) { return r.run ({ bleed }, { ref }, nullptr, [&r] (int pos) { if ((pos / 512) % 9 == 0) r.p->housekeepingTick(); }); };

        Rig a (sr, 512, 1, 1);   // session 1: "Learn & Hold (Static Room)" locks, Floor edited, saved as "My Room"
        a.p->getPresets().load (5);
        runTicking (a);
        const int lockedMode = juce::roundToInt (plainValue (*a.p, ids::adaptMode));
        a.set (ids::floor, -24.0f);
        a.p->getPresets().saveUser ("My Room");
        float stored = -1.0f;
        if (auto xml = juce::XmlDocument::parse (PresetManager::getUserPresetFile ("My Room")))
            for (auto* e : xml->getChildWithTagNameIterator ("PARAM"))
                if (e->getStringAttribute ("id") == ids::adaptMode) stored = (float) e->getDoubleAttribute ("value");
        report ("T28", "a preset saved after Learn locked stores Track, not Hold", lockedMode == GoboParams::hold && same (stored, 0.0f),
                "mode when saved " + juce::String (lockedMode) + ", stored ADAPT_MODE " + juce::String (stored, 0));

        Rig b (sr, 512, 1, 1);   // session 2: a new song
        b.p->getPresets().load (presetIndex (b.p->getPresets(), "My Room"));
        const int modeB = juce::roundToInt (plainValue (*b.p, ids::adaptMode));
        auto out = runTicking (b);
        const double e = erle (out[0], bleed, {}, b.latency(), sr, 6.0, 12.0);
        report ("T28", "that preset in a fresh instance adapts: ERLE >= 10 dB", modeB != GoboParams::hold && e >= 10.0,
                "mode " + juce::String (modeB) + ", ERLE 6-12 s " + dB (e));

        // a preset file written before this fix (or by hand) that stores Hold
        juce::XmlElement legacy ("GOBO_PRESET");
        legacy.setAttribute ("name", "Old Room");
        auto* pe = legacy.createNewChildElement ("PARAM");
        pe->setAttribute ("id", ids::adaptMode);
        pe->setAttribute ("value", 2.0);
        legacy.writeTo (PresetManager::getUserPresetFile ("Old Room"));
        Rig c (sr, 512, 1, 1);
        c.p->getPresets().load (presetIndex (c.p->getPresets(), "Old Room"));
        a.p->getPresets().rescanUserPresets();
        a.p->getPresets().load (presetIndex (a.p->getPresets(), "Old Room"));   // a has a learned path
        const int freshMode = juce::roundToInt (plainValue (*c.p, ids::adaptMode)), learnedMode = juce::roundToInt (plainValue (*a.p, ids::adaptMode));
        report ("T28", "a stored Hold starts in Track without a learned path, holds with one",
                freshMode == GoboParams::track && learnedMode == GoboParams::hold,
                "fresh " + juce::String (freshMode) + ", learned " + juce::String (learnedMode));
    }

    // (c) the loaded preset is known by identity, not by its position in the list
    {
        ScopedPresetFolder folder;
        auto p = std::make_unique<GoboAudioProcessor>();
        auto& pm = p->getPresets();
        for (auto [name, red] : { std::pair<const char*, float> { "Bravo", -10.0f }, { "Charlie", -20.0f }, { "Delta", -30.0f } })
        {
            p->getAPVTS().getParameter (ids::reduction)->setValueNotifyingHost (
                p->getAPVTS().getParameter (ids::reduction)->convertTo0to1 (red));
            pm.saveUser (name);
        }
        pm.load (presetIndex (pm, "Charlie"));
        pm.deleteUser (pm.getCurrentIndex());
        report ("T28", "deleting the loaded user preset selects Default, not its neighbour", pm.getCurrentIndex() == -1, pm.getCurrentName());

        pm.load (presetIndex (pm, "Delta"));
        juce::MemoryBlock st;
        p->getStateInformation (st);
        {
            auto other = std::make_unique<GoboAudioProcessor>();   // another instance saves a preset sorted before it
            other->getPresets().saveUser ("Alpha");
        }
        auto q = std::make_unique<GoboAudioProcessor>();
        q->setStateInformation (st.getData(), (int) st.getSize());
        const auto restored = q->getPresets().getCurrentName();
        report ("T28", "a session restores its user preset by name, not by list position", restored == "Delta", restored);
        const auto askBravo = q->getPresets().getPresetReplacedBySaving ("Bravo"), askDelta = q->getPresets().getPresetReplacedBySaving ("Delta");
        report ("T28", "Save asks before overwriting another preset's file, not the loaded one's",
                askBravo == "Bravo" && askDelta.isEmpty(), "Bravo: '" + askBravo + "', Delta: '" + askDelta + "'");

        // sessions from before identities stored a list position: a factory one is kept, a user one is not trusted
        auto legacySelection = [&] (int position)
        {
            auto xml = juce::AudioProcessor::getXmlFromBinary (st.getData(), (int) st.getSize());
            xml->removeAttribute ("presetName");
            xml->removeAttribute ("presetFactory");
            xml->setAttribute ("preset", position);
            juce::MemoryBlock old;
            juce::AudioProcessor::copyXmlToBinary (*xml, old);
            auto r = std::make_unique<GoboAudioProcessor>();
            r->setStateInformation (old.getData(), (int) old.getSize());
            return r->getPresets().getCurrentName();
        };
        const auto oldFactory = legacySelection (1), oldUser = legacySelection (pm.getNumFactoryPresets());
        report ("T28", "old sessions: factory preset kept, user list position not trusted",
                oldFactory == pm.getPreset (1).name && oldUser == "Default", oldFactory + " / " + oldUser);

        // A/B: each slot names the preset its settings came from, also after a reload
        auto r = std::make_unique<GoboAudioProcessor>();
        r->getPresets().load (0);
        r->selectAbSlot (1);
        r->getPresets().load (4);
        r->selectAbSlot (0);
        const auto nameA = r->getPresets().getCurrentName();
        const bool editedA = r->getPresets().isCurrentModified();
        juce::MemoryBlock abState;
        r->getStateInformation (abState);
        auto s = std::make_unique<GoboAudioProcessor>();
        s->setStateInformation (abState.getData(), (int) abState.getSize());
        s->selectAbSlot (1);
        const auto nameB = s->getPresets().getCurrentName();
        report ("T28", "A/B: each slot names its own preset (also after a reload)",
                nameA == pm.getPreset (0).name && ! editedA && nameB == pm.getPreset (4).name, nameA + " / " + nameB);
    }

    // (c2) preset files are told apart the way the file system does: "Bravo" and "bravo" are two presets on
    //      Linux (a rescan must not move the selection to the other one, and saving over it asks first), one
    //      file on macOS and Windows (re-saving the loaded preset under the other spelling asks nothing)
    {
        ScopedPresetFolder folder;
        auto p = std::make_unique<GoboAudioProcessor>();
        auto& pm = p->getPresets();
        auto storedReduction = [] (const juce::String& fileName)
        {
            if (auto xml = juce::XmlDocument::parse (PresetManager::getUserPresetFolder().getChildFile (fileName)))
                for (auto* e : xml->getChildWithTagNameIterator ("PARAM"))
                    if (e->getStringAttribute ("id") == ids::reduction) return (float) e->getDoubleAttribute ("value");
            return 999.0f;
        };
        auto setReduction = [&p] (float v)
        {
            auto* prm = p->getAPVTS().getParameter (ids::reduction);
            prm->setValueNotifyingHost (prm->convertTo0to1 (v));
        };

        setReduction (-10.0f);
        pm.saveUser ("Bravo");
        if (juce::File::areFileNamesCaseSensitive())
        {
            setReduction (-30.0f);
            pm.saveUser ("bravo");
            pm.load (presetIndex (pm, "bravo"));
            pm.rescanUserPresets();   // what any Save or Delete does
            const auto shown = pm.getCurrentName();
            const auto ask = pm.getPresetReplacedBySaving ("Bravo");
            pm.saveUser (shown);      // Save under the name the header shows
            report ("T28", "case-variant user presets stay apart (rescan, Save asks before the other one)",
                    shown == "bravo" && ask == "Bravo" && same (storedReduction ("Bravo.goboPreset"), -10.0f)
                        && same (storedReduction ("bravo.goboPreset"), -30.0f),
                    "header '" + shown + "', Save 'Bravo' asks '" + ask + "', files Bravo "
                        + juce::String (storedReduction ("Bravo.goboPreset"), 0) + " / bravo " + juce::String (storedReduction ("bravo.goboPreset"), 0));
        }
        else
        {
            pm.load (presetIndex (pm, "Bravo"));
            const auto ask = pm.getPresetReplacedBySaving ("bravo");
            report ("T28", "case-variant name of the loaded preset is the same file here (Save asks nothing)",
                    ask.isEmpty() && pm.getCurrentName() == "Bravo", "Save 'bravo' asks '" + ask + "'");
        }
    }

    // (d) every user action is its own undo step; GOBO's own Learn lock joins none
    {
        auto p = std::make_unique<GoboAudioProcessor>();
        auto& apvts = p->getAPVTS();
        ArcKnob mix (apvts, ids::mix, "Mix", {});
        dragKnob (mix, 0.5);
        p->setHold (true);                         // HOLD before the APVTS timer wrote the drag
        juce::ignoreUnused (apvts.copyState());    // the timer
        p->getUndoManager().undo();
        report ("T28", "HOLD is one undo step (the Mix drag before it stays)",
                same (plainValue (*p, ids::mix), 0.5f) && same (plainValue (*p, ids::adaptMode), 0.0f) && p->getUndoManager().canUndo(),
                "after Undo: Mix " + juce::String (plainValue (*p, ids::mix), 2) + ", Adapt " + juce::String (plainValue (*p, ids::adaptMode), 0));
    }
    {
        auto p = std::make_unique<GoboAudioProcessor>();
        auto& apvts = p->getAPVTS();
        ArcKnob mix (apvts, ids::mix, "Mix", {}), red (apvts, ids::reduction, "Reduction", {});
        dragKnob (mix, 0.5);
        juce::Label* valueLabel = nullptr;
        for (auto* c : red.getChildren())
            if (auto* l = dynamic_cast<juce::Label*> (c)) valueLabel = l;
        if (valueLabel != nullptr)
            valueLabel->setText ("-6", juce::sendNotificationSync);   // click the value and type
        const float typed = plainValue (*p, ids::reduction);
        juce::ignoreUnused (apvts.copyState());
        p->getUndoManager().undo();
        report ("T28", "a typed value is one undo step (the Mix drag before it stays)",
                same (typed, -6.0f) && same (plainValue (*p, ids::mix), 0.5f) && same (plainValue (*p, ids::reduction), GoboParams::kFullReductionDb),
                "typed " + juce::String (typed, 1) + ", after Undo: Mix " + juce::String (plainValue (*p, ids::mix), 2)
                    + ", Reduction " + juce::String (plainValue (*p, ids::reduction), 1));
    }
    {
        const int n = (int) (sr * 6.0);
        auto ref = sig::pink (n, 304, 0.2f);
        auto bleed = sig::convolve (ref, sig::roomPath (sr, 3.0, 0.2, 30.0, -14.0f, 32));
        Rig rig (sr, 512, 1, 1);
        auto& apvts = rig.p->getAPVTS();
        auto& um = rig.p->getUndoManager();
        rig.set (ids::learnTime, 2.0f);
        juce::ignoreUnused (apvts.copyState());
        um.clearUndoHistory();
        ArcKnob mix (apvts, ids::mix, "Mix", {});
        dragKnob (mix, 0.5);
        rig.p->startLearn();                       // LEARN
        rig.run ({ bleed }, { ref });
        rig.p->housekeepingTick();                 // the pass locks: Learn -> Hold
        juce::ignoreUnused (apvts.copyState());
        const int locked = juce::roundToInt (plainValue (*rig.p, ids::adaptMode));
        um.undo();                                 // reverts LEARN, not the lock merged into something
        const int afterUndo = juce::roundToInt (plainValue (*rig.p, ids::adaptMode));
        const float mixAfterUndo = plainValue (*rig.p, ids::mix);
        um.undo();                                 // then the drag
        report ("T28", "the Learn lock joins no undo step: Undo reverts LEARN, then the drag",
                locked == GoboParams::hold && afterUndo == GoboParams::track && same (mixAfterUndo, 0.5f) && same (plainValue (*rig.p, ids::mix), 1.0f),
                "locked " + juce::String (locked) + ", Undo -> Adapt " + juce::String (afterUndo) + " Mix " + juce::String (mixAfterUndo, 2)
                    + ", Undo -> Mix " + juce::String (plainValue (*rig.p, ids::mix), 2));
    }

    // (e) a corrupt MODEL header (8192 x 4096 at 44.1 kHz, no data) is rejected before anything is sized from it
    {
        juce::MemoryOutputStream m;
        m.writeInt (0x474f424f); m.writeInt (2); m.writeInt (8192); m.writeInt (4096); m.writeDouble (44100.0);
        m.writeInt (0); m.writeInt (0); m.writeInt (0); m.writeBool (true); m.writeInt (0);
        Rig rig (sr, 512, 1, 1);
        juce::MemoryBlock st;
        rig.p->getStateInformation (st);
        auto xml = juce::AudioProcessor::getXmlFromBinary (st.getData(), (int) st.getSize());
        xml->createNewChildElement ("MODEL")->addTextElement (m.getMemoryBlock().toBase64Encoding());
        juce::MemoryBlock bad;
        juce::AudioProcessor::copyXmlToBinary (*xml, bad);
        alloc::largest = 0;
        alloc::watching = true;
        const double t0 = juce::Time::getMillisecondCounterHiRes();
        rig.p->setStateInformation (bad.getData(), (int) bad.getSize());
        const double ms = juce::Time::getMillisecondCounterHiRes() - t0;
        alloc::watching = false;
        rig.run ({ Vec (4096, 0.0f) }, { Vec (4096, 0.0f) });
        rig.p->housekeepingTick();
        report ("T28", "corrupt model header: rejected before allocating (largest < 4 MB)",
                alloc::largest.load() < ((size_t) 4 << 20) && ! rig.p->hasLearnedPath(),
                "largest allocation " + juce::String ((double) alloc::largest.load() / 1048576.0, 2) + " MB, " + juce::String (ms, 1) + " ms");
    }

    // (e2) a session saved in Hold whose MODEL is cut short (same rate, so no conversion looks at it): the audio
    //      thread rejects the whole blob and the mode moves to Track, never Hold on an empty or half-read path
    {
        const int n = (int) (sr * 6.0);
        auto ref = sig::pink (n, 7, 0.2f);
        auto bleed = sig::convolve (ref, sig::roomPath (sr, 3.0, 0.15, 40.0, -16.0f, 5));
        Rig a (sr, 512, 1, 1);
        a.run ({ bleed }, { ref });
        a.set (ids::adaptMode, (float) GoboParams::hold);
        a.run ({ Vec (8192, 0.0f) }, { Vec (8192, 0.0f) });   // the audio thread publishes the model
        juce::MemoryBlock st;
        a.p->getStateInformation (st);
        auto xml = juce::AudioProcessor::getXmlFromBinary (st.getData(), (int) st.getSize());
        juce::MemoryBlock model;
        size_t fullSize = 0;
        if (auto* m = xml->getChildByName ("MODEL"))
        {
            model.fromBase64Encoding (m->getAllSubText());
            fullSize = model.getSize();
            model.setSize (fullSize - juce::jmin<size_t> (fullSize, 16));
            m->deleteAllTextElements();
            m->addTextElement (model.toBase64Encoding());
        }
        juce::MemoryBlock cut;
        juce::AudioProcessor::copyXmlToBinary (*xml, cut);

        Rig b (sr, 512, 1, 1);
        b.p->setStateInformation (cut.getData(), (int) cut.getSize());
        const int restoredMode = juce::roundToInt (plainValue (*b.p, ids::adaptMode));
        b.run ({ Vec (512, 0.0f) }, { Vec (512, 0.0f) });   // the audio thread looks at the blob
        b.p->housekeepingTick();
        const int mode = juce::roundToInt (plainValue (*b.p, ids::adaptMode));
        report ("T28", "model cut short by 16 bytes (same rate, saved in Hold): rejected, mode -> Track",
                fullSize > 1000 && restoredMode == GoboParams::hold && mode == GoboParams::track && ! b.p->hasLearnedPath(),
                "blob " + juce::String ((int) fullSize) + " bytes, mode restored " + juce::String (restoredMode) + " -> "
                    + juce::String (mode) + ", learned path " + juce::String (b.p->hasLearnedPath() ? "yes" : "no"));
    }

    // (f) test material is the same on every platform (portable Gaussian noise; golden values from Linux)
    {
        const auto w = sig::white (4, 1, 1.0f);
        const float golden[] = { -0.245178521f, -1.29966152f, -1.37581658f, 4.03226852f };
        float worst = 0.0f;
        for (int i = 0; i < 4; ++i) worst = juce::jmax (worst, std::abs (w[(size_t) i] - golden[i]));
        report ("T28", "test noise is portable: sig::white (seed 1) matches its golden values", worst <= 1.0e-6f,
                "max deviation " + juce::String (worst, 8));
    }
}

//==============================================================================
// T29: regressions for the DSP audit (re-alignment, model conversion, Auto reference, per-callback work)

/** Drives a processor block by block from looping material and measures each callback's CPU time. */
struct BlockDriver
{
    Rig& rig;
    std::vector<Vec> mic, ref;
    juce::AudioBuffer<float> buf;
    juce::MidiBuffer midi;
    long pos = 0;
    float micSign = 1.0f;

    BlockDriver (Rig& r, std::vector<Vec> m, std::vector<Vec> k)
        : rig (r), mic (std::move (m)), ref (std::move (k)), buf (r.mainCh + r.scCh, r.block) {}

    /** Runs `seconds` of audio; returns the CPU time of the most expensive callback (ms). */
    double run (double seconds)
    {
        const int nb = juce::roundToInt (seconds * rig.sr / rig.block);
        const long len = (long) mic[0].size();
        double worst = 0.0;
        for (int b = 0; b < nb; ++b)
        {
            for (int i = 0; i < rig.block; ++i)
            {
                const size_t s = (size_t) ((pos + i) % len);
                for (int c = 0; c < rig.mainCh; ++c) buf.setSample (c, i, micSign * mic[(size_t) c][s]);
                for (int c = 0; c < rig.scCh; ++c)   buf.setSample (rig.mainCh + c, i, ref[(size_t) c][s]);
            }
            const double t0 = perf::cpuMs();
            rig.p->processBlock (buf, midi);
            worst = juce::jmax (worst, perf::cpuMs() - t0);
            pos += rig.block;
        }
        return worst;
    }
};

void t29DspAudit()
{
    // (a) Reference mode changed one block after a Lookahead change, while the re-alignment sweep runs (a
    //     preset writes LOOKAHEAD, then REF_MODE; REF_MODE is automatable). The mono-sum <-> dual mapping
    //     must not combine a filter that was shifted with one that was not: in Hold that loss is permanent.
    for (const bool toDual : { true, false })
    {
        const double sr = 48000.0;
        const int n = (int) (sr * 11.0);
        auto x = sig::pink (n, 401, 0.2f);   // L == R: both topologies can hold the path exactly
        auto bleed = sig::add (sig::convolve (x, sig::roomPath (sr, 4.1, 0.2, 40.0, -14.0f, 41)),
                               sig::convolve (x, sig::roomPath (sr, 5.3, 0.2, 40.0, -14.0f, 42)));
        bleed.resize ((size_t) n);
        Rig rig (sr, 256, 1, 2);
        rig.set (ids::residual, 0.0f);
        rig.set (ids::pathLength, 60.0f);
        rig.set (ids::refMode, toDual ? 1.0f : 2.0f);
        auto seg = [&] (int a, int b) { return Vec (bleed.begin() + a, bleed.begin() + b); };
        auto segX = [&] (int a, int b) { return Vec (x.begin() + a, x.begin() + b); };
        const int learnN = (int) (sr * 6.0), holdN = (int) (sr * 2.0);
        rig.run ({ seg (0, learnN) }, { segX (0, learnN), segX (0, learnN) });
        rig.set (ids::adaptMode, (float) GoboParams::hold);
        auto o0 = rig.run ({ seg (learnN, learnN + holdN) }, { segX (learnN, learnN + holdN), segX (learnN, learnN + holdN) });
        const double e0 = erle (o0[0], seg (learnN, learnN + holdN), {}, rig.latency(), sr, 0.5, 2.0);
        int block = 0;
        auto o1 = rig.run ({ seg (learnN + holdN, n) }, { segX (learnN + holdN, n), segX (learnN + holdN, n) }, nullptr,
                          [&] (int)
                          {
                              if (block == 0) rig.set (ids::lookahead, 1.0f);                     // 3 -> 1 ms
                              if (block == 1) rig.set (ids::refMode, toDual ? 2.0f : 1.0f);      // one block later
                              ++block;
                          });
        const double e1 = erle (o1[0], seg (learnN + holdN, n), {}, rig.latency(), sr, 1.0, 3.0);
        report ("T29", juce::String ("Hold: Reference ") + (toDual ? "Mono sum -> Dual" : "Dual -> Mono sum")
                    + " during a Lookahead re-alignment keeps the path", e0 > 30.0 && e1 >= e0 - 1.5,
                "ERLE before " + dB (e0) + ", after " + dB (e1));
    }

    // (b) Lookahead 10 -> 0 ms in Hold: the window shrinks only after the shift has moved the path's tail
    //     into it (80 ms model, 75 ms room)
    {
        const double sr = 48000.0;
        const int n = (int) (sr * 13.0);
        auto ref = sig::pink (n, 402, 0.2f);
        auto bleed = sig::convolve (ref, sig::roomPath (sr, 3.0, 0.35, 75.0, -14.0f, 43));
        bleed.resize ((size_t) n);
        Rig rig (sr, 512, 1, 1);
        rig.set (ids::residual, 0.0f);
        rig.set (ids::pathLength, 80.0f);
        rig.set (ids::lookahead, 3.0f);   // 10 ms
        auto seg = [] (const Vec& v, int a, int b) { return Vec (v.begin() + a, v.begin() + b); };
        const int learnN = (int) (sr * 8.0), holdN = (int) (sr * 2.0);
        rig.run ({ seg (bleed, 0, learnN) }, { seg (ref, 0, learnN) });
        rig.set (ids::adaptMode, (float) GoboParams::hold);
        auto o0 = rig.run ({ seg (bleed, learnN, learnN + holdN) }, { seg (ref, learnN, learnN + holdN) });
        const double e0 = erle (o0[0], seg (bleed, learnN, learnN + holdN), {}, rig.latency(), sr, 0.5, 2.0);
        rig.set (ids::lookahead, 0.0f);   // 0 ms
        auto o1 = rig.run ({ seg (bleed, learnN + holdN, n) }, { seg (ref, learnN + holdN, n) });
        const double e1 = erle (o1[0], seg (bleed, learnN + holdN, n), {}, rig.latency(), sr, 1.0, 3.0);
        report ("T29", "Hold: Lookahead 10 -> 0 ms keeps the path's tail", e0 > 30.0 && e1 >= e0 - 1.5,
                "ERLE before " + dB (e0) + ", after " + dB (e1));
    }

    // (c) A path learned at 44.1 kHz with the default 3 ms lookahead (132.3 samples, rounded to 132) reopened at
    //     48 kHz (144 samples), and back: the conversion resamples in true-delay time, so the path stays
    //     aligned to the sample. Fractional-delay taps and a 16 kHz band-limited reference make the path the
    //     same physical path at both rates.
    for (const auto& rates : { std::pair<double, double> { 44100.0, 48000.0 }, std::pair<double, double> { 48000.0, 44100.0 } })
    {
        auto pathAt = [] (double rate)
        {
            Vec h ((size_t) (0.04 * rate), 0.0f);
            sig::addTap (h, rate, 4.1, 0.25f); sig::addTap (h, rate, 9.37, -0.12f);
            sig::addTap (h, rate, 17.03, 0.06f); sig::addTap (h, rate, 23.3, 0.03f);
            return h;
        };
        auto refAt = [] (double rate, int n, unsigned seed)
        {
            using C = juce::dsp::IIR::Coefficients<float>;
            juce::dsp::IIR::Filter<float> a (C::makeLowPass (rate, 16000.0)), b (C::makeLowPass (rate, 16000.0));
            auto v = sig::pink (n, seed, 0.2f);
            for (auto& s : v) s = b.processSample (a.processSample (s));
            return v;
        };
        Rig rig (rates.first, 512, 1, 1);
        rig.set (ids::residual, 0.0f);
        rig.set (ids::pathLength, 40.0f);
        const auto ref1 = refAt (rates.first, (int) (rates.first * 8.0), 403);
        auto bl1 = sig::convolve (ref1, pathAt (rates.first));
        bl1.resize (ref1.size());
        rig.run ({ bl1 }, { ref1 });
        rig.set (ids::adaptMode, (float) GoboParams::hold);
        rig.run ({ Vec ((size_t) 4096, 0.0f) }, { Vec ((size_t) 4096, 0.0f) });
        rig.sr = rates.second;
        rig.prepare();
        rig.p->housekeepingTick();
        const auto ref2 = refAt (rates.second, (int) rates.second, 404);
        auto bl2 = sig::convolve (ref2, pathAt (rates.second));
        bl2.resize (ref2.size());
        auto out = rig.run ({ bl2 }, { ref2 });
        const double e = erle (out[0], bl2, {}, rig.latency(), rates.second, 0.1, 0.5);
        report ("T29", juce::String (rates.first / 1000.0, 1) + " -> " + juce::String (rates.second / 1000.0, 1)
                    + " kHz at 3 ms lookahead: converted path aligned (ERLE 0.1-0.5 s >= 40 dB)", e >= 40.0, dB (e));
    }

    // (d) Auto reference with an out-of-phase stereo reference: L = -R reads as coherence 1, yet the mono sum
    //     cancels. Auto must promote to Dual (and the promoted filters must learn the side path).
    for (const float mid : { 0.0f, 0.1f })
    {
        const double sr = 48000.0;
        const double secs = 20.0;
        const int n = (int) (sr * secs);
        auto m = sig::pink (n, 405, 0.2f), s = sig::pink (n, 406, 0.2f);
        Vec l ((size_t) n), r ((size_t) n);
        for (size_t i = 0; i < (size_t) n; ++i) { l[i] = mid * m[i] + s[i]; r[i] = mid * m[i] - s[i]; }
        auto bleed = sig::add (sig::convolve (l, sig::roomPath (sr, 4.1, 0.25, 60.0, -14.0f, 44)),
                               sig::convolve (r, sig::roomPath (sr, 5.3, 0.25, 60.0, -14.0f, 45)));
        bleed.resize ((size_t) n);
        Rig rig (sr, 512, 1, 2);
        rig.set (ids::residual, 0.0f);
        auto out = rig.run ({ bleed }, { l, r });
        const auto t = latestTelemetry (rig);
        const double e = erle (out[0], bleed, {}, rig.latency(), sr, secs - 3.0, secs);
        const double need = mid > 0.0f ? 15.0 : 25.0;
        report ("T29", mid > 0.0f ? juce::String ("auto: side 20 dB above mid promotes to dual, ERLE >= 15 dB")
                                  : juce::String ("auto: L = -R reference promotes to dual, ERLE >= 25 dB"),
                t.refModeInEffect == 1 && e >= need,
                "C_LR " + juce::String (t.refCoherence, 3) + ", dual " + juce::String (t.refModeInEffect) + ", ERLE " + dB (e));
    }

    // (e) Hold entry, the Learn lock, model adoption (session reload while playing), re-alignment and the guard
    //     rollback do whole-model work. It is spread over hops: no callback may run more canceller FFTs than a
    //     Track callback does (a deterministic work counter, every configuration), and the worst callback after
    //     each event may not cost much more CPU than the worst one just before it (default configuration).
    {
        struct Config { double sr; int mainCh; float pathMs; int refMode; const char* name; };
        const Config configs[] = { { 48000.0, 1, 80.0f, 1, "mono mic, 80 ms" },  { 96000.0, 1, 80.0f, 1, "mono mic, 80 ms" },
                                   { 48000.0, 2, 250.0f, 2, "stereo, dual, 250 ms" }, { 96000.0, 2, 250.0f, 2, "stereo, dual, 250 ms" } };
        const char* eventNames[] = { "Hold entry", "Learn lock", "model adoption", "re-alignment", "guard rollback" };
        constexpr int numEvents = 5;
        double worstCpuRatio = 0.0;
        juce::String cpuDetail;
        for (const auto& cfg : configs)
        {
            const int n = (int) (cfg.sr * 3.0);
            // mono sum: a mono source on a stereo track (L = R), so the path converges and the guard has a
            // snapshot to roll back to; dual: two independent channels
            auto l = sig::pink (n, 407, 0.2f), r = cfg.refMode == 1 ? l : sig::pink (n, 408, 0.2f);
            auto bl = sig::add (sig::convolve (l, sig::roomPath (cfg.sr, 4.1, 0.35, 60.0, -18.0f, 46)),
                                sig::convolve (r, sig::roomPath (cfg.sr, 5.3, 0.35, 60.0, -18.0f, 47)));
            bl.resize ((size_t) n);
            Rig rig (cfg.sr, 64, cfg.mainCh, 2);
            rig.set (ids::pathLength, cfg.pathMs);
            rig.set (ids::refMode, (float) cfg.refMode);
            rig.set (ids::learnTime, 2.0f);
            BlockDriver drv (rig, std::vector<Vec> ((size_t) cfg.mainCh, bl), { l, r });
            auto& eng = rig.p->getEngine();
            drv.run (3.0);   // converge (and let the guard snapshot become valid)

            // The CPU comparison (default configuration only): every event window is paired with a window of the
            // same length right before it, and the ratio of their worst callbacks is taken per repetition; the
            // median over repetitions is the figure, so a burst of load on a shared machine hits both sides.
            const bool timeIt = cfg.mainCh == 1;
            const int reps = timeIt ? (quick ? 5 : 9) : 1;
            int trackFfts = 0;
            const int guardBefore = latestTelemetry (rig).guardCount;
            std::array<int, numEvents> eventFfts {};
            std::vector<double> baseCpu;
            std::array<std::vector<double>, numEvents> eventCpu, eventRatio;
            constexpr double win = 0.5;
            for (int t = 0; t < reps; ++t)
            {
                // base: the plain window just before the event (Track, or Learn before the lock)
                auto paired = [&] (int i, const std::function<void()>& trigger)
                {
                    eng.takeMaxCallbackFfts();
                    const double base = drv.run (win);
                    trackFfts = juce::jmax (trackFfts, eng.takeMaxCallbackFfts());
                    trigger();
                    const double e = drv.run (win);
                    eventFfts[(size_t) i] = juce::jmax (eventFfts[(size_t) i], eng.takeMaxCallbackFfts());
                    baseCpu.push_back (base);
                    eventCpu[(size_t) i].push_back (e);
                    eventRatio[(size_t) i].push_back (e / juce::jmax (1.0e-6, base));
                };
                paired (0, [&] { rig.set (ids::adaptMode, (float) GoboParams::hold); });    // the projection pass runs here
                rig.set (ids::adaptMode, (float) GoboParams::track);
                drv.run (0.3);
                rig.p->startLearn();
                drv.run (1.3);
                paired (1, [] {});                     // Learn: locks at the 2 s cap (or the plateau), then projects
                rig.set (ids::adaptMode, (float) GoboParams::track);
                drv.run (0.3);
                paired (2, [&]                         // a session reload while playing
                {
                    juce::MemoryBlock st;
                    rig.p->getStateInformation (st);
                    rig.p->setStateInformation (st.getData(), (int) st.getSize());
                });
                paired (3, [&] { rig.set (ids::lookahead, 1.0f); });
                paired (3, [&] { rig.set (ids::lookahead, 2.0f); });
                drv.run (1.6);                         // the guard snapshot becomes valid again (restore, not clear)
                paired (4, [&] { drv.micSign = -1.0f; });   // the bleed flips polarity: rolled back
                drv.micSign = 1.0f;
                drv.run (1.5);
            }
            const int rollbacks = latestTelemetry (rig).guardCount - guardBefore;
            const int worstFfts = *std::max_element (eventFfts.begin(), eventFfts.end());
            juce::String detail = "Track " + juce::String (trackFfts) + " FFTs/callback;";
            for (int i = 0; i < numEvents; ++i)
                detail << " " << eventNames[i] << " " << eventFfts[(size_t) i];
            detail << " (" << rollbacks << " rollbacks)";
            report ("T29", juce::String ("model events, ") + cfg.name + " @ " + juce::String (cfg.sr / 1000.0, 0)
                        + " kHz / 64: no callback runs more FFTs than in Track", worstFfts <= trackFfts && rollbacks > 0, detail);

            if (! timeIt)
                continue;
            auto median = [] (std::vector<double> v) { std::sort (v.begin(), v.end()); return v[v.size() / 2]; };
            double worstRatio = 0.0;
            int worstEvent = 0;
            for (int i = 0; i < numEvents; ++i)
            {
                const double r = median (eventRatio[(size_t) i]);
                if (r > worstRatio) { worstRatio = r; worstEvent = i; }
                if (std::getenv ("GOBO_T29_VERBOSE") != nullptr)
                    std::printf ("      %s %.0f kHz: %s %.3f ms, %.2fx the window before\n", cfg.name, cfg.sr / 1000.0, eventNames[i],
                                 median (eventCpu[(size_t) i]), r);
            }
            worstCpuRatio = juce::jmax (worstCpuRatio, worstRatio);
            cpuDetail << (cpuDetail.isEmpty() ? "" : "; ") << juce::String (cfg.sr / 1000.0, 0) << "k " << eventNames[worstEvent] << " "
                      << juce::String (median (eventCpu[(size_t) worstEvent]), 3) << " ms (" << juce::String (worstRatio, 2) << "x), Track "
                      << juce::String (median (baseCpu), 3) << " ms";
        }
        report ("T29", "model events: worst callback <= 1.5x the one before (CPU, mono mic)", worstCpuRatio <= 1.5 * perf::gateScale(),
                cpuDetail + perf::gateNote());
    }
}

void t23AnalyzeMode()
{
    const double sr = 48000.0;
    auto path = sig::roomPath (sr, 4.1, 0.35, 50.0, -18.0f, 7);
    auto sc = makeScenario (sr, 6.0, path, -300.0, false, 231);
    Rig rig (sr, 512, 1, 1);
    rig.set (ids::reduction, 0.0f);
    rig.set (ids::residual, 0.0f);
    rig.set (ids::pathLength, 60.0f);
    auto out = rig.run ({ sc.mic }, { sc.ref });
    const int L = rig.latency();
    double maxErr = 0.0;
    for (int i = L + (int) sr; i < (int) out[0].size(); ++i) maxErr = juce::jmax (maxErr, (double) std::abs (out[0][(size_t) i] - sc.mic[(size_t) (i - L)]));
    const double errDb = 20.0 * std::log10 (maxErr + 1e-30);
    report ("T23", "analyze mode (Reduction 0 dB): output nulls with the delayed input", errDb <= -110.0, "peak error " + dB (errDb));
    const auto a = rig.p->analysePath (0);
    report ("T23", "analyze mode: path delay still measured (+-0.05 ms)", a.valid && std::abs (a.delayMs - 4.1) <= 0.05, juce::String (a.delayMs, 3) + " ms");
}

void t24CorrelatedDoubleTalk()
{
    const double sr = 48000.0;
    const double secs = quick ? 12.0 : 16.0;
    auto path = sig::roomPath (sr, 4.1, 0.35, 50.0, -18.0f, 7);
    auto sc = makeScenario (sr, secs, path, 0.0, true, 241);
    // rap: the vocal gated on the beat's 16th grid (rhythmically correlated with the reference)
    const double sixteenth = 60.0 / 92.0 / 4.0;
    for (size_t i = 0; i < sc.target.size(); ++i)
    {
        const double ph = std::fmod (i / sr, sixteenth) / sixteenth;
        sc.target[i] *= ph < 0.7f ? 1.0f : 0.0f;
    }
    sc.mic = sig::add (sc.bleed, sc.target);
    const double dev = targetDeviationWithResidual (sc, sr, 0.6f, secs - 8.0);
    report ("T24", "rap on the 16th grid, residual 60 %: vocal deviation <= 1.5 dB", dev <= 1.5, dB (dev));
}

void t25Identities()
{
    const double sr = 48000.0;
    auto path = sig::roomPath (sr, 4.1, 0.35, 50.0, -18.0f, 7);
    auto sc = makeScenario (sr, 4.0, path, 0.0, true, 251);
    auto runWith = [&] (std::function<void (Rig&)> setup)
    {
        Rig rig (sr, 512, 1, 2);
        rig.set (ids::pathLength, 60.0f);
        setup (rig);
        return std::make_pair (rig.run ({ sc.mic }, { sc.ref, sc.ref })[0], rig.latency());
    };
    auto outR  = runWith ([] (Rig&) {});
    auto remR  = runWith ([] (Rig& r) { r.set (ids::listen, 1.0f); });
    auto dryR  = runWith ([] (Rig& r) { r.set (ids::mix, 0.0f); });
    auto gainR = runWith ([] (Rig& r) { r.set (ids::outputGain, -6.0f); });
    const int L = outR.second;
    double e1 = 0.0, e2 = 0.0, g1 = 0.0, g2 = 0.0;
    for (int i = L; i < (int) sc.mic.size(); ++i)
    {
        const float m = sc.mic[(size_t) (i - L)];
        e1 = juce::jmax (e1, (double) std::abs (outR.first[(size_t) i] + remR.first[(size_t) i] - m));
        e2 = juce::jmax (e2, (double) std::abs (dryR.first[(size_t) i] - m));
        g1 += (double) outR.first[(size_t) i] * outR.first[(size_t) i];
        g2 += (double) gainR.first[(size_t) i] * gainR.first[(size_t) i];
    }
    report ("T25", "output + removed == delayed input", 20 * std::log10 (e1 + 1e-30) <= -110.0, "peak error " + dB (20 * std::log10 (e1 + 1e-30)));
    report ("T25", "mix 0 % == delayed input", 20 * std::log10 (e2 + 1e-30) <= -110.0, "peak error " + dB (20 * std::log10 (e2 + 1e-30)));
    const double gdb = ratioDb (g2, g1);
    report ("T25", "output gain -6 dB accurate to +-0.05 dB", std::abs (gdb + 6.0) <= 0.05, dB (gdb));
}

void t15cPresets()
{
    GoboAudioProcessor p;
    auto& pm = p.getPresets();
    {
        // a fresh instance has chosen no preset: the header says "Default", not an edited factory preset
        const bool fresh = pm.getCurrentIndex() == -1 && pm.getCurrentName() == "Default";
        juce::MemoryBlock st;
        p.getStateInformation (st);
        // heap: a processor is ~425 KB, and three on the stack overflow Windows' 1 MB main-thread stack
        auto q = std::make_unique<GoboAudioProcessor>();
        q->setStateInformation (st.getData(), (int) st.getSize());
        report ("T15", "fresh instance shows Default (no preset), and keeps it through a state round trip",
                fresh && q->getPresets().getCurrentIndex() == -1, pm.getCurrentName());
        auto r = std::make_unique<GoboAudioProcessor>();
        r->getPresets().next();
        report ("T15", "Next from Default loads the first preset", r->getPresets().getCurrentIndex() == 0, r->getPresets().getCurrentName());
    }
    int bad = 0;
    for (int i = 0; i < pm.getNumFactoryPresets(); ++i)
    {
        // A preset raises Lookahead but never shortens it (T28 a), so start from the shortest
        auto* la = p.getAPVTS().getParameter (ids::lookahead);
        la->setValueNotifyingHost (0.0f);
        pm.load (i);
        for (const auto& [id, value] : pm.getPreset (i).values)
            if (auto* prm = dynamic_cast<juce::RangedAudioParameter*> (p.getAPVTS().getParameter (id)))
                if (std::abs (prm->convertFrom0to1 (prm->getValue()) - prm->convertFrom0to1 (prm->convertTo0to1 (value))) > 1e-3f)
                {
                    ++bad;
                    std::printf ("    %s: %s = %.3f, expected %.3f\n", pm.getPreset (i).name.toRawUTF8(), id.toRawUTF8(), prm->convertFrom0to1 (prm->getValue()), value);
                }
    }
    report ("T15", "all factory presets apply their values", bad == 0, juce::String (pm.getNumFactoryPresets()) + " presets, " + juce::String (bad) + " mismatches");

    // undo restores the previous preset's values
    pm.load (0);
    p.getUndoManager().beginNewTransaction();
    const float before = p.getAPVTS().getParameter (ids::pathLength)->getValue();
    pm.load (1);
    p.getUndoManager().undo();
    const float after = p.getAPVTS().getParameter (ids::pathLength)->getValue();
    report ("T15", "undo reverts a preset load", std::abs (before - after) < 1e-4f, juce::String (before, 3) + " -> " + juce::String (after, 3));

    // A/B slots keep independent settings
    pm.load (0);
    p.selectAbSlot (1);
    pm.load (4);   // gentle rebalance
    const float bRed = p.getAPVTS().getParameter (ids::reduction)->getValue();
    p.selectAbSlot (0);
    const float aRed = p.getAPVTS().getParameter (ids::reduction)->getValue();
    p.selectAbSlot (1);
    const float bRed2 = p.getAPVTS().getParameter (ids::reduction)->getValue();
    report ("T15", "A/B slots hold independent settings", std::abs (aRed - bRed) > 0.01f && std::abs (bRed - bRed2) < 1e-4f,
            "A " + juce::String (aRed, 3) + ", B " + juce::String (bRed, 3));
}

using perf::gateNote;
double cpuGateScale() { return perf::gateScale(); }

void t17Performance()
{
    const double sr = 48000.0;
    const double secs = quick ? 10.0 : 60.0;
    const int n = (int) (sr * secs);
    auto b = sig::beat (sr, n, 91);
    auto mic = sig::convolve (b.first, sig::roomPath (sr, 3.0, 0.2, 40.0, -18.0f, 2));

    if (perf::hasThreadCpuClock())
    {
        // The gates below must not count time the thread spends waiting for a core (another build,
        // a shared runner): that is what made them fail at random with no code change
        const double t0 = perf::cpuMs();
        juce::Thread::sleep (200);
        const double waited = perf::cpuMs() - t0;
        report ("T17", "timing gates count CPU time, not time spent waiting", waited < 20.0,
                juce::String (waited, 1) + " ms for a 200 ms sleep");
    }

    // Three consecutive segments of one run; the cheapest is the cost (PerfGate.h). Sliced up front.
    // The gates sit 1.5x above a quiet machine's reading (6.4 % and 1.3 %): a gate within a few percent of
    // the reading fails at random on a busy machine, and a real regression still shows in the printed figure.
    constexpr int segments = 3;
    const int segN = n / segments;
    const double segSec = segN / sr;
    auto part = [segN] (const Vec& v, int k) { return Vec (v.begin() + k * segN, v.begin() + (k + 1) * segN); };
    std::vector<Vec> micPart, refL, refR;
    for (int k = 0; k < segments; ++k)
    {
        micPart.push_back (part (mic, k));
        refL.push_back (part (b.first, k));
        refR.push_back (part (b.second, k));
    }

    {
        Rig rig (sr, 512, 2, 2);
        rig.set (ids::pathLength, 250.0f);
        rig.set (ids::refMode, 2.0f);
        const double ms = perf::bestSegmentMs (segments, [&] (int k) { rig.run ({ micPart[(size_t) k], micPart[(size_t) k] }, { refL[(size_t) k], refR[(size_t) k] }); });
        const double pct = ms / (segSec * 1000.0) * 100.0;
        report ("T17", "worst case (stereo, dual, 250 ms): < 6.7 % of one core", pct < 6.7 * cpuGateScale(), juce::String (pct, 2) + " %" + gateNote());
    }
    {
        Rig rig (sr, 512, 1, 2);
        const double ms = perf::bestSegmentMs (segments, [&] (int k) { rig.run ({ micPart[(size_t) k] }, { refL[(size_t) k], refR[(size_t) k] }); });
        const double pct = ms / (segSec * 1000.0) * 100.0;
        report ("T17", "default (mono mic, dual reference, 80 ms): < 1.5 % of one core", pct < 1.5 * cpuGateScale(), juce::String (pct, 2) + " %" + gateNote());
    }
}

void t18Baselines()
{
    const double sr = 48000.0;
    auto path = sig::roomPath (sr, 4.1, 0.35, 50.0, -18.0f, 7);
    auto sc = makeScenario (sr, 10.0, path, 0.0, true, 101);

    Rig rig (sr, 512, 1, 2);
    rig.set (ids::residual, 0.0f);
    rig.set (ids::pathLength, 60.0f);
    rig.set (ids::refMode, 1.0f);
    auto out = rig.run ({ sc.mic }, { sc.ref, sc.ref });
    const double gobo = sdr (out[0], sc.target, rig.latency(), sr, 5.0, 10.0);

    // Best static delay + gain + polarity subtraction (oracle brute force on the same window)
    const int a = (int) (5.0 * sr), b = (int) (10.0 * sr);
    double best = -100.0;
    for (int d = 0; d < (int) (0.02 * sr); ++d)
    {
        double xr = 0, rr = 0;
        for (int i = a; i < b; ++i) { const double r = sc.ref[(size_t) (i - d)]; xr += sc.bleed[(size_t) i] * r; rr += r * r; }
        const double g = xr / rr;   // least-squares optimal gain (and polarity)
        double es = 0, en = 0;
        for (int i = a; i < b; i += 1)
        {
            const double resid = sc.bleed[(size_t) i] - g * sc.ref[(size_t) (i - d)];
            es += (double) sc.target[(size_t) i] * sc.target[(size_t) i];
            en += resid * resid;
        }
        best = juce::jmax (best, ratioDb (es, en));
    }
    const double input = sdr (delayed (sc.mic, rig.latency()), sc.target, rig.latency(), sr, 5.0, 10.0);
    report ("T18", "beats best static delay/gain/polarity subtraction by >= 10 dB", gobo >= best + 10.0,
            "input " + dB (input) + ", static oracle " + dB (best) + ", GOBO " + dB (gobo));
}
void profRun()
{
    const double sr = 48000.0;
    const int n = (int) (sr * 3.0);
    auto b = sig::beat (sr, n, 91);
    auto mic = sig::convolve (b.first, sig::roomPath (sr, 3.0, 0.2, 40.0, -18.0f, 2));
    Rig rig (sr, 512, 1, 2);
    rig.run ({ mic }, { b.first, b.second });
}

void expDoubleTalk()
{
    const double sr = 48000.0;
    auto path = sig::roomPath (sr, 4.1, 0.35, 50.0, -18.0f, 7);
    for (double tdb : { -300.0, 0.0, 10.0 })
    {
        auto sc = makeScenario (sr, 12.0, path, tdb, true, 3);
        for (float speed : { 0.0f, 0.25f, 0.5f, 0.75f })
        {
            Rig rig (sr, 512, 1, 2);
            rig.set (ids::residual, 0.0f);
            rig.set (ids::pathLength, 60.0f);
            rig.set (ids::refMode, 1.0f);
            rig.set (ids::speed, speed);
            auto out = rig.run ({ sc.mic }, { sc.ref, sc.ref });
            const double e2 = erle (out[0], sc.bleed, sc.target, rig.latency(), sr, 1.5, 2.5);
            const double e = erle (out[0], sc.bleed, sc.target, rig.latency(), sr, 7.0, 12.0);
            std::printf ("  target %+6.0f dB speed %.2f : ERLE@2s %6.2f  ERLE(7-12s) %6.2f dB\n", tdb, speed, e2, e);
        }
    }
}

void tGui()
{
    const double sr = 48000.0;
    const juce::File outDir (juce::SystemStats::getEnvironmentVariable ("GOBO_SNAPSHOT_DIR",
                             juce::File::getSpecialLocation (juce::File::tempDirectory).getFullPathName()));
    outDir.createDirectory();

    auto save = [&] (juce::Component& c, const juce::String& name)
    {
        auto img = c.createComponentSnapshot (c.getLocalBounds(), true, 1.0f);
        juce::PNGImageFormat png;
        auto f = outDir.getChildFile (name);
        f.deleteFile();
        if (auto os = f.createOutputStream())
            png.writeImageToStream (img, *os);
        return f;
    };

    // 1. no reference connected
    {
        Rig rig (sr, 512, 1, 0);
        std::unique_ptr<juce::AudioProcessorEditor> ed (rig.p->createEditor());
        auto* ge = dynamic_cast<GoboAudioProcessorEditor*> (ed.get());
        const int n = (int) (sr * 0.5);
        rig.run ({ sig::pink (n, 3, 0.1f) }, { Vec ((size_t) n, 0.0f) });
        if (ge != nullptr) ge->refreshFromProcessor();
        auto f = save (*ed, "gobo_no_reference.png");
        report ("T26", "editor renders the no-reference state", f.existsAsFile(), f.getFullPathName());
    }

    // 2. beat over monitors + vocal, learning then tracking: realistic live telemetry
    Rig rig (sr, 512, 1, 2);
    auto path = sig::roomPath (sr, 4.1, 0.35, 120.0, -18.0f, 7);
    auto sc = makeScenario (sr, 14.0, path, -6.0, true, 5);
    // vocal only in the second half (bleed-only intro for learning)
    for (size_t i = 0; i < sc.target.size() / 2; ++i) sc.target[i] = 0.0f;
    sc.mic = sig::add (sc.bleed, sc.target);
    rig.set (ids::pathLength, 120.0f);

    std::unique_ptr<juce::AudioProcessorEditor> ed (rig.p->createEditor());
    auto* ge = dynamic_cast<GoboAudioProcessorEditor*> (ed.get());
    rig.p->startLearn();

    const int chunk = (int) (sr / 30.0);
    const int total = (int) sc.mic.size();
    for (int pos = 0; pos + chunk <= total; pos += chunk)
    {
        rig.run ({ Vec (sc.mic.begin() + pos, sc.mic.begin() + pos + chunk) },
                 { Vec (sc.ref.begin() + pos, sc.ref.begin() + pos + chunk), Vec (sc.ref.begin() + pos, sc.ref.begin() + pos + chunk) });
        if (ge != nullptr) ge->refreshFromProcessor();
        juce::MessageManager::getInstance()->runDispatchLoopUntil (1);
    }

    for (float scale : { 1.0f, 0.75f, 2.0f })
    {
        ed->setSize (juce::roundToInt (1000 * scale), juce::roundToInt (620 * scale));
        auto f = save (*ed, "gobo_editor_" + juce::String (juce::roundToInt (scale * 100)) + ".png");
        report ("T26", "editor renders at " + juce::String (juce::roundToInt (scale * 100)) + " %", f.existsAsFile(), f.getFullPathName());
    }

    // paint time at 1x (software renderer, on this thread): the cheapest of three batches of 10 frames,
    // gated 1.5x above a quiet machine's reading (about 6.5 ms)
    ed->setSize (1000, 620);
    const int frames = 10;
    const double avg = perf::bestSegmentMs (3, [&] (int)
    {
        for (int i = 0; i < frames; ++i)
        {
            if (ge != nullptr) ge->refreshFromProcessor();
            auto img = ed->createComponentSnapshot (ed->getLocalBounds(), true, 1.0f);
            juce::ignoreUnused (img);
        }
    }) / frames;
    report ("T26", "full editor repaint < 8 ms at 1x (software renderer)", avg < 8.0 * cpuGateScale(), juce::String (avg, 2) + " ms per frame" + gateNote());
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
        if (a == "--quick") quick = true;
        else filter = a;
    }

    struct T { const char* name; void (*fn)(); };
    const T tests[] = {
        { "FFT real transform", tFft },          { "T0 transparency", t0Transparency },   { "T11 latency", t11Latency },
        { "T1 convergence", t1Convergence },     { "T2 long room", t2LongRoom },
        { "T3 target", t3TargetTransparency },   { "T4 double talk", t4DoubleTalk },
        { "T5 close mic", t5CloseMic },          { "T6 track hold", t6TrackHold },
        { "T7 partial", t7PartialReduction },    { "T8 late reference", t8LateReference },
        { "T9 path readout", t9PathReadout },    { "T10 invariance", t10Invariance },
        { "T10b oversize blocks", t10bOversizeBlocks },
        { "T12 adversarial", t12Adversarial },   { "T13 robustness", t13Robustness },
        { "T14 realtime safety", t14RealtimeSafety }, { "T15 state recall", t15StateRecall }, { "T15b param recall", t15bParamRecall }, { "T15c presets", t15cPresets },
        { "T19 nonlinear", t19Nonlinear },       { "T20 moving path", t20MovingPath },
        { "T21 auto reference", t21AutoRef },    { "T22 offset finder", t22OffsetFinder }, { "T27 review regressions", t27Regressions },
        { "T28 audit regressions", t28AuditRegressions }, { "T29 DSP audit regressions", t29DspAudit },
        { "T22b auto offset", t22bAutoOffset }, { "T23 analyze", t23AnalyzeMode },        { "T24 correlated double talk", t24CorrelatedDoubleTalk },
        { "T25 identities", t25Identities },
        { "T17 performance", t17Performance },   { "T18 baselines", t18Baselines },
        { "T26 gui", tGui },
        { "EXP double talk", expDoubleTalk },
        { "PROF run", profRun },
    };

    const auto start = juce::Time::getMillisecondCounterHiRes();
    for (auto& t : tests)
    {
        if (! matches (t.name, filter)) continue;
        const juce::String nm (t.name);
        if ((nm.startsWith ("EXP") || nm.startsWith ("PROF")) && filter.isEmpty()) continue;   // opt-in
        std::printf ("\n%s\n", t.name);
        t.fn();
    }

    std::printf ("\n%d passed, %d failed  (%.1f s)\n", passes, failures, (juce::Time::getMillisecondCounterHiRes() - start) / 1000.0);
    return failures == 0 ? 0 : 1;
}
