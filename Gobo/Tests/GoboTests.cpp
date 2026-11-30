/*
    GOBO engine + processor test suite.

    Every test drives the real AudioProcessor (as a host would) with
    deterministic synthetic signals and known acoustic paths, and checks a
    measurable outcome against a pass threshold.

    Usage: GoboTests [filter-substring] [--quick]
*/

#include <juce_audio_processors/juce_audio_processors.h>
#include "PluginProcessor.h"
#include "PluginEditor.h"
#include "dsp/PathAnalysis.h"
#include "dsp/RealFFT.h"
#include "TestSignals.h"
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <functional>
#include <new>

//==============================================================================
// Allocation counter (T14): counts heap allocations made while the flag is set
// on the calling thread.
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
            default: mic[(size_t) i] = (float) ((i * 7919) % 1000) / 1000.0f - 0.5f; ref[(size_t) i] = mic[(size_t) i]; break;
        }
    }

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

juce::String gateNote() { return cpuGateScale() > 1.0 ? " (gate x" + juce::String (cpuGateScale(), 1) + " on a shared runner)" : juce::String(); }

void t17Performance()
{
    const double sr = 48000.0;
    const double secs = quick ? 10.0 : 60.0;
    const int n = (int) (sr * secs);
    auto b = sig::beat (sr, n, 91);
    auto mic = sig::convolve (b.first, sig::roomPath (sr, 3.0, 0.2, 40.0, -18.0f, 2));

    {
        Rig rig (sr, 512, 2, 2);
        rig.set (ids::pathLength, 250.0f);
        rig.set (ids::refMode, 2.0f);
        const double t0 = juce::Time::getMillisecondCounterHiRes();
        rig.run ({ mic, mic }, { b.first, b.second });
        const double ms = juce::Time::getMillisecondCounterHiRes() - t0;
        const double pct = ms / (secs * 1000.0) * 100.0;
        report ("T17", "worst case (stereo, dual, 250 ms): < 6.7 % of one core", pct < 6.7 * cpuGateScale(), juce::String (pct, 2) + " %" + gateNote());
    }
    {
        Rig rig (sr, 512, 1, 2);
        const double t0 = juce::Time::getMillisecondCounterHiRes();
        rig.run ({ mic }, { b.first, b.second });
        const double ms = juce::Time::getMillisecondCounterHiRes() - t0;
        const double pct = ms / (secs * 1000.0) * 100.0;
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

    // paint time at 1x (software renderer)
    ed->setSize (1000, 620);
    const auto t0 = juce::Time::getMillisecondCounterHiRes();
    const int frames = 30;
    for (int i = 0; i < frames; ++i)
    {
        if (ge != nullptr) ge->refreshFromProcessor();
        auto img = ed->createComponentSnapshot (ed->getLocalBounds(), true, 1.0f);
        juce::ignoreUnused (img);
    }
    const double avg = (juce::Time::getMillisecondCounterHiRes() - t0) / frames;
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
