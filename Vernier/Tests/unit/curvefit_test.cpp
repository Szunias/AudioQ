// CurveFit.h: the fitter's band model equals FilterDesign's analogResponse; single bands are recovered exactly;
// the spec's accuracy targets (a curve made by 4 known bands matched with RMS error < 0.3 dB using <= 6 bands, on a
// fixed curve and on random ones: 4 bells, shelves + bells, and over the default option ranges - bells Q 0.3 .. 12
// at +-18 dB, shelves at the ends, one shelf, shelf corners anywhere - and two curves whose shelf a greedy start
// misses; a pink-to-white tilt matched within 0.75 dB RMS, from the analytic spectra and from real pink and white
// noise through the SpectrumAnalyzer); readable fits (the total gain of a fit stays close to the known bands'; no
// twin bands in sketches with steps); the limits (maxBands with no write past the count, gain limit, Q range,
// shelf Q, shelves off, frequency range, Nyquist, unknown sample rates); the tolerance; input order and dense
// grids; fit time (12 bands on 256 points under 50 ms of thread CPU, scaled); matchTarget (exact difference,
// local-linear fractional-octave smoothing against a brute-force reference, slopes kept at the ends, amount, limit
// and level alignment holding together, missing values, descending / shuffled / invalid frequencies); NaN / inf /
// null safety; determinism; no allocation; stack use. Every check prints the measured value.
#include "TestKit.h"
#include "../../Source/dsp/CurveFit.h"
#include "../../Source/dsp/Analyzer.h"   // the end-to-end EQ match check

#include <algorithm>
#include <array>
#include <atomic>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <new>
#include <vector>

#if defined (__unix__) || defined (__APPLE__)
 #include <pthread.h>
 #define CURVEFIT_TEST_STACK 1
#else
 #define CURVEFIT_TEST_STACK 0
#endif

using namespace vernier::dsp;

//======================================================================================================================
// allocation counter (fitCurve and matchTarget must not allocate)
static std::atomic<long long> gAllocs { 0 };
static std::atomic<bool> gCounting { false };

// malloc / free through opaque pointers so the compiler does not pair the inlined free() with this operator new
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
namespace
{
using Rng = std::mt19937;
using Bands = std::vector<BandSpec>;

BandSpec band (Shape shape, double freq, double gainDb, double q)
{
    BandSpec b;
    b.shape = shape; b.freq = freq; b.gainDb = gainDb; b.q = q; b.slope = Slope::db12;
    return b;
}

/** n points log-spaced over lo .. hi: the geometric centres of n equal log cells (the registry / EQ Match grid for
    20 Hz .. 20 kHz, 256 points). */
std::vector<double> logGrid (int n = 256, double lo = 20.0, double hi = 20000.0)
{
    std::vector<double> f ((size_t) n);
    for (int i = 0; i < n; ++i) f[(size_t) i] = lo * std::pow (hi / lo, (i + 0.5) / n);
    return f;
}

/** The curve a set of bands draws (dB), from the public analogResponse (independent of the fitter's evaluation). */
double curveDb (const BandSpec* b, int n, double f)
{
    double d = 0.0;
    for (int k = 0; k < n; ++k) d += 20.0 * std::log10 (std::max (1.0e-300, std::abs (analogResponse (b[k], f))));
    return d;
}

std::vector<double> curve (const BandSpec* b, int n, const std::vector<double>& f)
{
    std::vector<double> t (f.size());
    for (size_t i = 0; i < f.size(); ++i) t[i] = curveDb (b, n, f[i]);
    return t;
}

struct FitError { double rms = 0.0, max = 0.0; };

FitError fitError (const std::vector<double>& f, const std::vector<double>& t, const BandSpec* b, int n)
{
    FitError e;
    for (size_t i = 0; i < f.size(); ++i)
    {
        const double d = t[i] - curveDb (b, n, f[i]);
        e.rms += d * d;
        e.max = std::max (e.max, std::abs (d));
    }
    e.rms = std::sqrt (e.rms / (double) f.size());
    return e;
}

struct Fit
{
    std::array<BandSpec, 32> b {};
    int n = 0;
    FitError err;
};

Fit fit (const std::vector<double>& f, const std::vector<double>& t, const FitOptions& o, double fs = 48000.0)
{
    Fit r;
    r.n = fitCurve (f.data(), t.data(), (int) f.size(), fs, o, r.b.data());
    r.err = fitError (f, t, r.b.data(), r.n);
    return r;
}

double sumAbsGain (const BandSpec* b, int n)
{
    double s = 0.0;
    for (int k = 0; k < n; ++k) s += std::abs (b[k].gainDb);
    return s;
}

/** The RMS residual of fit r plus the best single extra bell with Q in qLo .. qHi (centred on every other grid
    point, 7 Q values): its gain set by least squares on the residual (a bell's dB response is close to
    proportional to its gain) and tried at 0.85x and 1.15x of that, within +-maxGain. A fitter that stops adding
    bands before maxBands should leave nothing that one more band fits. */
double rmsWithBestExtraBell (const std::vector<double>& f, const std::vector<double>& t, const Fit& r, double qLo, double qHi,
                             double maxGain)
{
    const size_t n = f.size();
    const auto c = curve (r.b.data(), r.n, f);
    std::vector<double> res (n);
    double best = 0.0;
    for (size_t i = 0; i < n; ++i) { res[i] = t[i] - c[i]; best += res[i] * res[i]; }
    for (size_t fi = 0; fi < n; fi += 2)
        for (int qi = 0; qi < 7; ++qi)
        {
            BandSpec b = band (Shape::bell, f[fi], 6.0, qLo * std::pow (qHi / qLo, qi / 6.0));
            auto s = curve (&b, 1, f);
            double rs = 0.0, ss = 0.0;
            for (size_t i = 0; i < n; ++i) { rs += res[i] * s[i]; ss += s[i] * s[i]; }
            const double gLs = 6.0 * rs / ss;
            for (double k : { 0.85, 1.0, 1.15 })
            {
                b.gainDb = std::min (maxGain, std::max (-maxGain, k * gLs));
                s = curve (&b, 1, f);
                double e = 0.0;
                for (size_t i = 0; i < n; ++i) e += (res[i] - s[i]) * (res[i] - s[i]);
                best = std::min (best, e);
            }
        }
    return std::sqrt (best / (double) n);
}

/** Field by field (BandSpec has padding, so no memcmp of whole structs), doubles bit for bit. */
bool sameBand (const BandSpec& a, const BandSpec& b)
{
    return a.shape == b.shape && a.slope == b.slope && std::memcmp (&a.freq, &b.freq, sizeof (double)) == 0
        && std::memcmp (&a.gainDb, &b.gainDb, sizeof (double)) == 0 && std::memcmp (&a.q, &b.q, sizeof (double)) == 0;
}

bool sortedByFreq (const Fit& r)
{
    for (int k = 1; k < r.n; ++k) if (r.b[(size_t) k].freq < r.b[(size_t) k - 1].freq) return false;
    return true;
}

double logUniform (Rng& rng, double lo, double hi) { testkit::UniformReal<double> u (0.0, 1.0); return lo * std::pow (hi / lo, u (rng)); }
double uniform (Rng& rng, double lo, double hi) { testkit::UniformReal<double> u (lo, hi); return u (rng); }

/** A random band: Q (log or linear), gain and frequency (log) drawn in that order, one statement each (function
    arguments are unsequenced, so drawing them inside one call would make the test data depend on the compiler). */
BandSpec randomBand (Rng& rng, Shape s, double fLo, double fHi, double gMax, double qLo, double qHi, bool logQ)
{
    const double q = logQ ? logUniform (rng, qLo, qHi) : uniform (rng, qLo, qHi);
    const double g = uniform (rng, -gMax, gMax);
    const double fr = logUniform (rng, fLo, fHi);
    return band (s, fr, g, q);
}

Bands randomBells (Rng& rng, int n, double fLo, double fHi, double gMax, double qLo, double qHi)
{
    Bands b ((size_t) n);
    for (auto& x : b) x = randomBand (rng, Shape::bell, fLo, fHi, gMax, qLo, qHi, true);
    return b;
}

//======================================================================================================================
void testEvaluation()
{
    std::printf ("Band model\n");
    // the fitter's evaluation (prototype built once per band, |H|^2 per section) against 20 log10 |analogResponse|
    Rng rng (1);
    const auto f = logGrid (512, 10.0, 24000.0);
    cfit::Work w;
    w.m = (int) f.size();
    for (int i = 0; i < w.m; ++i) w.f[(size_t) i] = f[(size_t) i];
    std::vector<double> out (f.size());
    double worst = 0.0;
    int count = 0;
    for (int trial = 0; trial < 600; ++trial)
    {
        const int kind = trial % 3;
        const std::array<double, 3> p { std::log2 (logUniform (rng, 10.0, 30000.0)), uniform (rng, -30.0, 30.0), std::log (logUniform (rng, 0.025, 40.0)) };
        w.eval (kind, p, 0, w.m, out.data());
        const BandSpec s = cfit::toSpec (kind, p);
        for (size_t i = 0; i < f.size(); ++i)
        {
            const double ref = 20.0 * std::log10 (std::max (1.0e-15, std::abs (analogResponse (s, f[i]))));
            worst = std::max (worst, std::abs (out[i] - ref));
            ++count;
        }
    }
    testkit::check (worst < 1.0e-9, "fitter's band model = 20 log10 |analogResponse| (bell, shelves)", "worst %.2e dB over %d points", worst, count);
}

void testSingleBand()
{
    std::printf ("Single bands\n");
    const auto f = logGrid();
    FitOptions o;
    o.maxBands = 3;
    o.toleranceDb = 0.01;
    const BandSpec cases[] = { band (Shape::bell, 1000.0, 6.0, 2.0), band (Shape::bell, 120.0, -9.0, 0.7), band (Shape::bell, 7000.0, 4.0, 8.0),
                               band (Shape::lowShelf, 150.0, -8.0, 0.7071), band (Shape::highShelf, 6000.0, 5.0, 0.6) };
    const char* names[] = { "bell 1 kHz +6 Q 2", "bell 120 Hz -9 Q 0.7", "bell 7 kHz +4 Q 8", "low shelf 150 Hz -8 Q 0.71", "high shelf 6 kHz +5 Q 0.6" };
    for (int c = 0; c < 5; ++c)
    {
        const auto t = curve (&cases[c], 1, f);
        const Fit r = fit (f, t, o);
        const BandSpec& b = r.b[0];
        const double eF = r.n > 0 ? std::abs (std::log (b.freq / cases[c].freq)) : 1.0, eG = r.n > 0 ? std::abs (b.gainDb - cases[c].gainDb) : 99.0;
        const double eQ = r.n > 0 ? std::abs (std::log (b.q / cases[c].q)) : 1.0;
        const bool ok = r.n == 1 && b.shape == cases[c].shape && eF < 0.01 && eG < 0.1 && eQ < 0.05 && r.err.rms < 0.02;
        char what[96];
        std::snprintf (what, sizeof (what), "recovered alone: %s", names[c]);
        testkit::check (ok, what, "%d band, f %.1f Hz (%.2f %%), %+.3f dB, Q %.3f; rms %.4f dB", r.n, b.freq, 100.0 * eF, b.gainDb, b.q, r.err.rms);
    }
}

void testFourBands()
{
    std::printf ("Four known bands (spec: RMS < 0.3 dB with <= 6 bands)\n");
    const auto f = logGrid();
    FitOptions o;
    o.maxBands = 6;
    o.toleranceDb = 0.1;   // the fitter stops adding bands once below the tolerance: set it under the 0.3 dB target

    {
        const BandSpec k[] = { band (Shape::bell, 80.0, 5.0, 0.8), band (Shape::bell, 400.0, -6.0, 2.0), band (Shape::bell, 2500.0, 4.0, 1.2), band (Shape::bell, 9000.0, -3.0, 0.7) };
        const auto t = curve (k, 4, f);
        const Fit r = fit (f, t, o);
        testkit::check (r.err.rms < 0.3 && r.n <= 6, "fixed curve (80 Hz +5, 400 Hz -6, 2.5 kHz +4, 9 kHz -3)", "rms %.4f dB, max %.3f dB, %d bands", r.err.rms, r.err.max, r.n);
        FitOptions d;
        d.maxBands = 6;
        const Fit rd = fit (f, t, d);
        testkit::check (rd.err.rms < d.toleranceDb && rd.n <= 6, "same curve, default tolerance 0.5 dB: stops below it", "rms %.4f dB, %d bands", rd.err.rms, rd.n);
    }

    for (int withShelves = 0; withShelves < 2; ++withShelves)
    {
        Rng rng (withShelves != 0 ? 23 : 7);
        const int trials = withShelves != 0 ? 100 : 200;
        double worst = 0.0, worstRatio = 0.0, meanRms = 0.0, meanBands = 0.0;
        int maxN = 0, exact4 = 0, unsorted = 0;
        for (int trial = 0; trial < trials; ++trial)
        {
            Bands k = randomBells (rng, 4, 40.0, 16000.0, 12.0, 0.5, 4.0);
            if (withShelves != 0)
            {
                k[0] = randomBand (rng, Shape::lowShelf, 40.0, 400.0, 10.0, 0.5, 0.9, false);
                k[3] = randomBand (rng, Shape::highShelf, 2000.0, 16000.0, 10.0, 0.5, 0.9, false);
                k[1].freq = logUniform (rng, 100.0, 8000.0);
                k[2].freq = logUniform (rng, 100.0, 8000.0);
            }
            const auto t = curve (k.data(), 4, f);
            const Fit r = fit (f, t, o);
            worst = std::max (worst, r.err.rms);
            meanRms += r.err.rms / trials;
            meanBands += (double) r.n / trials;
            maxN = std::max (maxN, r.n);
            exact4 += r.n <= 4 ? 1 : 0;
            unsorted += sortedByFreq (r) ? 0 : 1;
            worstRatio = std::max (worstRatio, sumAbsGain (r.b.data(), r.n) / std::max (1.0, sumAbsGain (k.data(), 4)));
        }
        const char* what = withShelves != 0 ? "100 random curves: low shelf + 2 bells + high shelf" : "200 random curves: 4 bells (40 Hz .. 16 kHz, +-12 dB, Q 0.5 .. 4)";
        testkit::check (worst < 0.3 && maxN <= 6, what, "worst rms %.4f dB (mean %.4f), bands mean %.2f max %d, <= 4 bands in %d", worst, meanRms, meanBands, maxN, exact4);
        testkit::check (worstRatio < 1.3, withShelves != 0 ? "  readable: total |gain| <= 1.3 x the known bands' (shelves)" : "  readable: total |gain| <= 1.3 x the known bands'",
                        "worst ratio %.3f", worstRatio);
        testkit::check (unsorted == 0, "  bands sorted by frequency", "%d unsorted fits", unsorted);
    }

    // the default option ranges (bells Q 0.3 .. 12 at +-18 dB, shelves Q 0.4 .. 1 at +-18 dB): wider than the
    // families above, where a greedy start can miss a shelf (hidden by a bell near its corner or at the end)
    struct Family { const char* name; unsigned seed; Bands (*make) (Rng&); };
    const Family families[] = {
        { "300 random curves: 4 bells (Q 0.3 .. 12, +-18 dB)", 101, [] (Rng& rng) { return randomBells (rng, 4, 40.0, 16000.0, 18.0, 0.3, 12.0); } },
        { "300 random curves: low shelf 40 Hz .. 1 kHz + 2 bells + high shelf 1 .. 16 kHz", 102, [] (Rng& rng) {
              Bands k = randomBells (rng, 4, 40.0, 16000.0, 18.0, 0.3, 12.0);
              k[0] = randomBand (rng, Shape::lowShelf, 40.0, 1000.0, 18.0, 0.4, 1.0, false);
              k[3] = randomBand (rng, Shape::highShelf, 1000.0, 16000.0, 18.0, 0.4, 1.0, false);
              return k; } },
        { "300 random curves: one shelf (at its end) + 3 bells", 103, [] (Rng& rng) {
              Bands k = randomBells (rng, 4, 40.0, 16000.0, 18.0, 0.3, 12.0);
              const bool high = uniform (rng, 0.0, 1.0) < 0.5;
              k[0] = high ? randomBand (rng, Shape::highShelf, 1000.0, 16000.0, 18.0, 0.4, 1.0, false)
                          : randomBand (rng, Shape::lowShelf, 40.0, 1000.0, 18.0, 0.4, 1.0, false);
              return k; } },
        // beyond the model (shelves at the ends): corners anywhere, so a low shelf at 8 kHz or a high shelf at 60 Hz,
        // and inverted pairs (the low corner above the high one: a broad bump or dip on an offset, which the fit
        // builds from other bands). Measured with a bound on the misses: at most 1 %, none at 0.5 dB.
        { "300 random curves beyond the model (<= 1 % misses): shelf corners anywhere, low below high", 104, [] (Rng& rng) {
              Bands k = randomBells (rng, 4, 40.0, 16000.0, 18.0, 0.3, 12.0);
              k[0] = randomBand (rng, Shape::lowShelf, 40.0, 16000.0, 18.0, 0.4, 1.0, false);
              k[3] = randomBand (rng, Shape::highShelf, 40.0, 16000.0, 18.0, 0.4, 1.0, false);
              if (k[0].freq > k[3].freq) std::swap (k[0].freq, k[3].freq);
              return k; } },
        { "300 random curves beyond the model (<= 1 % misses): inverted shelves (low corner above high)", 105, [] (Rng& rng) {
              Bands k = randomBells (rng, 4, 40.0, 16000.0, 18.0, 0.3, 12.0);
              k[0] = randomBand (rng, Shape::lowShelf, 40.0, 16000.0, 18.0, 0.4, 1.0, false);
              k[3] = randomBand (rng, Shape::highShelf, 40.0, 16000.0, 18.0, 0.4, 1.0, false);
              if (k[0].freq < k[3].freq) std::swap (k[0].freq, k[3].freq);
              return k; } },
    };
    for (const auto& fam : families)
    {
        Rng rng (fam.seed);
        const int trials = 300;
        const bool inModel = fam.seed < 104;
        double worst = 0.0, meanRms = 0.0, meanBands = 0.0;
        int maxN = 0, fails = 0;
        for (int trial = 0; trial < trials; ++trial)
        {
            const Bands k = fam.make (rng);
            const auto t = curve (k.data(), 4, f);
            const Fit r = fit (f, t, o);
            worst = std::max (worst, r.err.rms);
            meanRms += r.err.rms / trials;
            meanBands += (double) r.n / trials;
            maxN = std::max (maxN, r.n);
            fails += r.err.rms < 0.3 && r.n <= 6 ? 0 : 1;
        }
        // in the model: no miss; beyond it: at most 1 % of the fits at or above 0.3 dB, none at 0.5 dB
        testkit::check (inModel ? fails == 0 : (fails <= trials / 100 && worst < 0.5 && maxN <= 6), fam.name,
                        "worst rms %.4f dB (mean %.4f), bands mean %.2f max %d, %d fits >= 0.3 dB", worst, meanRms, meanBands, maxN, fails);
    }

    // two curves whose shelf the greedy start misses (found by review): a high shelf at 714 Hz under a -16 dB bell
    // at 13 kHz (the edge holds a third of the plateau: a Q 0.3 bell took the shelf's place, 0.48 dB), and a low
    // shelf at 312 Hz hidden by boosts at 56 and 156 Hz (it landed at 53 Hz, 0.30 dB)
    {
        const BandSpec cases[][4] = {
            { band (Shape::highShelf, 714.0, 12.2, 0.77), band (Shape::lowShelf, 45.0, -6.3, 0.75), band (Shape::bell, 13082.0, -15.9, 1.48), band (Shape::bell, 202.0, 5.0, 9.8) },
            { band (Shape::lowShelf, 312.0, -12.3, 0.95), band (Shape::highShelf, 6385.0, -14.4, 0.66), band (Shape::bell, 56.0, 10.0, 1.3), band (Shape::bell, 156.0, 8.6, 2.19) } };
        const char* names[] = { "high shelf 714 Hz under a -16 dB bell at 13 kHz", "low shelf 312 Hz hidden by boosts at 56 / 156 Hz" };
        for (int c = 0; c < 2; ++c)
        {
            const auto t = curve (cases[c], 4, f);
            const Fit r = fit (f, t, o);
            double shelfF = 0.0;
            for (int b = 0; b < r.n; ++b)
                if (r.b[(size_t) b].shape == cases[c][0].shape) shelfF = r.b[(size_t) b].freq;
            char what[96];
            std::snprintf (what, sizeof (what), "  %s", names[c]);
            testkit::check (r.err.rms < 0.3 && r.n <= 6 && std::abs (std::log2 (shelfF / cases[c][0].freq)) < 0.25, what,
                            "rms %.4f dB, %d bands, the shelf at %.0f Hz", r.err.rms, r.n, shelfF);
        }
    }
}

/** Twins in a fit: two bands of one kind centred within 0.01 octave with Qs within a factor 1.3 (one band on the
    display); `composite` counts the same-centre pairs of clearly different Q (a narrow tip on a wide bell). */
int twins (const Fit& r, int* composite = nullptr)
{
    int n = 0;
    for (int a = 0; a < r.n; ++a)
        for (int b = a + 1; b < r.n; ++b)
        {
            const BandSpec& x = r.b[(size_t) a];
            const BandSpec& y = r.b[(size_t) b];
            if (x.shape != y.shape || std::abs (std::log2 (x.freq / y.freq)) > 0.01) continue;
            if (std::abs (std::log (x.q / y.q)) <= std::log (1.3)) ++n;
            else if (composite != nullptr) ++*composite;
        }
    return n;
}

void testSketchTwins()
{
    std::printf ("Readable sketches (steps): no twin bands\n");
    // Sketch targets have steps where the drawn stretch meets the curve. A fit used to keep two bells at the same
    // frequency and Q there (stacked at the Q bound for a narrower peak), each pair doing one band's job.
    {
        const auto f = logGrid();
        std::vector<double> t (f.size());
        for (size_t i = 0; i < f.size(); ++i) t[i] = f[i] > 2000.0 && f[i] < 3000.0 ? -15.0 : 0.0;
        const Fit r = fit (f, t, FitOptions {});
        testkit::check (twins (r) == 0, "a -15 dB notch with steep walls at 2 .. 3 kHz (default options)", "%d twins; %d bands, rms %.3f dB", twins (r), r.n, r.err.rms);
    }
    // targets the way the editor's sketch builds them: a flat curve with a drawn piecewise-linear stretch replacing
    // it (steps at both ends; its grid, maxBands 12, maxGain 24), and 1 .. 3 drawn rectangles (default options)
    std::vector<double> f (256);
    for (size_t i = 0; i < f.size(); ++i) f[i] = 20.0 * std::pow (1000.0, (double) i / 255.0);
    for (int family = 0; family < 2; ++family)
    {
        Rng rng (family == 0 ? 4242 : 77);
        const int trials = 150;
        int nTwins = 0, composite = 0;
        double meanBands = 0.0, meanRms = 0.0;
        for (int trial = 0; trial < trials; ++trial)
        {
            std::vector<double> t (f.size(), 0.0);
            FitOptions o;
            if (family == 0)
            {
                o.maxBands = 12;
                o.maxGainDb = 24.0;
                const double x0 = std::log2 (20.0) + uniform (rng, 0.0, 9.0);
                const double width = uniform (rng, 0.5, 4.5);
                const int np = 3 + (int) uniform (rng, 0.0, 6.0);
                std::vector<double> px ((size_t) np), py ((size_t) np);
                double y = uniform (rng, -12.0, 12.0);
                for (int k = 0; k < np; ++k)
                {
                    px[(size_t) k] = x0 + width * k / (np - 1);
                    py[(size_t) k] = y;
                    y = std::min (18.0, std::max (-18.0, y + uniform (rng, -6.0, 6.0)));
                }
                for (size_t i = 0; i < f.size(); ++i)
                {
                    const double x = std::log2 (f[i]);
                    if (x < px.front() || x > px.back()) continue;
                    int k = 0;
                    while (k < np - 2 && px[(size_t) k + 1] < x) ++k;
                    t[i] = py[(size_t) k] + (x - px[(size_t) k]) / (px[(size_t) k + 1] - px[(size_t) k]) * (py[(size_t) k + 1] - py[(size_t) k]);
                }
            }
            else
            {
                const int nr = 1 + (int) uniform (rng, 0.0, 3.0);
                for (int k = 0; k < nr; ++k)
                {
                    const double c = uniform (rng, -5.0, 4.0), width = uniform (rng, 0.2, 2.0);
                    const double sign = uniform (rng, 0.0, 1.0) < 0.5 ? -1.0 : 1.0;
                    const double g = sign * uniform (rng, 6.0, 18.0);
                    for (size_t i = 0; i < f.size(); ++i) if (std::abs (std::log2 (f[i] / 1000.0) - c) < 0.5 * width) t[i] += g;
                }
            }
            const Fit r = fit (f, t, o);
            nTwins += twins (r, &composite);
            meanBands += (double) r.n / trials;
            meanRms += r.err.rms / trials;
        }
        testkit::check (nTwins == 0, family == 0 ? "150 sketched stretches (steps at both ends)" : "150 sketched rectangles (1 .. 3)",
                        "%d twins (same-centre pairs of clearly different Q: %d); bands mean %.2f, rms mean %.3f dB", nTwins, composite, meanBands, meanRms);
    }
    {
        // the merge must not cost a fit that uses many bands (tolerance 0): each merge is bounded by the RMS it starts
        // from, absolute and relative. Merges bounded by an absolute step alone compounded on this target: 24 bands at
        // 0.033 dB became 18 bands at 0.092 dB (three merges of +0.006, +0.000 and +0.049 dB).
        const auto g = logGrid();
        Rng rng (3);
        const Bands rich = randomBells (rng, 16, 25.0, 18000.0, 15.0, 0.4, 10.0);
        const auto t = curve (rich.data(), (int) rich.size(), g);
        char text[128] = {};
        int len = 0;
        bool ok = true;
        for (int mb : { 18, 24 })
        {
            FitOptions o;
            o.maxBands = mb;
            o.toleranceDb = 0.0;
            const Fit r = fit (g, t, o);
            ok = ok && r.err.rms < 0.05;
            len += std::snprintf (text + len, sizeof (text) - (size_t) len, "maxBands %d: %d bands, rms %.4f dB, %d twins kept; ", mb, r.n, r.err.rms, twins (r));
        }
        testkit::check (ok, "16 bells, tolerance 0: twin merges do not compound (rms < 0.05 dB)", "%s", text);
    }
}

/** Paul Kellet's refined pink noise filter (+-0.05 dB of -3 dB/oct above 9.2 Hz at 44.1 kHz). */
struct Pink
{
    double b0 = 0, b1 = 0, b2 = 0, b3 = 0, b4 = 0, b5 = 0, b6 = 0;
    double operator() (double white)
    {
        b0 = 0.99886 * b0 + white * 0.0555179;
        b1 = 0.99332 * b1 + white * 0.0750759;
        b2 = 0.96900 * b2 + white * 0.1538520;
        b3 = 0.86650 * b3 + white * 0.3104856;
        b4 = 0.55000 * b4 + white * 0.5329522;
        b5 = -0.7616 * b5 - white * 0.0168980;
        const double out = b0 + b1 + b2 + b3 + b4 + b5 + b6 + white * 0.5362;
        b6 = white * 0.115926;
        return out;
    }
};

void testPinkToWhite()
{
    std::printf ("Pink-to-white tilt (spec: within 0.75 dB RMS)\n");
    const auto f = logGrid();
    const int n = (int) f.size();
    // the ideal EQ: white - pink = +10 log10 (2) dB per octave
    const double slope = 10.0 * std::log10 (2.0);
    {
        std::vector<float> pink ((size_t) n), white ((size_t) n);
        for (int i = 0; i < n; ++i) { pink[(size_t) i] = (float) (-40.0 - slope * std::log2 (f[(size_t) i] / 1000.0)); white[(size_t) i] = -40.0f; }
        std::vector<double> t ((size_t) n);
        matchTarget (f.data(), pink.data(), white.data(), n, 1.0 / 3.0, 1.0, 18.0, t.data());
        const Fit r = fit (f, t, FitOptions {});
        testkit::check (r.err.rms < 0.75, "analytic spectra, 1/3 oct, default options", "target %+.2f .. %+.2f dB; rms %.3f dB, max %.3f dB, %d bands",
                        t.front(), t.back(), r.err.rms, r.err.max, r.n);
    }
    {
        // real noise through the analyser, averaged like EQ Match learns (dB frames at 60 Hz)
        const double fs = 44100.0;
        SpectrumAnalyzer aw, ap;
        aw.prepare (fs, 13);
        ap.prepare (fs, 13);
        AnalyzerSettings s;
        s.smoothingOct = 1.0 / 6.0;
        aw.setSettings (s);
        ap.setSettings (s);
        Rng rng (5);
        testkit::Normal<double> nd (0.0, 1.0);
        Pink pinkFilter;
        const int block = 735;   // 1/60 s
        std::vector<float> bw ((size_t) block), bp ((size_t) block), rw ((size_t) n), rp ((size_t) n);
        std::vector<double> sw ((size_t) n, 0.0), sp ((size_t) n, 0.0);
        int frames = 0;
        for (int b = 0; b < 60 * 30; ++b)   // 30 s
        {
            for (int i = 0; i < block; ++i)
            {
                const double x = nd (rng);
                bw[(size_t) i] = (float) (0.1 * x);
                bp[(size_t) i] = (float) (0.1 * pinkFilter (x));
            }
            aw.push (bw.data(), block);
            ap.push (bp.data(), block);
            aw.update (1.0 / 60.0);
            ap.update (1.0 / 60.0);
            if (b < 60) continue;   // the first second fills the analysers
            aw.renderRaw (f.data(), n, rw.data());
            ap.renderRaw (f.data(), n, rp.data());
            for (int i = 0; i < n; ++i) { sw[(size_t) i] += rw[(size_t) i]; sp[(size_t) i] += rp[(size_t) i]; }
            ++frames;
        }
        std::vector<float> cur ((size_t) n), ref ((size_t) n);
        for (int i = 0; i < n; ++i) { cur[(size_t) i] = (float) (sp[(size_t) i] / frames); ref[(size_t) i] = (float) (sw[(size_t) i] / frames); }
        std::vector<double> t ((size_t) n);
        matchTarget (f.data(), cur.data(), ref.data(), n, 1.0 / 3.0, 1.0, 18.0, t.data());
        const Fit r = fit (f, t, FitOptions {});
        // the fitted EQ against the ideal +3.01 dB/oct line (aligned the way matchTarget aligns)
        double mean = 0.0, cnt = 0.0, eLine = 0.0;
        for (int i = 0; i < n; ++i)
            if (f[(size_t) i] >= 200.0 && f[(size_t) i] <= 5000.0) { mean += slope * std::log2 (f[(size_t) i] / 1000.0); cnt += 1.0; }
        mean /= cnt;
        for (int i = 0; i < n; ++i)
        {
            const double d = curveDb (r.b.data(), r.n, f[(size_t) i]) - (slope * std::log2 (f[(size_t) i] / 1000.0) - mean);
            eLine += d * d;
        }
        eLine = std::sqrt (eLine / n);
        testkit::check (r.err.rms < 0.75, "real pink / white noise via SpectrumAnalyzer (29 s, 1/3 oct)", "rms %.3f dB vs target, max %.3f dB, %d bands", r.err.rms, r.err.max, r.n);
        testkit::check (eLine < 1.0, "  the fitted EQ is the +3.01 dB/oct line", "rms %.3f dB from the ideal line", eLine);
    }
}

void testLimits()
{
    std::printf ("Limits\n");
    const auto f = logGrid();
    Rng rng (3);
    const Bands rich = randomBells (rng, 16, 25.0, 18000.0, 15.0, 0.4, 10.0);
    const auto tRich = curve (rich.data(), (int) rich.size(), f);
    const int n = (int) f.size();

    {
        // maxBands: the count never exceeds min (maxBands, 24) and nothing is written past it
        const int asked[] = { -3, 0, 1, 2, 5, 12, 24, 40 };
        bool ok = true;
        char text[160] = {};
        int len = 0;
        for (int a : asked)
        {
            FitOptions o;
            o.maxBands = a;
            o.toleranceDb = 0.0;
            std::array<BandSpec, 40> out {};
            for (auto& b : out) b.freq = -1.0;   // sentinel
            const int c = fitCurve (f.data(), tRich.data(), n, 48000.0, o, out.data());
            const int cap = std::min (24, std::max (0, a));
            bool untouched = true;
            for (size_t k = (size_t) std::max (0, c); k < out.size(); ++k) untouched = untouched && same (out[k].freq, -1.0);
            ok = ok && c >= 0 && c <= cap && untouched;
            len += std::snprintf (text + len, sizeof (text) - (size_t) len, "%d->%d ", a, c);
        }
        testkit::check (ok, "maxBands respected (no write past the count)", "%s", text);
    }
    {
        // gain limit (a +-20 dB target fitted with |gain| <= 6, and a +40 dB target with the 30 dB ceiling)
        const BandSpec big[] = { band (Shape::bell, 300.0, 20.0, 1.0), band (Shape::bell, 3000.0, -20.0, 2.0) };
        const auto t = curve (big, 2, f);
        FitOptions o;
        o.maxGainDb = 6.0;
        const Fit r = fit (f, t, o);
        double g = 0.0;
        for (int k = 0; k < r.n; ++k) g = std::max (g, std::abs (r.b[(size_t) k].gainDb));
        testkit::check (r.n > 0 && g <= 6.0, "gain limit: +-20 dB target, maxGainDb 6", "max |gain| %.4f dB over %d bands", g, r.n);
        std::vector<double> t40 ((size_t) n);
        for (int i = 0; i < n; ++i) t40[(size_t) i] = 40.0 * std::exp (-std::pow (std::log2 (f[(size_t) i] / 1000.0), 2.0));
        FitOptions o2;
        o2.maxGainDb = 50.0;
        const Fit r2 = fit (f, t40, o2);
        double g2 = 0.0;
        for (int k = 0; k < r2.n; ++k) g2 = std::max (g2, std::abs (r2.b[(size_t) k].gainDb));
        testkit::check (r2.n > 0 && g2 <= 30.0, "gain limit: maxGainDb 50 is clamped to the 30 dB parameter range", "max |gain| %.4f dB", g2);
    }
    {
        // Q range: bells within [minQ, maxQ], shelves within [minQ, max (minQ, min (maxQ, 1))]; swapped limits; and
        // a range too narrow for the target (16 bells, Q 0.4 .. 10) still fits what it can
        const double ranges[][2] = { { 0.3, 12.0 }, { 1.5, 3.0 }, { 0.1, 0.5 }, { 0.1, 1.0 }, { 3.0, 1.5 } };
        for (const auto& rg : ranges)
        {
            FitOptions o;
            o.minQ = rg[0];
            o.maxQ = rg[1];
            o.toleranceDb = 0.05;
            const Fit r = fit (f, tRich, o);
            const double lo = std::min (rg[0], rg[1]), hi = std::max (rg[0], rg[1]);
            double bq0 = 1e9, bq1 = 0.0, sq0 = 1e9, sq1 = 0.0;
            bool ok = r.n > 0;
            for (int k = 0; k < r.n; ++k)
            {
                const BandSpec& b = r.b[(size_t) k];
                if (b.shape == Shape::bell) { bq0 = std::min (bq0, b.q); bq1 = std::max (bq1, b.q); ok = ok && b.q >= lo * (1 - 1e-12) && b.q <= hi * (1 + 1e-12); }
                else { sq0 = std::min (sq0, b.q); sq1 = std::max (sq1, b.q); ok = ok && b.q >= lo * (1 - 1e-12) && b.q <= std::max (lo, std::min (hi, kFitShelfMaxQ)) * (1 + 1e-12); }
            }
            // stopping before maxBands (a Q range too narrow for the target's features) must leave nothing that
            // one more band within the range fits: at most 5 % lower RMS from the best extra bell
            const double extra = r.n < o.maxBands ? rmsWithBestExtraBell (f, tRich, r, lo, hi, o.maxGainDb) : r.err.rms;
            ok = ok && extra > 0.95 * r.err.rms;
            char what[96], stop[64];
            std::snprintf (what, sizeof (what), "Q range: minQ %.1f maxQ %.1f", rg[0], rg[1]);
            if (r.n < o.maxBands) std::snprintf (stop, sizeof (stop), "; one more bell: -%.1f %%", 100.0 * (1.0 - extra / r.err.rms));
            else std::snprintf (stop, sizeof (stop), "; maxBands reached");
            testkit::check (ok, what, "bells Q %.3f .. %.3f, shelves Q %.3f .. %.3f (%d bands, rms %.3f dB%s)", bq1 > 0 ? bq0 : 0.0, bq1,
                            sq1 > 0 ? sq0 : 0.0, sq1, r.n, r.err.rms, stop);
        }
    }
    {
        // shelf Q is capped at kFitShelfMaxQ: a resonant shelf (Q 2, overshoot) is fitted by a Q <= 1 shelf and a bell
        const BandSpec k[] = { band (Shape::highShelf, 3000.0, 8.0, 2.0) };
        const auto t = curve (k, 1, f);
        FitOptions o;
        o.toleranceDb = 0.05;
        const Fit r = fit (f, t, o);
        double sq = 0.0;
        int shelves = 0;
        for (int b = 0; b < r.n; ++b)
            if (r.b[(size_t) b].shape != Shape::bell) { sq = std::max (sq, r.b[(size_t) b].q); ++shelves; }
        testkit::check (shelves == 1 && sq <= kFitShelfMaxQ && r.err.rms < 0.3, "shelf Q capped at 1 (a Q 2 high shelf target)",
                        "%d shelf, Q %.3f; %d bands, rms %.3f dB", shelves, sq, r.n, r.err.rms);
    }
    {
        // shelves at the ends only, at most one of each, 12 dB/oct; and none when they are not allowed
        const BandSpec k[] = { band (Shape::lowShelf, 120.0, 8.0, 0.7071), band (Shape::bell, 1000.0, -4.0, 1.5), band (Shape::highShelf, 8000.0, -6.0, 0.7071) };
        const auto t = curve (k, 3, f);
        const Fit r = fit (f, t, FitOptions {});
        int lows = 0, highs = 0, others = 0;
        bool slopes = true;
        for (int b = 0; b < r.n; ++b)
        {
            const Shape s = r.b[(size_t) b].shape;
            lows += s == Shape::lowShelf ? 1 : 0;
            highs += s == Shape::highShelf ? 1 : 0;
            others += s != Shape::bell && s != Shape::lowShelf && s != Shape::highShelf ? 1 : 0;
            slopes = slopes && r.b[(size_t) b].slope == Slope::db12;
        }
        testkit::check (lows == 1 && highs == 1 && others == 0 && slopes && r.err.rms < 0.3, "shelf target: one low and one high shelf, 12 dB/oct",
                        "%d low, %d high, %d other; %d bands, rms %.3f dB", lows, highs, others, r.n, r.err.rms);
        FitOptions o;
        o.allowShelves = false;
        const Fit r2 = fit (f, t, o);
        int shelves = 0;
        for (int b = 0; b < r2.n; ++b) shelves += r2.b[(size_t) b].shape != Shape::bell ? 1 : 0;
        testkit::check (shelves == 0 && r2.n > 0, "allowShelves false: bells only", "%d shelves, %d bells, rms %.3f dB", shelves, r2.n, r2.err.rms);
    }
    {
        // frequency range: bells inside the grid, shelves within an octave of it (and 10 Hz .. 30 kHz). The
        // targets' shelves lie beyond that reach (15 .. 45 Hz and 11 .. 28 kHz on a 100 Hz .. 5 kHz grid).
        const auto g = logGrid (128, 100.0, 5000.0);
        Rng rr (41);
        double bLo = 1e9, bHi = 0.0, sLo = 1e9, sHi = 0.0, worstRms = 0.0;
        int onBound = 0, shelves = 0;
        bool ok = true;
        for (int trial = 0; trial < 24; ++trial)
        {
            const BandSpec k[] = { randomBand (rr, Shape::lowShelf, 15.0, 45.0, 12.0, 0.5, 0.7, false),
                                   randomBand (rr, Shape::bell, 110.0, 4500.0, 6.0, 1.0, 3.0, false),
                                   randomBand (rr, Shape::highShelf, 11000.0, 28000.0, 12.0, 0.5, 0.7, false) };
            const auto t = curve (k, 3, g);
            FitOptions o;
            o.toleranceDb = 0.02;
            const Fit r = fit (g, t, o);
            worstRms = std::max (worstRms, r.err.rms);
            for (int b = 0; b < r.n; ++b)
            {
                const BandSpec& x = r.b[(size_t) b];
                if (x.shape == Shape::bell)
                {
                    bLo = std::min (bLo, x.freq); bHi = std::max (bHi, x.freq);
                    ok = ok && x.freq >= g.front() && x.freq <= g.back();
                }
                else
                {
                    ++shelves;
                    sLo = std::min (sLo, x.freq); sHi = std::max (sHi, x.freq);
                    ok = ok && x.freq >= 0.5 * g.front() && x.freq <= 2.0 * g.back();
                    onBound += (same (x.freq, 0.5 * g.front()) || same (x.freq, 2.0 * g.back())) ? 1 : 0;
                }
            }
        }
        testkit::check (ok && shelves > 0, "frequencies: bells inside the grid, shelves within an octave of it",
                        "grid %.1f .. %.0f Hz: bells %.1f .. %.0f Hz, shelves %.2f .. %.0f Hz (%d of %d on the bound); worst rms %.3f dB",
                        g.front(), g.back(), bLo, bHi, sLo, sHi, onBound, shelves, worstRms);
        const auto lowGrid = logGrid (64, 4.0, 60.0);
        std::vector<double> lt (lowGrid.size());
        for (size_t i = 0; i < lt.size(); ++i) lt[i] = 6.0 * std::exp (-std::pow (std::log2 (lowGrid[i] / 8.0), 2.0));
        const Fit rl = fit (lowGrid, lt, FitOptions {});
        double fMin = 1e9;
        for (int b = 0; b < rl.n; ++b) fMin = std::min (fMin, rl.b[(size_t) b].freq);
        testkit::check (rl.n > 0 && fMin >= 10.0, "frequencies: never below 10 Hz (a 4 .. 60 Hz grid with a bump at 8 Hz)", "lowest band %.3f Hz (%d bands)", fMin, rl.n);
    }
    {
        // Nyquist: points at or above fs / 2 are ignored, bands stay below it
        const double fs = 22050.0;
        const BandSpec k[] = { band (Shape::bell, 3000.0, 6.0, 1.0), band (Shape::bell, 9000.0, -5.0, 2.0) };
        std::vector<double> t = curve (k, 2, f);
        for (size_t i = 0; i < f.size(); ++i) if (f[i] >= 0.5 * fs) t[i] = 24.0 * std::sin ((double) i);   // junk above Nyquist
        std::array<BandSpec, 32> out {};
        const int c = fitCurve (f.data(), t.data(), n, fs, FitOptions {}, out.data());
        std::vector<double> fIn, tIn;
        for (size_t i = 0; i < f.size(); ++i) if (f[i] < 0.5 * fs) { fIn.push_back (f[i]); tIn.push_back (t[i]); }
        const FitError e = fitError (fIn, tIn, out.data(), c);
        double fMax = 0.0;
        for (int b = 0; b < c; ++b) fMax = std::max (fMax, out[(size_t) b].freq);
        testkit::check (c > 0 && fMax < 0.5 * fs && e.rms < 0.5, "Nyquist: points above fs/2 ignored (fs 22.05 kHz, junk above)", "%d bands, highest %.0f Hz, rms below Nyquist %.3f dB", c, fMax, e.rms);
    }
    {
        // an unknown sample rate (0 before prepare, negative, NaN, inf) drops no point: the fit of a bell at 8 kHz
        // is the same as with a known 48 kHz (0 and negative rates used to be read as 8 kHz, dropping all above 4 kHz)
        const BandSpec k[] = { band (Shape::bell, 300.0, -6.0, 1.5), band (Shape::bell, 8000.0, 8.0, 1.0) };
        const auto t = curve (k, 2, f);
        const Fit ref = fit (f, t, FitOptions {}, 48000.0);
        const double rates[] = { 0.0, -1.0, -std::numeric_limits<double>::infinity(), std::numeric_limits<double>::quiet_NaN(), std::numeric_limits<double>::infinity() };
        double worst = 0.0;
        bool identical = true;
        for (double fs : rates)
        {
            const Fit r = fit (f, t, FitOptions {}, fs);
            worst = std::max (worst, r.err.rms);
            identical = identical && r.n == ref.n;
            for (int b = 0; b < r.n && identical; ++b) identical = sameBand (r.b[(size_t) b], ref.b[(size_t) b]);
        }
        testkit::check (identical && worst < 0.05, "unknown sample rate (0, -1, -inf, NaN, inf): no point dropped",
                        "worst rms over 20 Hz .. 20 kHz %.4f dB (48 kHz: %.4f dB, %d bands); identical to the 48 kHz fit: %s", worst, ref.err.rms, ref.n, identical ? "yes" : "no");
    }
}

void testTolerance()
{
    std::printf ("Tolerance\n");
    const auto f = logGrid();
    const int n = (int) f.size();
    {
        const std::vector<double> flat ((size_t) n, 0.0);
        std::array<BandSpec, 32> out {};
        const int c0 = fitCurve (f.data(), flat.data(), n, 48000.0, FitOptions {}, out.data());
        FitOptions o;
        o.toleranceDb = 0.0;
        const int c1 = fitCurve (f.data(), flat.data(), n, 48000.0, o, out.data());
        const BandSpec tiny = band (Shape::bell, 1000.0, 0.3, 1.0);
        const auto t = curve (&tiny, 1, f);
        const int c2 = fitCurve (f.data(), t.data(), n, 48000.0, FitOptions {}, out.data());
        testkit::check (c0 == 0 && c1 == 0 && c2 == 0, "flat target -> no band; a 0.3 dB bump under the 0.5 dB tolerance -> no band",
                        "%d, %d (tolerance 0), %d", c0, c1, c2);
    }
    {
        Rng rng (9);
        const Bands k = randomBells (rng, 10, 30.0, 15000.0, 9.0, 0.5, 6.0);
        const auto t = curve (k.data(), 10, f);
        const double tols[] = { 2.0, 1.0, 0.5, 0.25, 0.1 };
        bool ok = true, monotonic = true;
        int prev = 0;
        char text[200] = {};
        int len = 0;
        for (double tol : tols)
        {
            FitOptions o;
            o.toleranceDb = tol;
            const Fit r = fit (f, t, o);
            ok = ok && r.err.rms < tol + 0.01;
            monotonic = monotonic && r.n >= prev;
            prev = r.n;
            len += std::snprintf (text + len, sizeof (text) - (size_t) len, "%.2f: %d bands %.3f dB; ", tol, r.n, r.err.rms);
        }
        testkit::check (ok && monotonic, "RMS below the tolerance, fewer bands for a looser one", "%s", text);
    }
}

void testOrderAndDensity()
{
    std::printf ("Input order and density\n");
    const BandSpec k[] = { band (Shape::bell, 60.0, 6.0, 1.0), band (Shape::bell, 700.0, -5.0, 3.0), band (Shape::bell, 3000.0, 3.0, 0.8), band (Shape::highShelf, 9000.0, 4.0, 0.7) };
    const auto f = logGrid();
    const auto t = curve (k, 4, f);
    const Fit a = fit (f, t, FitOptions {});
    std::vector<double> fr (f.rbegin(), f.rend()), tr (t.rbegin(), t.rend());
    // shuffled too (a deterministic permutation)
    std::vector<double> fs (f.size()), ts (f.size());
    for (size_t i = 0; i < f.size(); ++i) { const size_t j = (i * 97) % f.size(); fs[i] = f[j]; ts[i] = t[j]; }
    std::array<BandSpec, 32> br {}, bs {};
    const int nr = fitCurve (fr.data(), tr.data(), (int) fr.size(), 48000.0, FitOptions {}, br.data());
    const int ns = fitCurve (fs.data(), ts.data(), (int) fs.size(), 48000.0, FitOptions {}, bs.data());
    bool same3 = nr == a.n && ns == a.n;
    for (int b = 0; b < a.n && same3; ++b)
        same3 = sameBand (br[(size_t) b], a.b[(size_t) b]) && sameBand (bs[(size_t) b], a.b[(size_t) b]);
    testkit::check (same3, "reversed / shuffled input gives the identical fit", "%d / %d / %d bands", a.n, nr, ns);

    // a dense grid (4096 points, decimated to 512 working points): the error on the full grid
    const auto fd = logGrid (4096);
    const auto td = curve (k, 4, fd);
    FitOptions o;
    o.toleranceDb = 0.1;
    Fit d;
    const double dt = testkit::timeIt ([&] { d.n = fitCurve (fd.data(), td.data(), (int) fd.size(), 48000.0, o, d.b.data()); });
    d.err = fitError (fd, td, d.b.data(), d.n);
    testkit::check (d.err.rms < 0.3 && d.n <= 6, "dense grid (4096 points) fitted on the full grid", "rms %.4f dB, %d bands, %.1f ms", d.err.rms, d.n, dt * 1e3);
}

void testTiming()
{
    std::printf ("Fit time (thread CPU)\n");
    const auto f = logGrid();
    Rng rng (17);
    double worst = 0.0, total = 0.0, worstRms = 0.0;
    int minBands = 99;
    const int trials = 12;
    for (int trial = 0; trial < trials; ++trial)
    {
        // richer than 12 bands can follow, tolerance 0: the fitter uses all 12 and its whole polish
        const Bands k = randomBells (rng, 16, 25.0, 18000.0, 10.0, 0.4, 10.0);
        auto t = curve (k.data(), 16, f);
        for (size_t i = 0; i < t.size(); ++i) t[i] += 0.3 * std::sin (0.37 * (double) i);
        FitOptions o;
        o.toleranceDb = 0.0;
        Fit r;
        const double dt = testkit::timeIt ([&] { r.n = fitCurve (f.data(), t.data(), (int) f.size(), 48000.0, o, r.b.data()); });
        r.err = fitError (f, t, r.b.data(), r.n);
        worst = std::max (worst, dt);
        total += dt;
        worstRms = std::max (worstRms, r.err.rms);
        minBands = std::min (minBands, r.n);
    }
    const double limit = 0.050 * testkit::cpuGateScale();
    testkit::check (worst < limit && minBands >= 11, "12 bands on 256 points under 50 ms (x gate scale)",
                    "worst %.2f ms, mean %.2f ms (limit %.0f ms); >= %d bands, worst rms %.3f dB", worst * 1e3, total / trials * 1e3, limit * 1e3, minBands, worstRms);

    double worst24 = 0.0;
    int bands24 = 99;
    for (int trial = 0; trial < 4; ++trial)
    {
        const Bands k = randomBells (rng, 30, 25.0, 18000.0, 10.0, 0.4, 10.0);
        const auto t = curve (k.data(), 30, f);
        FitOptions o;
        o.toleranceDb = 0.0;
        o.maxBands = 24;
        Fit r;
        worst24 = std::max (worst24, testkit::timeIt ([&] { r.n = fitCurve (f.data(), t.data(), (int) f.size(), 48000.0, o, r.b.data()); }));
        bands24 = std::min (bands24, r.n);
    }
    testkit::check (worst24 < 2.5 * limit, "  24 bands on 256 points (bounded by the budget)", "worst %.2f ms, >= %d bands", worst24 * 1e3, bands24);
}

//======================================================================================================================
/** Brute-force reference of matchTarget's smoothing: a least-squares line through the valid differences within
    +-w/2 octaves of each point, evaluated at the point (NaN if none, or if the point's frequency is not finite and
    positive: such points take no part). */
std::vector<double> referenceSmooth (const std::vector<double>& f, const std::vector<float>& cur, const std::vector<float>& ref, double w)
{
    std::vector<double> out (f.size());
    const auto validF = [&f] (size_t i) { return std::isfinite (f[i]) && f[i] > 0.0; };
    for (size_t i = 0; i < f.size(); ++i)
    {
        if (! validF (i)) { out[i] = std::numeric_limits<double>::quiet_NaN(); continue; }
        const double xi = std::log2 (f[i]);
        double s0 = 0, s1 = 0, s2 = 0, sy = 0, sxy = 0;
        for (size_t j = 0; j < f.size(); ++j)
        {
            if (! validF (j)) continue;
            const double x = std::log2 (f[j]) - xi;
            if (std::abs (x) > 0.5 * w + 1.0e-9 || ! std::isfinite (cur[j]) || ! std::isfinite (ref[j])) continue;
            const double y = (double) ref[j] - (double) cur[j];
            s0 += 1; s1 += x; s2 += x * x; sy += y; sxy += x * y;
        }
        if (s0 < 0.5) { out[i] = std::numeric_limits<double>::quiet_NaN(); continue; }
        const double xb = s1 / s0, yb = sy / s0, sxx = s2 - s0 * xb * xb;
        const double slope = sxx > 1.0e-12 ? (sxy - s0 * xb * yb) / sxx : 0.0;
        out[i] = yb - slope * xb;   // the line at x = 0 (the point itself)
    }
    return out;
}

double alignmentMean (const std::vector<double>& f, const std::vector<double>& v)
{
    double s = 0.0;
    int n = 0;
    for (size_t i = 0; i < f.size(); ++i) if (f[i] >= 200.0 && f[i] <= 5000.0) { s += v[i]; ++n; }
    return n > 0 ? s / n : 0.0;
}

void testMatchTarget()
{
    std::printf ("matchTarget\n");
    const auto f = logGrid();
    const int n = (int) f.size();
    Rng rng (31);
    testkit::Normal<double> nd (0.0, 1.0);
    std::vector<float> cur ((size_t) n), ref ((size_t) n);
    for (int i = 0; i < n; ++i)
    {
        const double x = std::log2 (f[(size_t) i] / 1000.0);
        cur[(size_t) i] = (float) (-30.0 + 4.0 * std::sin (1.3 * x) + 2.0 * nd (rng));
        ref[(size_t) i] = (float) (-24.0 - 2.0 * x + 3.0 * std::cos (2.1 * x) + 2.0 * nd (rng));
    }
    std::vector<double> out ((size_t) n), out2 ((size_t) n);

    {
        // no smoothing, amount 1, no limit: exactly (reference - current), shifted to a 0 dB mean over 200 Hz .. 5 kHz
        matchTarget (f.data(), cur.data(), ref.data(), n, 0.0, 1.0, 120.0, out.data());
        std::vector<double> d ((size_t) n);
        for (int i = 0; i < n; ++i) d[(size_t) i] = (double) ref[(size_t) i] - (double) cur[(size_t) i];
        const double c = alignmentMean (f, d);
        double e = 0.0;
        for (int i = 0; i < n; ++i) e = std::max (e, std::abs (out[(size_t) i] - (d[(size_t) i] - c)));
        testkit::check (e < 1.0e-9, "reference - current, level-aligned (no smoothing)", "worst %.2e dB (shift %.3f dB)", e, c);
    }
    {
        // smoothing against the brute-force local linear fit, for several widths
        double e = 0.0;
        for (double w : { 1.0 / 6.0, 1.0 / 3.0, 1.0, 3.0 })
        {
            matchTarget (f.data(), cur.data(), ref.data(), n, w, 1.0, 120.0, out.data());
            auto s = referenceSmooth (f, cur, ref, w);
            const double c = alignmentMean (f, s);
            for (int i = 0; i < n; ++i) e = std::max (e, std::abs (out[(size_t) i] - (s[(size_t) i] - c)));
        }
        testkit::check (e < 1.0e-9, "smoothing = local linear fit over +-w/2 octaves (1/6, 1/3, 1, 3 oct)", "worst %.2e dB", e);
        // inside the grid (evenly spaced points, whole window): exactly the fractional-octave moving average
        const double w = 1.0 / 3.0;
        matchTarget (f.data(), cur.data(), ref.data(), n, w, 1.0, 120.0, out.data());
        std::vector<double> avg ((size_t) n, std::numeric_limits<double>::quiet_NaN());
        for (int i = 0; i < n; ++i)
        {
            if (std::log2 (f[(size_t) i] / f.front()) < 0.5 * w || std::log2 (f.back() / f[(size_t) i]) < 0.5 * w) continue;
            double s = 0.0;
            int c = 0;
            for (int j = 0; j < n; ++j)
                if (std::abs (std::log2 (f[(size_t) j] / f[(size_t) i])) <= 0.5 * w + 1e-9) { s += (double) ref[(size_t) j] - (double) cur[(size_t) j]; ++c; }
            avg[(size_t) i] = s / c;
        }
        double dMax = 0.0, offMin = 1e9, offMax = -1e9;
        for (int i = 0; i < n; ++i)
            if (std::isfinite (avg[(size_t) i])) { offMin = std::min (offMin, out[(size_t) i] - avg[(size_t) i]); offMax = std::max (offMax, out[(size_t) i] - avg[(size_t) i]); }
        dMax = offMax - offMin;   // a constant offset (the alignment) is all that may differ
        testkit::check (dMax < 1.0e-9, "  inside the grid: the 1/3-octave moving average", "spread of the difference %.2e dB", dMax);
        // the noise it removes
        matchTarget (f.data(), cur.data(), ref.data(), n, 0.0, 1.0, 120.0, out2.data());
        double rough0 = 0.0, rough1 = 0.0;
        for (int i = 1; i < n; ++i) { rough0 += std::pow (out2[(size_t) i] - out2[(size_t) i - 1], 2.0); rough1 += std::pow (out[(size_t) i] - out[(size_t) i - 1], 2.0); }
        testkit::check (rough1 < 0.2 * rough0, "  smoothing removes point-to-point noise", "first-difference energy x %.3f", rough1 / rough0);
    }
    {
        // a straight line in dB over log f comes out straight, ends included (the linear term at the cut windows)
        std::vector<float> c2 ((size_t) n), r2 ((size_t) n);
        for (int i = 0; i < n; ++i) { c2[(size_t) i] = (float) (-20.0 - 3.0 * std::log2 (f[(size_t) i] / 1000.0)); r2[(size_t) i] = -20.0f; }
        matchTarget (f.data(), c2.data(), r2.data(), n, 1.0, 1.0, 120.0, out.data());
        std::vector<double> line ((size_t) n);
        for (int i = 0; i < n; ++i) line[(size_t) i] = (double) r2[(size_t) i] - (double) c2[(size_t) i];
        const double c = alignmentMean (f, line);
        double e = 0.0;
        for (int i = 0; i < n; ++i) e = std::max (e, std::abs (out[(size_t) i] - (line[(size_t) i] - c)));
        testkit::check (e < 1.0e-4, "a +3 dB/oct tilt stays straight to the ends (1 oct smoothing)", "worst %.2e dB (float input), ends %+.3f / %+.3f dB", e, out.front(), out.back());
    }
    {
        // amount scales the aligned target
        matchTarget (f.data(), cur.data(), ref.data(), n, 1.0 / 3.0, 1.0, 120.0, out.data());
        matchTarget (f.data(), cur.data(), ref.data(), n, 1.0 / 3.0, 0.4, 120.0, out2.data());
        double e = 0.0;
        for (int i = 0; i < n; ++i) e = std::max (e, std::abs (out2[(size_t) i] - 0.4 * out[(size_t) i]));
        matchTarget (f.data(), cur.data(), ref.data(), n, 1.0 / 3.0, 0.0, 120.0, out2.data());
        double z = 0.0;
        for (int i = 0; i < n; ++i) z = std::max (z, std::abs (out2[(size_t) i]));
        testkit::check (e < 1.0e-9 && z == 0.0, "amount scales the target (0.4 x; 0 -> flat)", "worst %.2e dB; amount 0: max %.1e dB", e, z);
    }
    {
        // limit and alignment together: |out| <= maxDb and the 200 Hz .. 5 kHz mean is 0 dB, also while clipping
        double worstOver = 0.0, worstMean = 0.0, clipped = 0.0;
        for (double lim : { 18.0, 6.0, 3.0, 1.0 })
            for (double amt : { 1.0, 2.5 })
            {
                matchTarget (f.data(), cur.data(), ref.data(), n, 1.0 / 6.0, amt, lim, out.data());
                int nc = 0;
                for (int i = 0; i < n; ++i)
                {
                    worstOver = std::max (worstOver, std::abs (out[(size_t) i]) - lim);
                    nc += std::abs (out[(size_t) i]) >= lim - 1e-12 ? 1 : 0;
                }
                clipped = std::max (clipped, (double) nc / n);
                worstMean = std::max (worstMean, std::abs (alignmentMean (f, out)));
            }
        testkit::check (worstOver <= 0.0 && worstMean < 1.0e-9, "limited to +-maxDb and aligned to 0 dB at once",
                        "max excess %.1e dB, worst 200 Hz .. 5 kHz mean %.1e dB (up to %.0f %% of points clipped)", std::max (0.0, worstOver), worstMean, 100.0 * clipped);
    }
    {
        // missing values: non-finite spectra take no part; outputs stay finite
        std::vector<float> c3 = cur, r3 = ref;
        for (int i = 0; i < n; i += 7) c3[(size_t) i] = std::numeric_limits<float>::quiet_NaN();
        for (int i = 3; i < n; i += 11) r3[(size_t) i] = -std::numeric_limits<float>::infinity();
        matchTarget (f.data(), c3.data(), r3.data(), n, 1.0 / 3.0, 1.0, 18.0, out.data());
        const auto s = referenceSmooth (f, c3, r3, 1.0 / 3.0);
        const double c = alignmentMean (f, s);
        double e = 0.0;
        bool finite = true;
        for (int i = 0; i < n; ++i) { finite = finite && std::isfinite (out[(size_t) i]); e = std::max (e, std::abs (out[(size_t) i] - (s[(size_t) i] - c))); }
        matchTarget (f.data(), c3.data(), r3.data(), n, 0.0, 1.0, 18.0, out2.data());
        bool zeros = true;
        for (int i = 0; i < n; i += 7) zeros = zeros && out2[(size_t) i] == 0.0;
        testkit::check (finite && e < 1.0e-6 && zeros, "missing values skipped (smoothed: from neighbours; unsmoothed: 0 dB)", "worst %.2e dB vs reference", e);
        std::vector<float> nanAll ((size_t) n, std::numeric_limits<float>::quiet_NaN());
        matchTarget (f.data(), nanAll.data(), ref.data(), n, 1.0 / 3.0, 1.0, 18.0, out.data());
        double mx = 0.0;
        for (int i = 0; i < n; ++i) mx = std::max (mx, std::abs (out[(size_t) i]));
        testkit::check (mx == 0.0, "all spectra missing -> a flat 0 dB target", "max %.1e dB", mx);
    }
    {
        // any order of the frequencies: a descending grid (swept in reverse) and a shuffled one (direct sums) give the
        // ascending result, point for point (they used to assume ascending order: up to 6.6 dB off when descending)
        const double w = 1.0 / 3.0;
        matchTarget (f.data(), cur.data(), ref.data(), n, w, 1.0, 18.0, out.data());
        std::vector<double> fr (f.rbegin(), f.rend()), o2 ((size_t) n);
        std::vector<float> cr (cur.rbegin(), cur.rend()), rr (ref.rbegin(), ref.rend());
        matchTarget (fr.data(), cr.data(), rr.data(), n, w, 1.0, 18.0, o2.data());
        double eDesc = 0.0;
        for (int i = 0; i < n; ++i) eDesc = std::max (eDesc, std::abs (o2[(size_t) (n - 1 - i)] - out[(size_t) i]));
        std::vector<double> fs ((size_t) n);
        std::vector<float> cs ((size_t) n), rs ((size_t) n);
        for (int i = 0; i < n; ++i)
        {
            const size_t j = ((size_t) i * 97) % (size_t) n;   // a permutation (97 and 256 are coprime)
            fs[(size_t) i] = f[j]; cs[(size_t) i] = cur[j]; rs[(size_t) i] = ref[j];
        }
        matchTarget (fs.data(), cs.data(), rs.data(), n, w, 1.0, 18.0, o2.data());
        double eShuf = 0.0;
        for (int i = 0; i < n; ++i) eShuf = std::max (eShuf, std::abs (o2[(size_t) i] - out[((size_t) i * 97) % (size_t) n]));
        testkit::check (eDesc < 1.0e-9 && eShuf < 1.0e-9, "descending and shuffled frequencies: the ascending result", "worst %.2e dB (descending), %.2e dB (shuffled)", eDesc, eShuf);

        // invalid frequencies (NaN, inf, 0, negative) take no part and give 0 dB, ascending and descending
        std::vector<double> fb = f;
        fb[40] = 0.0;
        fb[128] = std::numeric_limits<double>::quiet_NaN();
        fb[129] = std::numeric_limits<double>::infinity();
        fb[200] = -100.0;
        const auto sm = referenceSmooth (fb, cur, ref, w);
        const double c = alignmentMean (fb, sm);
        double eBad = 0.0, atBad = 0.0;
        for (int dir = 0; dir < 2; ++dir)
        {
            std::vector<double> fd = fb;
            std::vector<float> cd = cur, rd = ref;
            if (dir == 1) { std::reverse (fd.begin(), fd.end()); std::reverse (cd.begin(), cd.end()); std::reverse (rd.begin(), rd.end()); }
            matchTarget (fd.data(), cd.data(), rd.data(), n, w, 1.0, 120.0, o2.data());
            for (int i = 0; i < n; ++i)
            {
                const double v = o2[(size_t) (dir == 1 ? n - 1 - i : i)];
                if (std::isfinite (sm[(size_t) i])) eBad = std::max (eBad, std::abs (v - (sm[(size_t) i] - c)));
                else atBad = std::max (atBad, std::abs (v));
            }
        }
        testkit::check (eBad < 1.0e-9 && atBad == 0.0, "invalid frequencies (0, NaN, inf, -100 Hz) skipped, ascending and descending",
                        "worst %.2e dB vs the reference that skips them; %.1f dB at them", eBad, atBad);
    }
    {
        // no point inside 200 Hz .. 5 kHz: aligned over all points
        const auto g = logGrid (64, 20.0, 150.0);
        std::vector<float> c4 (g.size()), r4 (g.size());
        for (size_t i = 0; i < g.size(); ++i) { c4[i] = (float) (-30.0 + (double) i * 0.1); r4[i] = -20.0f; }
        std::vector<double> o4 (g.size());
        matchTarget (g.data(), c4.data(), r4.data(), (int) g.size(), 1.0 / 3.0, 1.0, 18.0, o4.data());
        double m = 0.0;
        for (double v : o4) m += v / (double) o4.size();
        testkit::check (std::abs (m) < 1.0e-9, "grid without 200 Hz .. 5 kHz: aligned over all points", "mean %.1e dB", m);
    }
}

//======================================================================================================================
void testSafety()
{
    std::printf ("Safety, determinism, allocation, stack\n");
    const auto f = logGrid();
    const int n = (int) f.size();
    const BandSpec k[] = { band (Shape::bell, 100.0, 6.0, 1.0), band (Shape::bell, 2000.0, -7.0, 2.0) };
    const auto t = curve (k, 2, f);
    std::array<BandSpec, 32> out {};
    {
        const int a = fitCurve (nullptr, t.data(), n, 48000.0, FitOptions {}, out.data());
        const int b = fitCurve (f.data(), nullptr, n, 48000.0, FitOptions {}, out.data());
        const int c = fitCurve (f.data(), t.data(), n, 48000.0, FitOptions {}, nullptr);
        const int d = fitCurve (f.data(), t.data(), 0, 48000.0, FitOptions {}, out.data());
        const int e = fitCurve (f.data(), t.data(), -5, 48000.0, FitOptions {}, out.data());
        const int g = fitCurve (f.data(), t.data(), 2, 48000.0, FitOptions {}, out.data());
        std::vector<double> o ((size_t) n, 7.0);
        matchTarget (f.data(), nullptr, nullptr, n, 0.3, 1.0, 18.0, o.data());
        matchTarget (f.data(), nullptr, nullptr, n, 0.3, 1.0, 18.0, nullptr);
        double mx = 0.0;
        for (double v : o) mx = std::max (mx, std::abs (v));
        testkit::check (a == 0 && b == 0 && c == 0 && d == 0 && e == 0 && g == 0 && mx == 0.0, "null / empty / 2-point inputs: 0 bands; matchTarget without spectra: 0 dB",
                        "%d %d %d %d %d %d; %.1f", a, b, c, d, e, g, mx);
    }
    {
        // non-finite and absurd values in the inputs and the options
        const double nan = std::numeric_limits<double>::quiet_NaN(), inf = std::numeric_limits<double>::infinity();
        std::vector<double> f2 = f, t2 = t;
        for (int i = 0; i < n; i += 9) t2[(size_t) i] = nan;
        for (int i = 4; i < n; i += 13) t2[(size_t) i] = (i % 2 != 0) ? inf : -inf;
        for (int i = 2; i < n; i += 17) f2[(size_t) i] = (i % 3 == 0) ? nan : -100.0;
        t2[100] = 1.0e300;
        bool ok = true;
        int bands = 0;
        FitOptions opts[4];
        opts[1].maxGainDb = nan; opts[1].minQ = nan; opts[1].maxQ = inf; opts[1].toleranceDb = nan;
        opts[2].maxGainDb = -5.0;
        opts[3].minQ = -1.0; opts[3].maxQ = 1.0e9; opts[3].maxBands = 1 << 30;
        for (int s = 0; s < 4; ++s)
            for (double fs : { 48000.0, nan, -1.0, inf })
            {
                const int c = fitCurve (f2.data(), t2.data(), n, fs, opts[s], out.data());
                bands += c;
                ok = ok && c >= 0 && c <= kMaxFitBands && (s != 2 || c == 0);
                for (int b = 0; b < c; ++b)
                {
                    const BandSpec& x = out[(size_t) b];
                    ok = ok && std::isfinite (x.freq) && std::isfinite (x.gainDb) && std::isfinite (x.q) && x.freq >= kMinFreqHz && x.freq <= kMaxFreqHz
                         && std::abs (x.gainDb) <= kMaxGainDb && x.q >= kMinQ && x.q <= kMaxQ;
                }
            }
        testkit::check (ok && bands > 0, "NaN / inf / absurd targets, frequencies, options and rates: valid bands", "%d bands over 16 fits", bands);
        std::vector<double> o ((size_t) n);
        std::vector<float> cf ((size_t) n, 1.0e30f), rf ((size_t) n, -1.0e30f);
        matchTarget (f.data(), cf.data(), rf.data(), n, nan, nan, nan, o.data());
        bool fin = true;
        for (double v : o) fin = fin && std::isfinite (v) && v == 0.0;
        matchTarget (f2.data(), cf.data(), rf.data(), n, inf, 1.0, inf, o.data());
        for (double v : o) fin = fin && std::isfinite (v);
        testkit::check (fin, "matchTarget: NaN / inf settings and huge levels give finite output", "");
    }
    {
        // determinism
        Rng rng (77);
        const Bands kk = randomBells (rng, 9, 30.0, 15000.0, 10.0, 0.5, 6.0);
        const auto tt = curve (kk.data(), 9, f);
        std::array<BandSpec, 32> a {}, b {};
        const int na = fitCurve (f.data(), tt.data(), n, 48000.0, FitOptions {}, a.data());
        const int nb = fitCurve (f.data(), tt.data(), n, 48000.0, FitOptions {}, b.data());
        bool same2 = na == nb;
        for (int i = 0; i < na && same2; ++i) same2 = sameBand (a[(size_t) i], b[(size_t) i]);
        testkit::check (same2, "deterministic (bit-identical on a repeat)", "%d bands", na);
    }
    {
        // no allocation
        Rng rng (78);
        const Bands kk = randomBells (rng, 20, 30.0, 15000.0, 10.0, 0.5, 6.0);
        const auto tt = curve (kk.data(), 20, f);
        std::vector<float> cf ((size_t) n), rf ((size_t) n);
        for (int i = 0; i < n; ++i) { cf[(size_t) i] = (float) (-30.0 - tt[(size_t) i]); rf[(size_t) i] = -30.0f; }
        std::vector<double> o ((size_t) n);
        FitOptions opt;
        opt.maxBands = 24;
        opt.toleranceDb = 0.0;
        gAllocs = 0;
        gCounting = true;
        const int c = fitCurve (f.data(), tt.data(), n, 48000.0, opt, out.data());
        matchTarget (f.data(), cf.data(), rf.data(), n, 1.0 / 3.0, 1.0, 18.0, o.data());
        gCounting = false;
        testkit::check (gAllocs.load() == 0, "fitCurve (24 bands) and matchTarget allocate nothing", "%lld allocations (%d bands)", gAllocs.load(), c);
    }
#if CURVEFIT_TEST_STACK
    {
        // stack use: a 24-band fit on a thread whose stack is painted, then scanned for the deepest write
        struct Job { const std::vector<double>* f; std::vector<double> t; int count = 0; } job;
        Rng rng (79);
        const Bands kk = randomBells (rng, 30, 25.0, 18000.0, 10.0, 0.4, 10.0);
        job.f = &f;
        job.t = curve (kk.data(), 30, f);
        const size_t size = 1u << 20;
        std::vector<unsigned char> stack (size, 0xA5);
        pthread_attr_t attr;
        pthread_attr_init (&attr);
        pthread_attr_setstack (&attr, stack.data(), size);
        pthread_t th;
        const auto run = [] (void* p) -> void* {
            auto* j = static_cast<Job*> (p);
            FitOptions o;
            o.maxBands = 24;
            o.toleranceDb = 0.0;
            std::array<BandSpec, kMaxFitBands> b {};
            j->count = fitCurve (j->f->data(), j->t.data(), (int) j->f->size(), 48000.0, o, b.data());
            return nullptr;
        };
        const bool started = pthread_create (&th, &attr, +run, &job) == 0;
        if (started) pthread_join (th, nullptr);
        pthread_attr_destroy (&attr);
        size_t untouched = 0;
        while (untouched < size && stack[untouched] == 0xA5) ++untouched;   // the stack grows down
        const double usedKb = (double) (size - untouched) / 1024.0;
        testkit::check (started && usedKb < 128.0, "stack use of a 24-band fit (painted thread stack)", "%.1f KB (%d bands)", usedKb, job.count);
    }
#endif
}
} // namespace

int main()
{
    std::printf ("CurveFit\n");
    testEvaluation();
    testSingleBand();
    testFourBands();
    testSketchTwins();
    testPinkToWhite();
    testLimits();
    testTolerance();
    testOrderAndDensity();
    testTiming();
    testMatchTarget();
    testSafety();
    return testkit::summary();
}
