// FirEngine: exact latency, identity, linear-phase magnitude / phase accuracy (full-length window at every kernel
// length), natural-phase complex accuracy up to Nyquist, 2x2 matrix paths and topology detection, click-free
// commits, design spread over partition boundaries (bounded per call, not starved by a commit stream, staged
// targets), host-chunking invariance, NaN safety, no allocation after prepare, quiet input (subnormals), CPU and
// design time. Every check prints the measured value.
#include "TestKit.h"
#include "../../Source/dsp/FirEngine.h"
#include "../../Source/dsp/Fft.h"

#include <algorithm>
#include <atomic>
#include <complex>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <new>

using namespace vernier::dsp;
using cd = std::complex<double>;
using Vec = std::vector<float>;

//======================================================================================================================
// allocation counter (real-time safety: nothing may allocate after prepare)
static std::atomic<long long> gAllocs { 0 };
static std::atomic<bool> gCounting { false };

// malloc / free are called through opaque pointers so the compiler does not pair the inlined free() with this
// operator new (a -Wmismatched-new-delete false positive)
static void* (*volatile gMalloc) (std::size_t) = std::malloc;
static void (*volatile gFree) (void*) = std::free;

void* operator new (std::size_t n)
{
    if (gCounting.load (std::memory_order_relaxed)) gAllocs.fetch_add (1, std::memory_order_relaxed);
    if (void* p = gMalloc (n != 0 ? n : 1)) return p;
    throw std::bad_alloc();
}
void operator delete (void* p) noexcept { gFree (p); }
void operator delete (void* p, std::size_t) noexcept { gFree (p); }

//======================================================================================================================
// analog prototypes (RBJ cookbook analog forms, s normalised to w0)
static cd bell (double f, double f0, double gDb, double q)
{
    const cd s (0.0, f / f0);
    const double a = std::pow (10.0, gDb / 40.0);
    return (s * s + s * (a / q) + 1.0) / (s * s + s / (a * q) + 1.0);
}
static cd lowShelf (double f, double f0, double gDb, double q)
{
    const cd s (0.0, f / f0);
    const double a = std::pow (10.0, gDb / 40.0), sa = std::sqrt (a);
    return a * (s * s + (sa / q) * s + a) / (a * s * s + (sa / q) * s + 1.0);
}
static cd highShelf (double f, double f0, double gDb, double q)
{
    const cd s (0.0, f / f0);
    const double a = std::pow (10.0, gDb / 40.0), sa = std::sqrt (a);
    return a * (a * s * s + (sa / q) * s + 1.0) / (s * s + (sa / q) * s + a);
}
static cd onePoleLowPass (double f, double fc) { return 1.0 / cd (1.0, f / fc); }
static cd onePoleHighPass (double f, double fc) { const cd s (0.0, f / fc); return s / (1.0 + s); }

//======================================================================================================================
// helpers
static void runBlocks (FirEngine& e, float* l, float* r, int numCh, int n, int block)
{
    for (int i = 0; i < n; i += block)
    {
        const int len = std::min (block, n - i);
        float* ch[2] = { l + i, r != nullptr ? r + i : nullptr };
        e.process (ch, numCh, len);
    }
}

/** Runs silence until all committed work is in effect, then clears the history. */
static void settle (FirEngine& e)
{
    e.reset();
    Vec z0 (512, 0.0f), z1 (512, 0.0f);
    for (int guard = 0; e.isTransitioning() && guard < 100000; ++guard)
    {
        std::fill (z0.begin(), z0.end(), 0.0f);
        std::fill (z1.begin(), z1.end(), 0.0f);
        float* ch[2] = { z0.data(), z1.data() };
        e.process (ch, 2, 512);
    }
    e.reset();
}

/** Engine output on channel `co` for a unit impulse on channel `ci` (committed work settled, history cleared). */
static std::vector<double> impulseResponse (FirEngine& e, int numCh, int ci, int co, int len)
{
    settle (e);
    Vec a ((size_t) len, 0.0f), b ((size_t) len, 0.0f);
    (ci == 0 ? a : b)[0] = 1.0f;
    runBlocks (e, a.data(), b.data(), numCh, len, 512);
    const Vec& out = co == 0 ? a : b;
    return std::vector<double> (out.begin(), out.end());
}

/** Zero-padded DTFT bins 0..M/2 (M = 2^order) by the reference RealFft (independent of the engine's FFT). */
static std::vector<cd> dtft (const std::vector<double>& h, int order)
{
    const int m = 1 << order;
    std::vector<double> x ((size_t) m, 0.0), s ((size_t) m + 2, 0.0);
    for (size_t i = 0; i < h.size() && i < (size_t) m; ++i) x[i] = h[i];
    RealFft<double> fft;
    fft.prepare (order);
    fft.forward (x.data(), s.data());
    std::vector<cd> out ((size_t) m / 2 + 1);
    for (int k = 0; k <= m / 2; ++k) out[(size_t) k] = cd (s[(size_t) (2 * k)], s[(size_t) (2 * k + 1)]);
    return out;
}

static int orderFor (int n) { int o = 0; while ((1 << o) < n) ++o; return o; }

template <typename F>
static void fillTarget (FirEngine& e, std::vector<cd>& v, F f, double fs, bool zeroPhase)
{
    const int n = e.kernelLength();
    for (int k = 0; k < e.numBins(); ++k)
    {
        const cd t = f (k * fs / n);
        v[(size_t) k] = zeroPhase ? cd (std::abs (t), 0.0) : t;
    }
}

static Vec noiseVec (size_t n, unsigned seed, float amp = 0.3f)
{
    std::mt19937 rng (seed);
    testkit::Normal<float> nd (0.0f, 1.0f);
    Vec v (n);
    for (auto& x : v) x = amp * nd (rng);
    return v;
}

/** Largest |a - b| (>= 0; exact-equality checks below test it with "<= 0.0"). */
static double maxAbsDiff (const Vec& a, const Vec& b, size_t from = 0)
{
    double m = 0.0;
    for (size_t i = from; i < a.size() && i < b.size(); ++i) m = std::max (m, (double) std::abs (a[i] - b[i]));
    return m;
}

static const char* modeName (FirMode m) { return m == FirMode::linear ? "linear" : "natural"; }

/** Stereo target of a given topology class: 0 identical, 1 diagonal, 2 mid/side (symmetric), 3 full (asymmetric).
    `variant` moves the bell so successive commits differ. */
static void fillTopology (FirEngine& e, int topo, double fs, int variant)
{
    auto& t = e.editTarget();
    const bool zp = e.mode() == FirMode::linear;
    const double f1 = 1000.0 * (1.0 + 0.01 * variant);
    fillTarget (e, t.ll, [&] (double f) { return bell (f, f1, 6, 1); }, fs, zp);
    fillTarget (e, t.rr, [&] (double f) { return topo == 1 || topo == 3 ? bell (f, 3000, -6, 2) : bell (f, f1, 6, 1); }, fs, zp);
    for (int k = 0; k < e.numBins(); ++k)
    {
        t.lr[(size_t) k] = topo >= 2 ? 0.2 : 0.0;
        t.rl[(size_t) k] = topo == 3 ? -0.1 : (topo == 2 ? 0.2 : 0.0);
    }
    t.diagonal = topo <= 1;
    t.identicalLR = topo == 0 || topo == 2;
}

//======================================================================================================================
static void testFft()
{
    std::printf ("\nSplitRealFft (engine FFT) against the reference RealFft\n");
    std::mt19937 rng (11);
    double worstFwd = 0.0, worstRt = 0.0;
    bool stagedSame = true;
    for (int order = 3; order <= 16; ++order)
    {
        const int n = 1 << order;
        std::vector<double> x ((size_t) n), s ((size_t) n + 2), re ((size_t) n / 2 + 1), im ((size_t) n / 2 + 1), back ((size_t) n), back2 ((size_t) n);
        for (auto& v : x) v = testkit::UniformReal<double> (-1.0, 1.0) (rng);
        RealFft<double> ref; ref.prepare (order); ref.forward (x.data(), s.data());
        firdetail::SplitRealFft<double> f; f.prepare (order); f.forward (x.data(), re.data(), im.data());
        double e = 0.0, r = 0.0;
        for (int k = 0; k <= n / 2; ++k) e = std::max (e, std::abs (cd (s[(size_t) (2 * k)] - re[(size_t) k], s[(size_t) (2 * k + 1)] - im[(size_t) k])));
        f.inverse (re.data(), im.data(), back.data());
        for (int i = 0; i < n; ++i) r = std::max (r, std::abs (back[(size_t) i] - x[(size_t) i]));
        worstFwd = std::max (worstFwd, e / std::sqrt ((double) n));
        worstRt = std::max (worstRt, r);
        for (int st = 0; st < f.inverseStages(); ++st) f.inverseStage (st, re.data(), im.data(), back2.data());
        stagedSame = stagedSame && std::memcmp (back.data(), back2.data(), sizeof (double) * (size_t) n) == 0;
    }
    testkit::check (worstFwd < 1e-13 && worstRt < 1e-13, "double: forward == RealFft, inverse(forward(x)) == x",
                    "N 8..65536 (tiled bit reversal from N 4096): fwd err %.1e (per sqrt N), round trip %.1e", worstFwd, worstRt);
    testkit::check (stagedSame, "inverse run pass by pass (inverseStage) == inverse()", "bit-exact for N 8..65536: %d", (int) stagedSame);
    for (int order : { 9, 10, 16 })
    {
        const int n = 1 << order;
        std::vector<float> x ((size_t) n), re ((size_t) n / 2 + 1), im ((size_t) n / 2 + 1), back ((size_t) n);
        for (auto& v : x) v = (float) testkit::UniformReal<double> (-1.0, 1.0) (rng);
        firdetail::SplitRealFft<float> f; f.prepare (order);
        f.forward (x.data(), re.data(), im.data());
        f.inverse (re.data(), im.data(), back.data());
        double r = 0.0;
        for (int i = 0; i < n; ++i) r = std::max (r, (double) std::abs (back[(size_t) i] - x[(size_t) i]));
        testkit::check (r < 2e-6, "float round trip", "N %d: %.1e", n, r);
    }
}

//======================================================================================================================
static void testConfiguration()
{
    std::printf ("\nConfiguration: latency, bins, partitions, head\n");
    for (FirMode mode : { FirMode::linear, FirMode::natural })
    {
        bool ok = true;
        char buf[400] = {};
        int at = 0;
        for (int n = 1024; n <= 65536; n *= 2)
        {
            FirEngine e; e.prepare (48000.0, 512, n, mode, 2);
            const auto& t = e.editTarget();
            const int b = e.partitionSize();
            ok = ok && (mode == FirMode::natural || e.latencySamples() == n / 2) && e.numBins() == n / 2 + 1
                    && b == (n <= 16384 ? 256 : 512) && e.headLength() == b && e.numPartitions() == n / b - 1
                    && (int) t.ll.size() == e.numBins() && (int) t.lr.size() == e.numBins() && (int) t.rl.size() == e.numBins()
                    && (int) t.rr.size() == e.numBins() && e.numActiveKernels() == 1 && ! e.isTransitioning();
            at += std::snprintf (buf + at, sizeof (buf) - (size_t) at, "%d:L%d/B%d/P%d ", n, e.latencySamples(), b, e.numPartitions());
        }
        testkit::check (ok, mode == FirMode::linear ? "linear: latency N/2, partition 256 (N<=16384) / 512, head B, N/B-1 parts"
                                                    : "natural: partition 256 (N<=16384) / 512, head B, N/B-1 parts", "%s", buf);
    }

    bool ok = true;
    char buf[400] = {};
    int at = 0;
    for (double fs : { 44100.0, 48000.0, 88200.0, 96000.0, 176400.0, 192000.0, 384000.0 })
    {
        FirEngine e; e.prepare (fs, 512, 8192, FirMode::natural, 2);
        const int expect = std::max (64, std::min (256, (int) std::lround (64.0 * fs / 48000.0)));
        ok = ok && e.latencySamples() == expect && e.latencySamples() >= 64 && e.latencySamples() <= 256;
        at += std::snprintf (buf + at, sizeof (buf) - (size_t) at, "%.1fk:%d ", fs / 1000.0, e.latencySamples());
    }
    testkit::check (ok, "natural: pre-delay 64..256, scaled with fs", "%s", buf);

    FirEngine a, b, c;
    a.prepare (48000.0, 512, 3000, FirMode::linear, 1);
    b.prepare (48000.0, 512, 100, FirMode::linear, 1);
    c.prepare (48000.0, 512, 1 << 20, FirMode::linear, 1);
    testkit::check (a.kernelLength() == 4096 && b.kernelLength() == 1024 && c.kernelLength() == 65536,
                    "kernel length -> power of two in 1024..65536", "3000->%d, 100->%d, 2^20->%d", a.kernelLength(), b.kernelLength(), c.kernelLength());
}

//======================================================================================================================
static void testIdentity()
{
    std::printf ("\nIdentity target: impulse at exactly latencySamples(), output == delayed input\n");
    struct Cfg { FirMode mode; int n; double fs; };
    const Cfg cfgs[] = { { FirMode::linear, 1024, 48000 }, { FirMode::linear, 4096, 48000 }, { FirMode::linear, 16384, 48000 },
                         { FirMode::linear, 65536, 96000 }, { FirMode::natural, 8192, 44100 }, { FirMode::natural, 8192, 48000 },
                         { FirMode::natural, 16384, 96000 }, { FirMode::natural, 65536, 192000 },
                         { FirMode::natural, 8192, 384000 } };   // pre-delay == partition: the impulse is in the tail
    for (const auto& c : cfgs)
    {
        FirEngine e; e.prepare (c.fs, 1024, c.n, c.mode, 2);
        const int lat = e.latencySamples();
        const auto h = impulseResponse (e, 2, 0, 0, c.n + 2048);
        int arg = 0; double other = 0.0;
        for (int i = 0; i < (int) h.size(); ++i) if (std::abs (h[(size_t) i]) > std::abs (h[(size_t) arg])) arg = i;
        for (int i = 0; i < (int) h.size(); ++i) if (i != lat) other = std::max (other, std::abs (h[(size_t) i]));
        const auto hr = impulseResponse (e, 2, 0, 1, c.n);   // no leakage into the other channel
        double cross = 0.0; for (double v : hr) cross = std::max (cross, std::abs (v));
        testkit::check (arg == lat && std::abs (h[(size_t) lat] - 1.0) < 1e-6 && other < 1e-6 && cross <= 0.0,
                        c.mode == FirMode::linear ? "linear impulse position / purity" : "natural impulse position / purity",
                        "N %5d fs %6.0f: peak at %d (latency %d), |h-1| %.1e, other taps %.1e, cross %.1e",
                        c.n, c.fs, arg, lat, std::abs (h[(size_t) lat] - 1.0), other, cross);

        // stereo noise in odd host blocks: y[n] == x[n - latency]
        const size_t len = (size_t) (2 * c.n + 20000);
        Vec l = noiseVec (len, 3), r = noiseVec (len, 4);
        const Vec l0 = l, r0 = r;
        e.reset();
        runBlocks (e, l.data(), r.data(), 2, (int) len, 333);
        double err = 0.0;
        for (size_t i = (size_t) lat; i < len; ++i)
            err = std::max ({ err, (double) std::abs (l[i] - l0[i - (size_t) lat]), (double) std::abs (r[i] - r0[i - (size_t) lat]) });
        double head = 0.0;
        for (size_t i = 0; i < (size_t) lat; ++i) head = std::max ({ head, (double) std::abs (l[i]), (double) std::abs (r[i]) });
        testkit::check (err < 3e-6 * testkit::peak (l0) && head < 1e-6, "noise: out == in delayed (bit-close)",
                        "max |y - x(n-%d)| %.1e (input peak %.2f), output before latency %.1e", lat, err, testkit::peak (l0), head);
    }
}

//======================================================================================================================
struct MagResult { double worstDb = 0.0, worstHz = 0.0, symmetry = 0.0, gdDev = 0.0; int first = -1, last = -1; };

template <typename F>
static MagResult measureLinear (int n, double fs, F target)
{
    FirEngine e; e.prepare (fs, 512, n, FirMode::linear, 1);
    fillTarget (e, e.editTarget().ll, target, fs, true);
    e.commitTarget();
    const auto h = impulseResponse (e, 1, 0, 0, n + 1024);
    const int L = e.latencySamples();
    const int order = orderFor (4 * n);
    const auto H = dtft (h, order);
    std::vector<double> nh (h.size());
    for (size_t i = 0; i < h.size(); ++i) nh[i] = (double) i * h[i];
    const auto NH = dtft (nh, order);
    const int m = 1 << order;
    MagResult res;
    double peak = 0.0;
    for (const auto& v : H) peak = std::max (peak, std::abs (v));
    for (int k = 1; k <= m / 2; ++k)
    {
        const double f = k * fs / m;
        if (f < 3.0 * fs / n || f > 0.4999 * fs) continue;
        const double err = std::abs (testkit::db (std::abs (H[(size_t) k])) - testkit::db (std::abs (target (f))));
        if (err > res.worstDb) { res.worstDb = err; res.worstHz = f; }
        if (std::abs (H[(size_t) k]) > 1e-3 * peak)   // group delay (Re (FFT(n h) / FFT(h))) where not near a zero
            res.gdDev = std::max (res.gdDev, std::abs ((NH[(size_t) k] / H[(size_t) k]).real() - L));
    }
    double hp = 0.0;
    for (double v : h) hp = std::max (hp, std::abs (v));
    for (int i = 1; i < L && L + i < (int) h.size(); ++i)
        res.symmetry = std::max (res.symmetry, std::abs (h[(size_t) (L + i)] - h[(size_t) (L - i)]) / hp);
    for (int i = 0; i < (int) h.size(); ++i)
        if (h[(size_t) i] != 0.0) { if (res.first < 0) res.first = i; res.last = i; }
    return res;
}

static void testLinearPhase()
{
    std::printf ("\nLinear phase: zero-phase targets -> magnitude within 0.2 dB above 3 fs/N, group delay == latency\n");
    struct T { const char* name; int n; double fs; cd (*f) (double); };
    const T cases[] = {
        { "bell 1 kHz +12 dB Q 1", 16384, 48000.0, [] (double f) { return bell (f, 1000, 12, 1); } },
        { "bell 3 kHz +6 dB Q 0.7", 1024, 48000.0, [] (double f) { return bell (f, 3000, 6, 0.7); } },
        { "LS 200 +6, bell 2k -9 Q2, HS 8k +4", 4096, 48000.0,
          [] (double f) { return lowShelf (f, 200, 6, 0.7) * bell (f, 2000, -9, 2) * highShelf (f, 8000, 4, 0.7); } },
        { "bell 100 Hz +9 dB Q 1", 16384, 48000.0, [] (double f) { return bell (f, 100, 9, 1); } },
        { "low shelf 30 Hz +6 dB", 16384, 48000.0, [] (double f) { return lowShelf (f, 30, 6, 0.7); } },
        { "bell 40 Hz +9 dB Q 1", 65536, 96000.0, [] (double f) { return bell (f, 40, 9, 1); } },
        { "bell 10 kHz -24 dB Q 8", 16384, 48000.0, [] (double f) { return bell (f, 10000, -24, 8); } },
        // the resolution limit is the same at every N: a +12 dB Q 1 bell 12 bins wide (f0 = 12 fs / N)
        { "bell 12 bins wide (562.5 Hz Q 1 +12 dB)", 1024, 48000.0, [] (double f) { return bell (f, 12.0 * 48000.0 / 1024.0, 12, 1); } },
        { "bell 12 bins wide (281.3 Hz Q 1 +12 dB)", 2048, 48000.0, [] (double f) { return bell (f, 12.0 * 48000.0 / 2048.0, 12, 1); } },
        { "bell 12 bins wide (140.6 Hz Q 1 +12 dB)", 4096, 48000.0, [] (double f) { return bell (f, 12.0 * 48000.0 / 4096.0, 12, 1); } },
        { "bell 12 bins wide (35.2 Hz Q 1 +12 dB)", 16384, 48000.0, [] (double f) { return bell (f, 12.0 * 48000.0 / 16384.0, 12, 1); } },
        // Linear Low (N 2048 at 44.1 / 48 kHz): everyday low-end moves
        { "Linear Low: low shelf 100 Hz +6 dB", 2048, 48000.0, [] (double f) { return lowShelf (f, 100, 6, 0.7071); } },
        { "Linear Low: bell 200 Hz +6 dB Q 1", 2048, 48000.0, [] (double f) { return bell (f, 200, 6, 1); } },
        { "Linear Low: bell 120 Hz +4 dB Q 0.7", 2048, 48000.0, [] (double f) { return bell (f, 120, 4, 0.7); } },
        { "Linear Low: bell 300 Hz -9 dB Q 1.4", 2048, 48000.0, [] (double f) { return bell (f, 300, -9, 1.4); } },
        { "Linear Low: low shelf 100 Hz +6 dB", 2048, 44100.0, [] (double f) { return lowShelf (f, 100, 6, 0.7071); } },
    };
    for (const auto& c : cases)
    {
        const auto r = measureLinear (c.n, c.fs, c.f);
        char what[128];
        std::snprintf (what, sizeof (what), "%s (N %d, %.1f kHz)", c.name, c.n, c.fs / 1000.0);
        testkit::check (r.worstDb < 0.2, what, "max |err| %.4f dB at %.1f Hz", r.worstDb, r.worstHz);
        testkit::check (r.symmetry < 1e-6 && r.gdDev < 0.01, "  linear phase: IR symmetric about latency, group delay == latency",
                        "asymmetry %.1e of peak, max |gd - L| %.2e samples", r.symmetry, r.gdDev);
    }

    // a bell 10 bins wide is the resolution limit (informational, not a smooth target any more)
    const auto lim = measureLinear (16384, 48000.0, [] (double f) { return bell (f, 10.0 * 48000.0 / 16384.0, 12, 1); });
    std::printf ("  [info] resolution limit: bell 10 bins wide (29 Hz Q 1 +12 dB, N 16384 @ 48k): max err %.3f dB\n", lim.worstDb);

    // negative zero-phase target: polarity inversion
    {
        FirEngine e; e.prepare (48000.0, 512, 4096, FirMode::linear, 1);
        for (auto& v : e.editTarget().ll) v = cd (-0.5, 0.0);
        e.commitTarget();
        const auto h = impulseResponse (e, 1, 0, 0, 6000);
        double other = 0.0;
        for (int i = 0; i < (int) h.size(); ++i) if (i != e.latencySamples()) other = std::max (other, std::abs (h[(size_t) i]));
        testkit::check (std::abs (h[(size_t) e.latencySamples()] + 0.5) < 1e-6 && other < 1e-6, "negative target -0.5 -> inverted, -6 dB impulse",
                        "h[L] %.7f, other taps %.1e", h[(size_t) e.latencySamples()], other);
    }

    // brickwall low cut (1/24-octave raised-cosine edge): stop band = the window's side lobes; and the kernel's
    // support, which must be the whole span [1, N - 1] at every N (taps before the partition delay included)
    for (int n : { 2048, 16384 })
    {
        const double fs = 48000.0;
        auto brick = [] (double f) -> cd {
            const double lo = 100.0 * std::pow (2.0, -1.0 / 24.0);
            if (f >= 100.0) return 1.0;
            if (f <= lo) return 0.0;
            return 0.5 - 0.5 * std::cos (kPi * std::log2 (f / lo) * 24.0);
        };
        FirEngine e; e.prepare (fs, 512, n, FirMode::linear, 1);
        fillTarget (e, e.editTarget().ll, brick, fs, true);
        e.commitTarget();
        const auto h = impulseResponse (e, 1, 0, 0, n + 1024);
        // edge regions of one partition each at both ends of the span, against what the output holds past N - 1
        // (float round-off of the convolution only); h[0] is the window's zero, computed exactly by the head
        const int b = e.partitionSize();
        double head = 0.0, tail = 0.0, beyond = 0.0;
        for (int i = 1; i <= b; ++i) head = std::max (head, std::abs (h[(size_t) i]));
        for (int i = n - b; i < n; ++i) tail = std::max (tail, std::abs (h[(size_t) i]));
        for (int i = n; i < (int) h.size(); ++i) beyond = std::max (beyond, std::abs (h[(size_t) i]));
        const double floor = std::max (beyond, 1e-30);
        testkit::check (h[0] == 0.0 && head > 100.0 * floor && tail > 100.0 * floor, "  linear window spans the whole kernel [1, N - 1]",
                        "N %d: h[0] %.1e, max |h| in [1, %d] %.2e, in [%d, %d] %.2e, past N - 1 %.2e (round-off)",
                        n, h[0], b, head, n - b, n - 1, tail, beyond);
        if (n != 16384) continue;
        const auto H = dtft (h, orderFor (8 * n));
        const int m = (int) (H.size() - 1) * 2;
        double worst = -400.0, pass = 0.0;
        for (int k = 1; k <= m / 2; ++k)
        {
            const double f = k * fs / m;
            if (f <= 80.0) worst = std::max (worst, testkit::db (std::abs (H[(size_t) k])));
            if (f >= 120.0 && f < 0.49 * fs) pass = std::max (pass, std::abs (testkit::db (std::abs (H[(size_t) k]))));
        }
        testkit::check (worst < -95.0 && pass < 0.01, "brickwall low cut 100 Hz (N 16384): stop band below 80 Hz",
                        "stop band max %.1f dB, pass band ripple %.4f dB", worst, pass);
    }
}

//======================================================================================================================
template <typename F>
static void checkNatural (const char* name, int n, double fs, F target)
{
    FirEngine e; e.prepare (fs, 512, n, FirMode::natural, 1);
    fillTarget (e, e.editTarget().ll, target, fs, false);
    e.commitTarget();
    const int p = e.latencySamples();
    const auto h = impulseResponse (e, 1, 0, 0, n + 1024);
    const int order = orderFor (4 * n);
    const auto H = dtft (h, order);
    const int m = 1 << order;
    double wm = 0.0, wp = 0.0, worstHz = 0.0, m47 = 0.0, m49 = 0.0, m4999 = 0.0, p46 = 0.0, pTop = 0.0;
    for (int k = 1; k <= m / 2; ++k)
    {
        const double f = k * fs / m;
        if (f < 3.0 * fs / n || f > 0.4999 * fs) continue;
        const cd meas = H[(size_t) k] * std::polar (1.0, kTwoPi * f * p / fs);   // remove the pre-delay
        const cd ref = target (f);
        const double dm = std::abs (testkit::db (std::abs (meas)) - testkit::db (std::abs (ref)));
        const double dp = std::abs (std::arg (meas / ref)) * 180.0 / kPi;
        const double rel = f / fs;
        if (rel <= 0.45)
        {
            if (dm > wm) worstHz = f;
            wm = std::max (wm, dm); wp = std::max (wp, dp);
        }
        else if (rel <= 0.47) m47 = std::max (m47, dm);
        else if (rel <= 0.49) m49 = std::max (m49, dm);
        else m4999 = std::max (m4999, dm);
        if (rel > 0.45 && rel <= FirEngine::kEaseStart) p46 = std::max (p46, dp);
        if (rel > FirEngine::kEaseStart) pTop = std::max (pTop, dp);
    }
    const double magAll = std::max ({ wm, m47, m49, m4999 });
    double pre = 0.0, total = 0.0;
    for (int i = 0; i < (int) h.size(); ++i) { total += h[(size_t) i] * h[(size_t) i]; if (i < p) pre += h[(size_t) i] * h[(size_t) i]; }
    char what[128];
    std::snprintf (what, sizeof (what), "%s (N %d, fs %.0f, pre-delay %d)", name, n, fs, p);
    testkit::check (wm < 0.05 && wp < 0.3 && magAll < 0.1, what,
                    "to .45 fs: %.4f dB (at %.0f Hz), %.3f deg | max |dB err| .45-.47 %.3f, .47-.49 %.3f, .49-.4999 %.3f fs | pre-ring %.1f dB",
                    wm, worstHz, wp, m47, m49, m4999, 10.0 * std::log10 (std::max (pre, 1e-30) / total));
    testkit::check (p46 < 0.5 && pTop < 90.5, "  phase: exact to .46 fs, eased to a real response at fs/2 above",
                    ".45-.46 fs %.3f deg, above .46 fs at most %.1f deg (limit 90)", p46, pTop);
}

static void testNaturalPhase()
{
    std::printf ("\nNatural phase: complex analog response after the pre-delay (to 0.45 fs: < 0.05 dB, < 0.3 deg; magnitude to\n"
                 "0.4999 fs: < 0.1 dB, spec 0.2)\n");
    checkNatural ("one-pole low pass 1 kHz", 8192, 48000.0, [] (double f) { return onePoleLowPass (f, 1000.0); });
    checkNatural ("one-pole low pass 1 kHz", 8192, 44100.0, [] (double f) { return onePoleLowPass (f, 1000.0); });
    checkNatural ("one-pole low pass 1 kHz", 16384, 96000.0, [] (double f) { return onePoleLowPass (f, 1000.0); });
    checkNatural ("one-pole high pass 200 Hz", 8192, 48000.0, [] (double f) { return onePoleHighPass (f, 200.0); });
    checkNatural ("bell 100 Hz +9 dB Q 1", 16384, 48000.0, [] (double f) { return bell (f, 100, 9, 1); });
    checkNatural ("high shelf 12 kHz +6 dB", 8192, 48000.0, [] (double f) { return highShelf (f, 12000, 6, 0.7); });
    checkNatural ("high shelf 12 kHz +6 dB", 8192, 44100.0, [] (double f) { return highShelf (f, 12000, 6, 0.7); });
    checkNatural ("bell 15 kHz -12 dB Q 2", 8192, 48000.0, [] (double f) { return bell (f, 15000, -12, 2); });
    checkNatural ("bell 15 kHz -12 dB Q 2", 8192, 44100.0, [] (double f) { return bell (f, 15000, -12, 2); });
    checkNatural ("bell 8 kHz +6 dB Q 0.7", 8192, 48000.0, [] (double f) { return bell (f, 8000, 6, 0.7); });
    checkNatural ("high shelf 5 kHz -6 dB", 16384, 96000.0, [] (double f) { return highShelf (f, 5000, -6, 0.7); });
    checkNatural ("bell 18 kHz +9 dB Q 3", 65536, 192000.0, [] (double f) { return bell (f, 18000, 9, 3); });
}

//======================================================================================================================
/** Reference: a mono engine with target f run on x (same N / mode / fs). */
template <typename F>
static Vec monoReference (const Vec& x, int n, double fs, FirMode mode, F f)
{
    FirEngine e; e.prepare (fs, 512, n, mode, 1);
    fillTarget (e, e.editTarget().ll, f, fs, mode == FirMode::linear);
    e.commitTarget();
    settle (e);
    Vec y = x;
    runBlocks (e, y.data(), nullptr, 1, (int) y.size(), 512);
    return y;
}

static Vec delayed (const Vec& x, int d, float g)
{
    Vec y (x.size(), 0.0f);
    for (size_t i = (size_t) d; i < x.size(); ++i) y[i] = g * x[i - (size_t) d];
    return y;
}

static void testMatrix()
{
    std::printf ("\nChannel matrix: mid/side, diagonal, full 2x2 (against mono references), topology detection\n");
    const double fs = 48000.0;
    for (FirMode mode : { FirMode::linear, FirMode::natural })
    {
        const char* mn = modeName (mode);
        const int n = 8192;
        const size_t len = 40000;
        const Vec L0 = noiseVec (len, 21), R0 = noiseVec (len, 22);
        const bool zp = mode == FirMode::linear;

        // mid/side: H_M = 1, H_S = -1 (side inverted) -> L' = R, R' = L
        {
            FirEngine e; e.prepare (fs, 512, n, mode, 2);
            auto& t = e.editTarget();
            for (int k = 0; k < e.numBins(); ++k) { t.ll[(size_t) k] = t.rr[(size_t) k] = 0.0; t.lr[(size_t) k] = t.rl[(size_t) k] = 1.0; }
            t.diagonal = false; t.identicalLR = true;
            e.commitTarget(); settle (e);
            Vec l = L0, r = R0;
            runBlocks (e, l.data(), r.data(), 2, (int) len, 300);
            const int d = e.latencySamples();
            const double err = std::max (maxAbsDiff (l, delayed (R0, d, 1.0f)), maxAbsDiff (r, delayed (L0, d, 1.0f)));
            char what[96]; std::snprintf (what, sizeof (what), "%s mid/side: side inverted -> channels swapped", mn);
            testkit::check (err < 3e-6, what, "max err %.1e", err);
        }
        // mid/side with a shaped mid: H_M = bell, H_S = 0.5 (ll = (M + S) / 2, lr = (M - S) / 2)
        {
            auto mid = [] (double f) { return bell (f, 700, 8, 1.5); };
            FirEngine e; e.prepare (fs, 512, n, mode, 2);
            auto& t = e.editTarget();
            for (int k = 0; k < e.numBins(); ++k)
            {
                const cd m = zp ? cd (std::abs (mid (k * fs / n)), 0.0) : mid (k * fs / n);
                t.ll[(size_t) k] = t.rr[(size_t) k] = 0.5 * (m + 0.5);
                t.lr[(size_t) k] = t.rl[(size_t) k] = 0.5 * (m - 0.5);
            }
            t.diagonal = false; t.identicalLR = true;
            e.commitTarget(); settle (e);
            Vec l = L0, r = R0;
            runBlocks (e, l.data(), r.data(), 2, (int) len, 300);
            Vec m (len), s (len);
            for (size_t i = 0; i < len; ++i) { m[i] = 0.5f * (L0[i] + R0[i]); s[i] = 0.5f * (L0[i] - R0[i]); }
            const Vec ym = monoReference (m, n, fs, mode, mid);
            const Vec ys = delayed (s, e.latencySamples(), 0.5f);
            double err = 0.0;
            for (size_t i = 0; i < len; ++i) err = std::max ({ err, (double) std::abs (l[i] - (ym[i] + ys[i])), (double) std::abs (r[i] - (ym[i] - ys[i])) });
            char what[96]; std::snprintf (what, sizeof (what), "%s mid/side: bell on mid, -6 dB on side", mn);
            testkit::check (err < 5e-6, what, "max err vs M/S reference %.1e (output rms %.3f)", err, testkit::rms (l));
        }
        // diagonal, different channels; full matrix with all four kernels distinct
        auto fa = [] (double f) { return bell (f, 300, 9, 1); };
        auto fb = [] (double f) { return highShelf (f, 4000, -6, 0.7); };
        for (int full = 0; full < 2; ++full)
        {
            FirEngine e; e.prepare (fs, 512, n, mode, 2);
            auto& t = e.editTarget();
            fillTarget (e, t.ll, fa, fs, zp);
            fillTarget (e, t.rr, fb, fs, zp);
            for (int k = 0; k < e.numBins(); ++k) { t.lr[(size_t) k] = full ? 0.5 : 0.0; t.rl[(size_t) k] = full ? -0.25 : 0.0; }
            t.diagonal = ! full; t.identicalLR = false;
            e.commitTarget(); settle (e);
            Vec l = L0, r = R0;
            runBlocks (e, l.data(), r.data(), 2, (int) len, 300);
            const int d = e.latencySamples();
            const Vec ya = monoReference (L0, n, fs, mode, fa), yb = monoReference (R0, n, fs, mode, fb);
            const Vec rl = delayed (R0, d, full ? 0.5f : 0.0f), lr = delayed (L0, d, full ? -0.25f : 0.0f);
            double err = 0.0;
            for (size_t i = 0; i < len; ++i) err = std::max ({ err, (double) std::abs (l[i] - (ya[i] + rl[i])), (double) std::abs (r[i] - (lr[i] + yb[i])) });
            char what[96];
            std::snprintf (what, sizeof (what), full ? "%s full 2x2: LL bell, LR 0.5, RL -0.25, RR shelf" : "%s diagonal: LL bell, RR shelf", mn);
            testkit::check (err < 5e-6 && e.numActiveKernels() == (full ? 4 : 2), what, "max err vs reference %.1e, %d kernels", err, e.numActiveKernels());
        }

        // topology detection: flags left at "full" (false / false), the bins decide. Each case is compared bit for
        // bit with an engine that was given the exact flags.
        struct D { const char* what; int topo; bool symmetricData; int expectKernels; };
        const D cases[] = { { "symmetric matrix (rr == ll, rl == lr) -> mid/side", 2, true, 2 },
                            { "lr == rl == 0 -> diagonal", 1, false, 2 },
                            { "lr == rl == 0, rr == ll -> one shared kernel", 0, false, 1 } };
        for (const auto& c : cases)
        {
            FirEngine a, b;
            a.prepare (fs, 512, n, mode, 2);
            b.prepare (fs, 512, n, mode, 2);
            fillTopology (a, c.topo, fs, 3);
            fillTopology (b, c.topo, fs, 3);
            a.editTarget().diagonal = false; a.editTarget().identicalLR = false;   // a: no promises
            a.commitTarget(); b.commitTarget();
            Vec la = L0, ra = R0, lb = L0, rb = R0;
            runBlocks (a, la.data(), ra.data(), 2, (int) len, 300);
            runBlocks (b, lb.data(), rb.data(), 2, (int) len, 300);
            const double diff = std::max (maxAbsDiff (la, lb), maxAbsDiff (ra, rb));
            char what[128]; std::snprintf (what, sizeof (what), "%s detection: %s", mn, c.what);
            testkit::check (a.numActiveKernels() == c.expectKernels && diff <= 0.0, what, "%d kernels (flags say 4), output diff to exact flags %.1e",
                            a.numActiveKernels(), diff);
        }
        {
            FirEngine a; a.prepare (fs, 512, n, mode, 2);
            fillTopology (a, 0, fs, 3);
            a.editTarget().identicalLR = false;   // diagonal flag, rr == ll in the bins
            a.commitTarget();
            FirEngine f; f.prepare (fs, 512, n, mode, 2);
            fillTopology (f, 3, fs, 3);
            f.commitTarget();
            char what[128]; std::snprintf (what, sizeof (what), "%s detection: diagonal flag + rr == ll -> 1; asymmetric -> 4", mn);
            testkit::check (a.numActiveKernels() == 1 && f.numActiveKernels() == 4, what, "%d and %d kernels", a.numActiveKernels(), f.numActiveKernels());
        }
    }
}

//======================================================================================================================
/** Gain envelope y[n] / x[n - lat] across a commit of a flat target: max slope per sample, |env - 1| before the
    partition boundary where the fade starts, |env - gain| from one partition after it, and when it moves.
    A raised-cosine fade over B samples moves at most 0.75 sin (pi / 2B) per sample; a click (a switch inside
    the block) would be a step of up to 0.75. */
struct FadeResult { double maxSlope = 0.0, before = 0.0, after = 0.0; int start = -1, end = -1, fadeAt = 0; bool monotonic = true; };

static FadeResult measureFade (FirMode mode, int n, int commitAt, double gainTo)
{
    const double fs = 48000.0;
    FirEngine e; e.prepare (fs, 512, n, mode, 2);
    const int lat = e.latencySamples(), b = e.partitionSize();
    // the design starts at the first partition boundary after the commit and takes designBoundaries(1) of them
    const int fadeAt = (commitAt / b + e.designBoundaries (1)) * b;
    const size_t len = (size_t) fadeAt + 4000;
    const Vec x = noiseVec (len, 5);
    Vec l = x, r = x;
    runBlocks (e, l.data(), r.data(), 2, commitAt, 97);
    for (auto& v : e.editTarget().ll) v = gainTo;
    e.commitTarget();
    runBlocks (e, l.data() + commitAt, r.data() + commitAt, 2, (int) len - commitAt, 97);
    FadeResult res;
    res.fadeAt = fadeAt;
    double prevEnv = 1.0; int prevI = -1;
    for (size_t i = (size_t) lat; i < len; ++i)
    {
        const float xi = x[i - (size_t) lat];
        if (std::abs (xi) < 0.15f) continue;   // the ratio's float noise stays ~1e-6
        const double env = (double) l[i] / (double) xi;
        if ((int) i < fadeAt) res.before = std::max (res.before, std::abs (env - 1.0));
        if (prevI >= 0)
        {
            res.maxSlope = std::max (res.maxSlope, std::abs (env - prevEnv) / (double) ((int) i - prevI));
            if (env > prevEnv + 1e-5) res.monotonic = false;
        }
        if (res.start < 0 && env < 1.0 - 2e-5) res.start = (int) i;              // float FFT path: |env - 1| ~ 3e-6
        if (res.end < 0 && std::abs (env - gainTo) < 2e-5) res.end = (int) i;
        if ((int) i >= fadeAt + b) res.after = std::max (res.after, std::abs (env - gainTo));
        prevEnv = env; prevI = (int) i;
    }
    return res;
}

/** 4th-order Butterworth high pass (two RBJ biquads), double precision. */
static std::vector<double> highPass (const Vec& x, double fs, double fc)
{
    Biquad s[2];
    const double qs[2] = { 0.5411961, 1.3065630 };
    for (int i = 0; i < 2; ++i)
    {
        const double w0 = kTwoPi * fc / fs, cw = std::cos (w0), al = std::sin (w0) / (2.0 * qs[i]), a0 = 1.0 + al;
        s[i].b0 = (1.0 + cw) / 2.0 / a0; s[i].b1 = -(1.0 + cw) / a0; s[i].b2 = s[i].b0;
        s[i].a1 = -2.0 * cw / a0; s[i].a2 = (1.0 - al) / a0;
    }
    Tdf2 st[2];
    std::vector<double> y (x.size());
    for (size_t i = 0; i < x.size(); ++i) y[i] = st[1].process (s[1], st[0].process (s[0], (double) x[i]));
    return y;
}

static void testCrossfade()
{
    std::printf ("\nCommit crossfade: identity -> -12 dB broadband is a smooth raised-cosine envelope, no click\n");
    for (FirMode mode : { FirMode::linear, FirMode::natural })
        for (int n : { 4096, 16384, 65536 })
        {
            FirEngine probe; probe.prepare (48000.0, 512, n, mode, 2);
            const int b = probe.partitionSize();
            const int commitAt = std::max (20011, probe.latencySamples() + 7011);
            const auto r = measureFade (mode, n, commitAt, 0.25);
            const double slopeLimit = 0.75 * std::sin (kPi / (2.0 * b));   // max step of 1 - 0.75 * raised cosine over B
            char what[96];
            std::snprintf (what, sizeof (what), "%s N %d (B %d): envelope slope <= raised cosine", modeName (mode), n, b);
            testkit::check (r.maxSlope <= slopeLimit * 1.001 + 1e-5 && r.monotonic && r.before < 1e-5 && r.after < 1e-5,
                            what, "max step %.5f/sample (limit %.5f), monotonic %d, |env-1| before the fade %.1e, |env-0.25| one partition later %.1e",
                            r.maxSlope, slopeLimit, (int) r.monotonic, r.before, r.after);
            testkit::check (r.start >= r.fadeAt && r.start < r.fadeAt + 16 && r.end > r.start && r.end <= r.fadeAt + b + 16,
                            "  fade starts at the boundary the design completes, lasts one partition",
                            "commit at %d, design %d boundar%s -> fade at %d, envelope moves %d .. %d (%d samples)", commitAt,
                            probe.designBoundaries (1), probe.designBoundaries (1) == 1 ? "y" : "ies", r.fadeAt, r.start, r.end, r.end - r.start);
        }

    // sine through the switch: energy above 3 kHz (a click is broadband) vs a hard gain switch
    {
        const double fs = 48000.0;
        FirEngine e; e.prepare (fs, 512, 16384, FirMode::linear, 1);
        const int lat = e.latencySamples(), commitAt = 30000;
        const Vec x = testkit::sine (fs, 220.0, 1.5, 0.5f);
        Vec y = x;
        runBlocks (e, y.data(), nullptr, 1, commitAt, 128);
        for (auto& v : e.editTarget().ll) v = 0.25;
        e.commitTarget();
        runBlocks (e, y.data() + commitAt, nullptr, 1, (int) y.size() - commitAt, 128);
        const int fadeAt = (commitAt / e.partitionSize() + e.designBoundaries (1)) * e.partitionSize();   // output time of the fade
        Vec hard (x.size(), 0.0f);   // the same switch without a fade
        for (size_t i = (size_t) lat; i < x.size(); ++i) hard[i] = x[i - (size_t) lat] * ((int) i < fadeAt ? 1.0f : 0.25f);
        const auto hy = highPass (y, fs, 3000.0), hh = highPass (hard, fs, 3000.0);
        double py = 0.0, ph = 0.0, steady = 0.0;
        for (size_t i = (size_t) (fadeAt - 2000); i < (size_t) (fadeAt + 3000); ++i) { py = std::max (py, std::abs (hy[i])); ph = std::max (ph, std::abs (hh[i])); }
        for (size_t i = (size_t) (lat + 8000); i < (size_t) (fadeAt - 2000); ++i) steady = std::max (steady, std::abs (hy[i]));
        testkit::check (testkit::db (py / 0.5) < -80.0 && py < 4.0 * steady + 1e-6, "220 Hz sine: content above 3 kHz during the fade",
                        "%.1f dB re signal (steady state %.1f dB); a hard switch gives %.1f dB",
                        testkit::db (py / 0.5), testkit::db (steady / 0.5), testkit::db (ph / 0.5));
    }

    // state of the transition, and a commit without audio history (after prepare / reset) applying at once
    {
        FirEngine e; e.prepare (48000.0, 512, 4096, FirMode::linear, 1);
        for (auto& v : e.editTarget().ll) v = 0.5;
        e.commitTarget();
        const bool immediate = ! e.isTransitioning();
        Vec x (6000, 0.0f); x[0] = 1.0f;
        runBlocks (e, x.data(), nullptr, 1, 6000, 512);
        const double first = x[(size_t) e.latencySamples()];
        for (auto& v : e.editTarget().ll) v = 1.0;
        e.commitTarget();
        const bool during = e.isTransitioning();
        Vec y (2 * 256 + 3, 0.0f);
        runBlocks (e, y.data(), nullptr, 1, (int) y.size(), 64);
        testkit::check (immediate && std::abs (first - 0.5) < 1e-6 && during && ! e.isTransitioning(),
                        "commit with no audio history applies at once; isTransitioning()",
                        "first impulse %.6f (target 0.5), transitioning: after fresh commit %d, after live commit %d, 2 partitions later %d",
                        first, (int) ! immediate, (int) during, (int) e.isTransitioning());
    }

    // rapid commits (every 100 samples, faster than a fade): smooth, and the last one wins
    {
        FirEngine e; e.prepare (48000.0, 512, 4096, FirMode::natural, 1);
        const int b = e.partitionSize(), lat = e.latencySamples();
        const size_t len = 20000;
        const Vec x = noiseVec (len, 9);
        Vec y = x;
        std::mt19937 rng (4);
        testkit::UniformReal<double> g (0.1, 1.0);
        double last = 1.0, gmin = 1.0, gmax = 1.0;
        int at = 0;
        for (int c = 0; c < 40; ++c)
        {
            runBlocks (e, y.data() + at, nullptr, 1, 100, 33);
            at += 100;
            last = g (rng); gmin = std::min (gmin, last); gmax = std::max (gmax, last);
            for (auto& v : e.editTarget().ll) v = last;
            e.commitTarget();
        }
        runBlocks (e, y.data() + at, nullptr, 1, (int) len - at, 33);
        double maxSlope = 0.0, prev = 1.0, endErr = 0.0; int prevI = -1;
        for (size_t i = (size_t) lat; i < len; ++i)
        {
            const float xi = x[i - (size_t) lat];
            if (std::abs (xi) < 0.15f) continue;   // the ratio's float noise stays ~1e-6
            const double env = (double) y[i] / xi;
            if (prevI >= 0) maxSlope = std::max (maxSlope, std::abs (env - prev) / (double) ((int) i - prevI));
            if (i > (size_t) at + (size_t) (3 * b + lat)) endErr = std::max (endErr, std::abs (env - last));
            prev = env; prevI = (int) i;
        }
        const double limit = (gmax - gmin) * std::sin (kPi / (2.0 * b));
        testkit::check (maxSlope <= limit * 1.001 + 1e-5 && endErr < 1e-5, "40 commits 100 samples apart: smooth, last one wins",
                        "max step %.5f/sample (limit %.5f), final gain error %.1e", maxSlope, limit, endErr);
    }
}

//======================================================================================================================
static void testDesignScheduling()
{
    std::printf ("\nDesign scheduling: bounded steps at partition boundaries, staged targets, no starvation\n");

    // A commit stream faster than the design (N 65536 at 96 kHz, two kernels: L gain g, R gain g / 2, committed
    // every 2016 samples = 21 ms, the rate EqEngine commits at while anything moves). Restarting the design on every
    // commit would never finish; staging lets each design complete and the sound follow the stream. Every plateau
    // must be a committed gain on both channels with the exact L / R ratio (both kernels from one commit).
    {
        const double fs = 96000.0;
        FirEngine e; e.prepare (fs, 512, 65536, FirMode::linear, 2);
        const int lat = e.latencySamples(), b = e.partitionSize(), interval = 2016, commits = 60;
        const int streamEnd = lat + 4000 + commits * interval;
        const size_t len = (size_t) streamEnd + 20000;
        const Vec xl = noiseVec (len, 61), xr = noiseVec (len, 62);
        Vec l = xl, r = xr;
        std::vector<double> gains;
        runBlocks (e, l.data(), r.data(), 2, lat + 4000, 256);
        int at = lat + 4000;
        for (int c = 0; c < commits; ++c)
        {
            const double g = 0.4 + 0.05 * (double) ((c * 7) % 11);
            gains.push_back (g);
            auto& t = e.editTarget();
            for (auto& v : t.ll) v = g;
            for (auto& v : t.rr) v = 0.5 * g;
            t.diagonal = true; t.identicalLR = false;
            e.commitTarget();
            runBlocks (e, l.data() + at, r.data() + at, 2, interval, 256);
            at += interval;
        }
        runBlocks (e, l.data() + at, r.data() + at, 2, (int) len - at, 256);
        // plateaus: the envelope in the middle of each partition block (fades span exactly one block)
        int updates = 0;
        double prev = 1.0, ratioErr = 0.0;
        for (int blk = (lat + 4000) / b + 1; (blk + 1) * b < (int) len; ++blk)
        {
            double el = 0.0, er = 0.0; int cnt = 0;
            for (int i = blk * b + b / 4; i < blk * b + 3 * b / 4; ++i)
            {
                const float a = xl[(size_t) (i - lat)], c = xr[(size_t) (i - lat)];
                if (std::abs (a) < 0.15f || std::abs (c) < 0.15f) continue;
                el += l[(size_t) i] / a; er += r[(size_t) i] / c; ++cnt;
            }
            if (cnt == 0) continue;
            el /= cnt; er /= cnt;
            if (std::abs (el - prev) < 1e-4) continue;
            // a new plateau, or a fade block (its mid-block value lies between two gains): accept plateaus only
            bool committed = std::abs (el - 1.0) < 1e-4;
            for (double g : gains) committed = committed || std::abs (el - g) < 1e-4;
            if (! committed) { prev = -1.0; continue; }   // fade block
            ++updates;
            ratioErr = std::max (ratioErr, std::abs (er - 0.5 * el));
            prev = el;
        }
        double finalErr = 0.0;
        for (size_t i = len - 4000; i < len; ++i)
            if (std::abs (xl[i - (size_t) lat]) >= 0.15f) finalErr = std::max (finalErr, std::abs ((double) l[i] / xl[i - (size_t) lat] - gains.back()));
        const int perDesign = e.designBoundaries (2);
        const int expect = commits * interval / ((perDesign + 1) * b);   // at least one update per design time
        testkit::check (updates >= expect && ratioErr < 1e-4 && finalErr < 1e-4,
                        "60 commits 21 ms apart, design 2 kernels at N 65536 / 96 kHz: follows the stream",
                        "design %d boundaries (%.1f ms); %d gain updates heard (>= %d), L/R ratio error %.1e, final gain error %.1e",
                        perDesign, 1000.0 * perDesign * b / fs, updates, expect, ratioErr, finalErr);
    }

    // staging: edits after a commit (without a new commit) do not leak into the design in flight
    {
        FirEngine e; e.prepare (48000.0, 512, 65536, FirMode::linear, 1);
        Vec x = noiseVec (8000, 63);
        runBlocks (e, x.data(), nullptr, 1, 8000, 512);
        for (auto& v : e.editTarget().ll) v = 0.5;
        e.commitTarget();
        const bool designing = e.isDesigning();
        for (auto& v : e.editTarget().ll) v = 0.25;   // not committed
        settle (e);
        const auto h = impulseResponse (e, 1, 0, 0, 40000);
        const double first = h[(size_t) e.latencySamples()];
        e.commitTarget();
        const auto h2 = impulseResponse (e, 1, 0, 0, 40000);
        testkit::check (designing && std::abs (first - 0.5) < 1e-6 && std::abs (h2[(size_t) e.latencySamples()] - 0.25) < 1e-6,
                        "edits after commitTarget() wait for the next commit", "designing after commit %d, h[L] %.6f (committed 0.5), after the next commit %.6f",
                        (int) designing, first, h2[(size_t) e.latencySamples()]);
    }

    // reset() during a design: a set that fits kImmediateBudget applies at once (2 kernels at N 16384); a larger one
    // (4 kernels at N 65536) finishes at the next boundaries and fades in
    for (int topo : { 1, 3 })
    {
        const int n = topo == 3 ? 65536 : 16384;
        FirEngine e; e.prepare (96000.0, 512, n, FirMode::linear, 2);
        Vec l = noiseVec (4000, 64), r = noiseVec (4000, 65);
        runBlocks (e, l.data(), r.data(), 2, 4000, 512);
        auto& t = e.editTarget();
        for (int k = 0; k < e.numBins(); ++k) { t.ll[(size_t) k] = 0.5; t.rr[(size_t) k] = 0.7; t.lr[(size_t) k] = topo == 3 ? 0.1 : 0.0; t.rl[(size_t) k] = topo == 3 ? -0.2 : 0.0; }
        t.diagonal = topo != 3; t.identicalLR = false;
        e.commitTarget();
        e.reset();
        const bool atOnce = ! e.isTransitioning();
        const int kernels = topo == 3 ? 4 : 2;
        const double cost = e.designCost (kernels);
        const auto h = impulseResponse (e, 2, 0, 0, 40000), hx = impulseResponse (e, 2, 0, 1, 40000);
        const int L = e.latencySamples();
        const bool ok = std::abs (h[(size_t) L] - 0.5) < 1e-6 && std::abs (hx[(size_t) L] - (topo == 3 ? -0.2 : 0.0)) < 1e-6;
        char what[128];
        std::snprintf (what, sizeof (what), "reset() mid-design, %d kernels (N %d): %s", kernels, n, topo == 3 ? "completes later" : "applies at once");
        testkit::check (ok && atOnce == (topo != 3) && atOnce == (cost <= FirEngine::kImmediateBudget), what,
                        "design cost %.0f units (immediate budget %.0f), transitioning after reset %d, then h_LL[L] %.6f, h_RL[L] %.6f",
                        cost, FirEngine::kImmediateBudget, (int) ! atOnce, h[(size_t) L], hx[(size_t) L]);
    }

    // a fresh commit too large for kImmediateBudget (full matrix, N 65536) fades in after its remaining steps
    {
        FirEngine e; e.prepare (96000.0, 512, 65536, FirMode::natural, 2);
        auto& t = e.editTarget();
        for (int k = 0; k < e.numBins(); ++k) { t.ll[(size_t) k] = 0.5; t.rr[(size_t) k] = 0.7; t.lr[(size_t) k] = 0.1; t.rl[(size_t) k] = -0.2; }
        t.diagonal = false; t.identicalLR = false;
        const double ms = 1000.0 * testkit::timeIt ([&] { e.commitTarget(); });
        const bool pending = e.isTransitioning();
        int boundaries = 0;
        Vec l (512, 0.0f), r (512, 0.0f);
        while (e.isTransitioning() && boundaries < 1000) { runBlocks (e, l.data(), r.data(), 2, 512, 512); ++boundaries; }
        const auto h = impulseResponse (e, 2, 1, 0, 4000);
        testkit::check (pending && boundaries > 0 && e.numActiveKernels() == 4 && std::abs (h[(size_t) e.latencySamples()] - 0.1) < 1e-6,
                        "fresh 4-kernel commit at N 65536: bounded, rest at the next boundaries",
                        "commitTarget %.3f ms, then %d more boundaries; h_LR[P] %.6f", ms, boundaries, h[(size_t) e.latencySamples()]);
    }
}

//======================================================================================================================
static void testBlockInvariance()
{
    std::printf ("\nHost chunking: any block size 1..maxBlockSize gives the output of one big block (bit-exact)\n");
    struct Cfg { const char* name; FirMode mode; int n; bool diagonal, identical; };
    const Cfg cfgs[] = { { "linear 16384 diagonal", FirMode::linear, 16384, true, false },
                         { "linear 4096 mid/side", FirMode::linear, 4096, false, true },
                         { "natural 8192 full matrix", FirMode::natural, 8192, false, false },
                         { "natural 2048 identical", FirMode::natural, 2048, true, true },
                         { "linear 65536 full matrix (multi-boundary design)", FirMode::linear, 65536, false, false } };
    const int maxBlock = 1024, commitAt = 30011, commitAt2 = 31511;   // the second one lands while the first designs
    for (const auto& c : cfgs)
    {
        const size_t len = 72000;
        const Vec L0 = noiseVec (len, 31), R0 = noiseVec (len, 32);
        auto run = [&] (auto nextSize) {
            FirEngine e; e.prepare (48000.0, maxBlock, c.n, c.mode, 2);
            Vec l = L0, r = R0;
            size_t done = 0;
            int commitsDone = 0;
            while (done < len)
            {
                const int nextCommit = commitsDone == 0 ? commitAt : (commitsDone == 1 ? commitAt2 : -1);
                if (nextCommit >= 0 && done == (size_t) nextCommit)
                {
                    auto& t = e.editTarget();
                    const double fs = 48000.0, f0 = commitsDone == 0 ? 500.0 : 800.0;
                    fillTarget (e, t.ll, [&] (double f) { return bell (f, f0, 6, 1); }, fs, c.mode == FirMode::linear);
                    fillTarget (e, t.rr, [] (double f) { return lowShelf (f, 150, -4, 0.7); }, fs, c.mode == FirMode::linear);
                    for (auto& v : t.lr) v = 0.3;
                    for (auto& v : t.rl) v = commitsDone == 0 ? -0.2 : -0.1;
                    t.diagonal = c.diagonal; t.identicalLR = c.identical;
                    e.commitTarget();
                    ++commitsDone;
                    continue;
                }
                size_t sz = (size_t) nextSize();
                sz = std::min (sz, len - done);
                if (nextCommit >= 0) sz = std::min (sz, (size_t) nextCommit - done);
                float* ch[2] = { l.data() + done, r.data() + done };
                e.process (ch, 2, (int) sz);
                done += sz;
            }
            return std::make_pair (l, r);
        };
        const auto ref = run ([&] { return maxBlock; });
        std::mt19937 rng (77);
        testkit::UniformInt<int> u (1, maxBlock);
        const auto rnd = run ([&] { return u (rng); });
        double worst = std::max (maxAbsDiff (ref.first, rnd.first), maxAbsDiff (ref.second, rnd.second));
        char sizes[160] = "random 1..1024";
        int at = (int) std::strlen (sizes);
        for (int fixed : { 1, 7, 127, 509 })
        {
            const auto o = run ([&] { return fixed; });
            worst = std::max ({ worst, maxAbsDiff (ref.first, o.first), maxAbsDiff (ref.second, o.second) });
            at += std::snprintf (sizes + at, sizeof (sizes) - (size_t) at, ", %d", fixed);
        }
        double energy = testkit::rms (ref.first, (size_t) commitAt + 20000);
        char what[96]; std::snprintf (what, sizeof (what), "%s (2 commits mid-stream)", c.name);
        testkit::check (worst <= 0.0 && energy > 0.01, what, "max diff %.1e over %s (output rms %.3f)", worst, sizes, energy);
    }
}

//======================================================================================================================
static void testSafety()
{
    std::printf ("\nSafety: NaN / Inf, reset, determinism, no allocation after prepare\n");
    const double fs = 48000.0;
    // NaN / Inf / huge input: read as 0 (non-finite) or limited to 1e6
    for (FirMode mode : { FirMode::linear, FirMode::natural })
    {
        FirEngine e; e.prepare (fs, 512, 4096, mode, 2);
        fillTarget (e, e.editTarget().ll, [] (double f) { return bell (f, 1000, 6, 1); }, fs, mode == FirMode::linear);
        e.commitTarget(); e.reset();
        const size_t len = 20000;
        Vec l = noiseVec (len, 41), r = noiseVec (len, 42);
        Vec lz = l, rz = r;
        const float nan = std::numeric_limits<float>::quiet_NaN(), inf = std::numeric_limits<float>::infinity();
        for (size_t i : { 1000u, 1001u, 5000u, 7777u }) { l[i] = nan; r[i] = (i & 1) ? inf : -inf; lz[i] = 0.0f; rz[i] = 0.0f; }
        runBlocks (e, l.data(), r.data(), 2, (int) len, 256);
        e.reset();
        runBlocks (e, lz.data(), rz.data(), 2, (int) len, 256);
        const bool same = maxAbsDiff (l, lz) <= 0.0 && maxAbsDiff (r, rz) <= 0.0;
        Vec big (8000, 0.0f); big[100] = 1.0e30f; big[101] = -3.0e38f;
        Vec big2 = big;
        e.reset();
        runBlocks (e, big.data(), big2.data(), 2, 8000, 512);
        testkit::check (testkit::finite (l) && testkit::finite (r) && same && testkit::finite (big) && testkit::finite (big2),
                        mode == FirMode::linear ? "linear: NaN/Inf input read as 0, huge input stays finite" : "natural: NaN/Inf input read as 0, huge input stays finite",
                        "finite %d, identical to zeroed input %d, peak after 1e30 in: %.2e", (int) (testkit::finite (l) && testkit::finite (r)), (int) same, testkit::peak (big));
    }
    // NaN / Inf / huge target bins (natural: complex path; linear: real path)
    for (FirMode mode : { FirMode::natural, FirMode::linear })
    {
        FirEngine e; e.prepare (fs, 512, 4096, mode, 2);
        auto& t = e.editTarget();
        t.ll[10] = cd (std::numeric_limits<double>::quiet_NaN(), 0.0);
        t.ll[11] = cd (std::numeric_limits<double>::infinity(), std::numeric_limits<double>::infinity());
        t.rr[12] = cd (1.0e300, 0.0);
        t.rr[13] = cd (-std::numeric_limits<double>::infinity(), 0.0);
        t.diagonal = true; t.identicalLR = false;
        e.commitTarget();
        Vec l = noiseVec (20000, 1), r = noiseVec (20000, 2);
        runBlocks (e, l.data(), r.data(), 2, 20000, 512);
        char what[96]; std::snprintf (what, sizeof (what), "%s: NaN / Inf / 1e300 target bins -> finite output", modeName (mode));
        testkit::check (testkit::finite (l) && testkit::finite (r), what, "peak L %.2f, R %.2e", testkit::peak (l), testkit::peak (r));
    }
    // reset clears the history; the same input after reset gives the same output
    {
        FirEngine e; e.prepare (fs, 512, 8192, FirMode::natural, 2);
        fillTarget (e, e.editTarget().ll, [] (double f) { return bell (f, 2000, 9, 2); }, fs, false);
        e.commitTarget();
        Vec l = noiseVec (30000, 5), r = noiseVec (30000, 6);
        const Vec l0 = l, r0 = r;
        e.reset();
        runBlocks (e, l.data(), r.data(), 2, 30000, 400);
        e.reset();
        Vec z (20000, 0.0f), z2 (20000, 0.0f);
        runBlocks (e, z.data(), z2.data(), 2, 20000, 400);
        Vec l2 = l0, r2 = r0;
        e.reset();
        runBlocks (e, l2.data(), r2.data(), 2, 30000, 400);
        testkit::check (testkit::peak (z) <= 0.0 && testkit::peak (z2) <= 0.0 && maxAbsDiff (l, l2) <= 0.0 && maxAbsDiff (r, r2) <= 0.0,
                        "reset -> silence out; same input -> same output", "peak after reset %.1e, repeat diff %.1e", testkit::peak (z), maxAbsDiff (l, l2));
    }
    // channel count mismatches
    {
        FirEngine mono; mono.prepare (fs, 512, 2048, FirMode::linear, 1);
        Vec a = noiseVec (5000, 7), b = noiseVec (5000, 8);
        const Vec a0 = a, b0 = b;
        runBlocks (mono, a.data(), b.data(), 2, 5000, 256);
        FirEngine st; st.prepare (fs, 512, 2048, FirMode::linear, 2);
        Vec c = a0;
        runBlocks (st, c.data(), nullptr, 1, 5000, 256);
        const double errA = maxAbsDiff (a, delayed (a0, mono.latencySamples(), 1.0f)), errC = maxAbsDiff (c, delayed (a0, st.latencySamples(), 1.0f));
        float* none[2] = { nullptr, nullptr };
        mono.process (nullptr, 1, 100); mono.process (none, 2, 100); mono.process (none, 0, 0);
        testkit::check (maxAbsDiff (b, b0) <= 0.0 && errA < 3e-6 && errC < 3e-6, "mono engine leaves channel 2 alone; stereo engine runs on 1 channel",
                        "ch2 untouched %d, mono err %.1e, stereo-on-1 err %.1e", (int) (maxAbsDiff (b, b0) <= 0.0), errA, errC);
    }
    // no allocation in commitTarget / process / reset (every topology, designs queued, fades in flight, resets
    // mid-design, fresh commits)
    {
        long long total = 0;
        for (FirMode mode : { FirMode::linear, FirMode::natural })
            for (int n : { 4096, 65536 })
            {
                FirEngine e; e.prepare (fs, 512, n, mode, 2);
                Vec l = noiseVec (48000, 1), r = noiseVec (48000, 2);
                gAllocs = 0;
                gCounting = true;
                int at = 0;
                for (int topo = 0; topo < 16; ++topo)
                {
                    fillTopology (e, topo & 3, fs, topo);
                    e.editTarget().diagonal = (topo & 4) != 0 && (topo & 3) <= 1;
                    e.commitTarget();
                    runBlocks (e, l.data() + at, r.data() + at, 2, 1500, 77);
                    at += 1500;
                    if (topo == 5 || topo == 11) e.reset();
                    if (topo == 11) { fillTopology (e, 3, fs, 99); e.commitTarget(); }   // fresh commit
                }
                gCounting = false;
                total += gAllocs.load();
            }
        testkit::check (total == 0, "no allocation after prepare (commit, process, reset; N 4096 and 65536)", "%lld allocations", total);
    }
}

//======================================================================================================================
/** CPU % of one core (thread time, best of 3 runs of 2 s) for stereo noise at rms `amp`, 512-sample host blocks.
    Target: L a brickwall-like low cut (deep stop band: kernel bins over a wide dynamic range), R a bell. */
static double quietCpu (FirMode mode, int n, float amp)
{
    const double fs = 48000.0;
    FirEngine e; e.prepare (fs, 512, n, mode, 2);
    auto& t = e.editTarget();
    for (int k = 0; k < e.numBins(); ++k)
    {
        const double f = k * fs / n;
        const double lc = f < 80.0 ? 0.0 : (f > 100.0 ? 1.0 : (f - 80.0) / 20.0);
        t.ll[(size_t) k] = cd (lc, 0.0);
        const cd b = bell (f, 1000, 6, 1);
        t.rr[(size_t) k] = mode == FirMode::linear ? cd (std::abs (b), 0.0) : b;
    }
    t.diagonal = true; t.identicalLR = false;
    e.commitTarget(); e.reset();
    const int len = (int) fs * 2;
    const Vec l0 = noiseVec ((size_t) len, 1, amp), r0 = noiseVec ((size_t) len, 2, amp);
    Vec l = l0, r = r0;
    runBlocks (e, l.data(), r.data(), 2, len, 512);   // warm up (and a full kernel length of quiet history)
    double best = 1e9;
    for (int rep = 0; rep < 3; ++rep)
    {
        l = l0; r = r0;
        best = std::min (best, testkit::timeIt ([&] { runBlocks (e, l.data(), r.data(), 2, len, 512); }));
    }
    return 100.0 * best / 2.0;
}

static void testQuietInput()
{
    std::printf ("\nQuiet input (subnormal floats would slow the FFT / MAC path; no flush-to-zero mode set here)\n");
    const double scale = testkit::cpuGateScale();
    for (FirMode mode : { FirMode::linear, FirMode::natural })
    {
        const double loud = quietCpu (mode, 16384, 0.3f);
        double worst = 0.0;
        char buf[256] = {};
        int at = 0;
        for (float amp : { 1e-14f, 1e-20f, 1e-23f, 1e-26f, 1e-29f, 1e-33f })
        {
            const double c = quietCpu (mode, 16384, amp);
            worst = std::max (worst, c);
            at += std::snprintf (buf + at, sizeof (buf) - (size_t) at, "%.0e: %.2f%%  ", (double) amp, c);
        }
        char what[96]; std::snprintf (what, sizeof (what), "%s 16384 stereo: quiet input costs no more than loud", modeName (mode));
        testkit::check (worst < 2.0 * loud && worst < 3.0 * scale, what, "rms 0.3: %.2f%%, %s(worst x%.2f)", loud, buf, worst / loud);
    }
}

//======================================================================================================================
static double cpuPercent (FirMode mode, int n, bool diagonal, bool identical, int block, double seconds = 20.0, double fs = 48000.0)
{
    FirEngine e; e.prepare (fs, block, n, mode, 2);
    auto& t = e.editTarget();
    fillTarget (e, t.ll, [] (double f) { return bell (f, 1000, 6, 1); }, fs, mode == FirMode::linear);
    fillTarget (e, t.rr, [] (double f) { return bell (f, 3000, -6, 2); }, fs, mode == FirMode::linear);
    for (auto& v : t.lr) v = 0.2;
    for (auto& v : t.rl) v = 0.1;
    t.diagonal = diagonal; t.identicalLR = identical;
    e.commitTarget(); e.reset();
    const int len = (int) (fs * 2.0);
    Vec l = noiseVec ((size_t) len, 1), r = noiseVec ((size_t) len, 2);
    const int reps = (int) std::ceil (seconds / 2.0);
    runBlocks (e, l.data(), r.data(), 2, len, block);   // warm up
    const double cpu = testkit::timeIt ([&] {
        for (int i = 0; i < reps; ++i) runBlocks (e, l.data(), r.data(), 2, len, block);
    });
    return 100.0 * cpu / (reps * 2.0);
}

/** commitTarget() thread time over `reps` commits of changing targets: live (audio running, the design is
    staged) or fresh (after reset: the design runs inside the call, up to kImmediateBudget). The work does not depend
    on the data, so the median over the repetitions is the cost and the maximum includes scheduler noise. */
static void commitTimes (FirMode mode, int n, int topo, bool live, double& median, double& worst)
{
    const double fs = 48000.0;
    FirEngine e; e.prepare (fs, 512, n, mode, 2);
    Vec l = noiseVec (512, 1), r = noiseVec (512, 2);
    const int reps = 15;
    std::vector<double> t;
    for (int i = 0; i < reps + 1; ++i)
    {
        fillTopology (e, topo, fs, i);
        if (live) runBlocks (e, l.data(), r.data(), 2, 512, 512);
        else e.reset();
        const double s = testkit::timeIt ([&] { e.commitTarget(); }) * 1000.0;
        if (i > 0) t.push_back (s);   // the first is a warm-up
    }
    std::sort (t.begin(), t.end());
    median = t[t.size() / 2];
    worst = t.back();
}

/** Thread time of process() calls of one partition each (every call ends on a boundary) while designs of a
    full-matrix target run back to back, against the same calls with nothing to design. The schedule is
    deterministic (call i of every design cycle runs the same steps), so the cost of call i is its median over the
    cycles; `worstDesign` is the largest such cost, `rawWorst` the largest single call (scheduler noise included). */
static void designSlice (FirMode mode, int n, double fs, double& worstDesign, double& rawWorst, double& medianSteady, int& boundaries)
{
    FirEngine e; e.prepare (fs, 512, n, mode, 2);
    const int b = e.partitionSize();
    Vec l = noiseVec ((size_t) b, 1), r = noiseVec ((size_t) b, 2);
    fillTopology (e, 3, fs, 0);
    e.commitTarget();
    for (int i = 0; i < 64; ++i) runBlocks (e, l.data(), r.data(), 2, b, b);   // warm up, design done
    std::vector<double> steady;
    for (int i = 0; i < 400; ++i)
        steady.push_back (testkit::timeIt ([&] { runBlocks (e, l.data(), r.data(), 2, b, b); }) * 1000.0);
    std::sort (steady.begin(), steady.end());
    medianSteady = steady[steady.size() / 2];
    const int cycles = 15;
    std::vector<std::vector<double>> perCall;
    rawWorst = 0.0;
    boundaries = 0;
    for (int c = 1; c <= cycles; ++c)
    {
        fillTopology (e, 3, fs, c);
        e.commitTarget();
        int calls = 0;
        while (e.isTransitioning())
        {
            const double s = testkit::timeIt ([&] { runBlocks (e, l.data(), r.data(), 2, b, b); }) * 1000.0;
            if ((int) perCall.size() <= calls) perCall.emplace_back();
            perCall[(size_t) calls].push_back (s);
            rawWorst = std::max (rawWorst, s);
            ++calls;
        }
        boundaries = std::max (boundaries, calls);
    }
    worstDesign = 0.0;
    for (auto& v : perCall)
    {
        std::sort (v.begin(), v.end());
        worstDesign = std::max (worstDesign, v[v.size() / 2]);
    }
}

static void testCpu()
{
    std::printf ("\nCPU (thread time, 48 kHz stereo, host block 512) and design time\n");
    const double scale = testkit::cpuGateScale();
    const double lin = cpuPercent (FirMode::linear, 16384, true, false, 512);
    testkit::check (lin < 3.0 * scale, "linear 16384, stereo diagonal: < 3 % of one core", "%.3f %% (gate %.1f %%)", lin, 3.0 * scale);
    const double nat = cpuPercent (FirMode::natural, 16384, true, false, 512);
    testkit::check (nat < 3.0 * scale, "natural 16384, stereo diagonal: < 3 % of one core", "%.3f %% (gate %.1f %%)", nat, 3.0 * scale);
    std::printf ("  [info] linear 16384 diag-identical %.3f %%, mid/side %.3f %%, full matrix %.3f %%, host block 64 %.3f %%\n",
                 cpuPercent (FirMode::linear, 16384, true, true, 512, 6.0), cpuPercent (FirMode::linear, 16384, false, true, 512, 6.0),
                 cpuPercent (FirMode::linear, 16384, false, false, 512, 6.0), cpuPercent (FirMode::linear, 16384, true, false, 64, 6.0));
    std::printf ("  [info] linear 2048 diagonal %.3f %%, linear 65536 diagonal %.3f %% (at 96 kHz %.3f %%), natural 8192 diagonal %.3f %%, natural 65536 diagonal %.3f %%\n",
                 cpuPercent (FirMode::linear, 2048, true, false, 512, 6.0), cpuPercent (FirMode::linear, 65536, true, false, 512, 6.0),
                 cpuPercent (FirMode::linear, 65536, true, false, 512, 6.0, 96000.0),
                 cpuPercent (FirMode::natural, 8192, true, false, 512, 6.0), cpuPercent (FirMode::natural, 65536, true, false, 512, 6.0));

    // commit cost: every kernel length the plugin uses, every topology, live and fresh; worst case, not the mean
    {
        const char* topoName[] = { "identical", "diagonal", "mid/side", "full" };
        double worstLive = 0.0, worstFresh = 0.0, rawLive = 0.0, rawFresh = 0.0;
        char wl[96] = "", wf[96] = "";
        for (FirMode mode : { FirMode::linear, FirMode::natural })
            for (int n : { 2048, 8192, 16384, 32768, 65536 })
                for (int topo = 0; topo < 4; ++topo)
                {
                    double median = 0.0, worst = 0.0;
                    commitTimes (mode, n, topo, true, median, worst);
                    rawLive = std::max (rawLive, worst);
                    if (median > worstLive) { worstLive = median; std::snprintf (wl, sizeof (wl), "%s %d %s", modeName (mode), n, topoName[topo]); }
                    commitTimes (mode, n, topo, false, median, worst);
                    rawFresh = std::max (rawFresh, worst);
                    if (median > worstFresh) { worstFresh = median; std::snprintf (wf, sizeof (wf), "%s %d %s", modeName (mode), n, topoName[topo]); }
                }
        testkit::check (worstLive < 2.0 * scale, "commitTarget() with audio running (stages the target): < 2 ms",
                        "worst %.3f ms (%s), largest single call %.3f ms, over N 2048..65536 x 4 topologies x 2 modes", worstLive, wl, rawLive);
        testkit::check (worstFresh < 2.0 * scale, "commitTarget() after prepare / reset (designs up to the bound): < 2 ms",
                        "worst %.3f ms (%s), largest single call %.3f ms", worstFresh, wf, rawFresh);
    }

    // design work per partition boundary while full-matrix designs run back to back (the reviewer's case: N 65536 at
    // 96 kHz, where a 256-sample host buffer lasts 2.67 ms)
    for (FirMode mode : { FirMode::linear, FirMode::natural })
    {
        double worstDesign = 0.0, rawWorst = 0.0, medianSteady = 0.0;
        int boundaries = 0;
        designSlice (mode, 65536, 96000.0, worstDesign, rawWorst, medianSteady, boundaries);
        char what[96]; std::snprintf (what, sizeof (what), "%s 65536 @ 96k, 4 kernels: process() call during a design < 1 ms", modeName (mode));
        testkit::check (worstDesign < 1.0 * scale, what,
                        "worst %.3f ms (steady %.3f ms; largest single call %.3f ms; budget %.0f units/boundary), design + fade %d boundaries = %.1f ms",
                        worstDesign, medianSteady, rawWorst, FirEngine::kDesignBudget, boundaries, 1000.0 * boundaries * 512 / 96000.0);
    }

    // design latency (partition boundaries from a commit to its fade) for the plugin's kernel lengths
    {
        std::printf ("  [info] design time in boundaries (ms) for 1 / 2 / 4 kernels:");
        struct P { const char* name; FirMode mode; int n; double fs; };
        const P ps[] = { { "Natural 48k", FirMode::natural, 8192, 48000.0 }, { "Linear Low 48k", FirMode::linear, 2048, 48000.0 },
                         { "Linear Very High 48k", FirMode::linear, 16384, 48000.0 }, { "Linear Max 48k", FirMode::linear, 32768, 48000.0 },
                         { "Linear Max 96k", FirMode::linear, 65536, 96000.0 } };
        for (const auto& p : ps)
        {
            FirEngine e; e.prepare (p.fs, 512, p.n, p.mode, 2);
            const double ms = 1000.0 * e.partitionSize() / p.fs;
            std::printf ("\n         %-22s N %5d: %d (%.1f) / %d (%.1f) / %d (%.1f)", p.name, p.n, e.designBoundaries (1), ms * e.designBoundaries (1),
                         e.designBoundaries (2), ms * e.designBoundaries (2), e.designBoundaries (4), ms * e.designBoundaries (4));
        }
        std::printf ("\n");
    }
}

int main()
{
    std::printf ("FirEngine\n");
    testFft();
    testConfiguration();
    testIdentity();
    testLinearPhase();
    testNaturalPhase();
    testMatrix();
    testCrossfade();
    testDesignScheduling();
    testBlockInvariance();
    testSafety();
    testQuietInput();
    testCpu();
    return testkit::summary();
}
