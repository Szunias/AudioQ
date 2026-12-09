// FilterDesign.h: API tables; analog prototypes (bell, shelves, cuts, notch / band pass, tilt, flat tilt) against
// closed forms; analog-matched digital accuracy against |analogResponse| on a dense grid for every shape and slope
// at 44.1 / 48 / 96 / 192 kHz; cut corners and ultimate slopes; stability (pole radii) over the whole parameter
// space at 44.1 .. 384 kHz; frequency clamping; brickwall; detector and audition regions; NaN safety; the
// time-domain cascade against digitalResponse; continuity; determinism; constant section counts; no allocation;
// CPU. Every check prints the measured value.
#include "TestKit.h"
#include "../../Source/dsp/FilterDesign.h"

#include <array>
#include <atomic>
#include <cstdlib>
#include <limits>
#include <new>
#include <vector>

using namespace vernier::dsp;

//======================================================================================================================
// allocation counter (real-time safety: nothing may allocate)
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
const char* const kShapeNames[] = { "bell", "lowShelf", "highShelf", "lowCut", "highCut", "notch", "bandPass", "tiltShelf", "flatTilt" };
const char* const kSlopeNames[] = { "6", "12", "18", "24", "30", "36", "48", "72", "96", "brickwall" };
constexpr int kNumShapes = (int) Shape::numShapes, kNumSlopes = (int) Slope::numSlopes;
const double kAccuracyRates[] = { 44100.0, 48000.0, 96000.0, 192000.0 };
const double kStabilityRates[] = { 44100.0, 48000.0, 88200.0, 96000.0, 176400.0, 192000.0, 384000.0 };

BandSpec band (Shape shape, double freq, double gainDb, double q, Slope slope = Slope::db12)
{
    BandSpec b;
    b.shape = shape; b.freq = freq; b.gainDb = gainDb; b.q = q; b.slope = slope;
    return b;
}

double db (double x) { return 20.0 * std::log10 (std::max (x, 1.0e-300)); }   // no -240 dB floor (deep stop bands)
double analogDb (const BandSpec& b, double hz) { return db (std::abs (analogResponse (b, hz))); }
double digitalDb (const SectionList& l, double hz, double fs) { return db (std::abs (digitalResponse (l, hz, fs))); }

/** Dense evaluation grid for a band at fs: 1/48 octave from 10 Hz, fs/1000 steps above fs/4, 0.5 % steps within
    +-25 % of the band frequency, all up to 0.48 fs. */
std::vector<double> grid (double fs, double f0)
{
    std::vector<double> g;
    for (double f = 10.0; f <= 0.48 * fs; f *= std::pow (2.0, 1.0 / 48.0)) g.push_back (f);
    for (double f = 0.25 * fs; f <= 0.48 * fs; f += fs / 1000.0) g.push_back (f);
    for (int k = -50; k <= 50; ++k) { const double f = f0 * (1.0 + 0.005 * k); if (f >= 10.0 && f <= 0.48 * fs) g.push_back (f); }
    return g;
}

/** The largest error seen, and where. */
struct Worst
{
    double e = 0.0, hz = 0.0, fs = 0.0;
    BandSpec b;
    void take (double err, double f, const BandSpec& spec, double rate)
    {
        if (! (err <= e)) { e = err; hz = f; b = spec; fs = rate; }   // NaN is taken as worst
    }
    void print (const char* label) const
    {
        std::printf ("      %-34s %.4f dB at %.0f Hz (f0 %.0f Hz, G %+.1f dB, Q %.3f, slope %s, fs %.0f)\n", label, e, hz,
                     b.freq, b.gainDb, b.q, kSlopeNames[(int) b.slope], fs);
    }
};

/** Digital against analog magnitude over the grid, where the analog magnitude is above floorDb. */
void accuracy (const BandSpec& b, double fs, double floorDb, Worst& w40, Worst& w48)
{
    SectionList l;
    designDigital (b, fs, l);
    for (double f : grid (fs, b.freq))
    {
        const double a = analogDb (b, f);
        if (a < floorDb) continue;
        const double e = std::abs (a - digitalDb (l, f, fs));
        if (f <= 0.4 * fs) w40.take (e, f, b, fs);
        else               w48.take (e, f, b, fs);
    }
}

/** Largest pole radius of a cascade (2 if a coefficient is not finite). */
double maxPoleRadius (const SectionList& l)
{
    double r = 0.0;
    for (int i = 0; i < l.n; ++i)
    {
        const Biquad& q = l.s[(size_t) i];
        if (! std::isfinite (q.b0) || ! std::isfinite (q.b1) || ! std::isfinite (q.b2) || ! std::isfinite (q.a1) || ! std::isfinite (q.a2))
            return 2.0;
        const double disc = q.a1 * q.a1 - 4.0 * q.a2;
        if (disc < 0.0) r = std::max (r, std::sqrt (q.a2));
        else
        {
            const double sq = std::sqrt (disc);
            r = std::max (r, std::max (std::abs (-q.a1 + sq), std::abs (-q.a1 - sq)) * 0.5);
        }
    }
    return r;
}

bool finiteList (const SectionList& l)
{
    if (l.n < 0 || l.n > kMaxSections) return false;
    for (const auto& q : l.s)
        if (! std::isfinite (q.b0) || ! std::isfinite (q.b1) || ! std::isfinite (q.b2) || ! std::isfinite (q.a1) || ! std::isfinite (q.a2))
            return false;
    return true;
}

bool sameList (const SectionList& x, const SectionList& y)
{
    if (x.n != y.n) return false;
    for (int i = 0; i < kMaxSections; ++i)
    {
        const Biquad &p = x.s[(size_t) i], &q = y.s[(size_t) i];
        if (p.b0 != q.b0 || p.b1 != q.b1 || p.b2 != q.b2 || p.a1 != q.a1 || p.a2 != q.a2) return false;
    }
    return true;
}

/** Frequency (Hz, by bisection on a log scale) in [lo, hi] where |H| crosses targetDb; f is monotonic there. */
template <typename F> double crossing (F&& db, double lo, double hi, double targetDb)
{
    const bool rising = db (hi) > db (lo);
    for (int i = 0; i < 100; ++i)
    {
        const double mid = std::sqrt (lo * hi);
        if ((db (mid) < targetDb) == rising) lo = mid; else hi = mid;
    }
    return std::sqrt (lo * hi);
}

double logUniform (std::mt19937& rng, double lo, double hi)
{
    return lo * std::pow (hi / lo, testkit::UniformReal<double> (0.0, 1.0) (rng));
}
} // namespace

//======================================================================================================================
int main()
{
    std::mt19937 rng (20161);
    auto uniform = [&rng] (double lo, double hi) { return testkit::UniformReal<double> (lo, hi) (rng); };

    //------------------------------------------------------------------------------------------------------------------
    std::printf ("API tables\n");
    {
        const int expectOrder[] = { 1, 2, 3, 4, 5, 6, 8, 12, 16, 16 };
        bool ok = true;
        for (int s = 0; s < kNumSlopes; ++s) ok = ok && slopeOrder ((Slope) s) == expectOrder[s];
        testkit::check (ok, "slopeOrder: 6 dB/oct per order, brickwall = 16", "6..96 -> 1 2 3 4 5 6 8 12 16, brickwall -> %d", slopeOrder (Slope::brickwall));
        const bool gain[] = { true, true, true, false, false, false, false, true, true };
        const bool q[]    = { true, true, true, true, true, true, true, true, false };
        const bool sl[]   = { false, true, true, true, true, true, true, true, false };
        bool okG = true, okQ = true, okS = true;
        for (int s = 0; s < kNumShapes; ++s)
        {
            okG = okG && usesGain ((Shape) s) == gain[s];
            okQ = okQ && usesQ ((Shape) s) == q[s];
            okS = okS && usesSlope ((Shape) s) == sl[s];
        }
        testkit::check (okG, "usesGain: bell, shelves, tilt, flat tilt", "");
        testkit::check (okQ, "usesQ: every shape but flat tilt", "");
        testkit::check (okS, "usesSlope: shelves, cuts, notch, band pass, tilt", "");
    }

    //------------------------------------------------------------------------------------------------------------------
    std::printf ("\nAnalog prototypes\n");
    {
        // bell: G at f0, G/2 at the band edges f0 (sqrt (1 + 1/4Q^2) +- 1/2Q), symmetric in dB (H_-G = 1 / H_G)
        double eCentre = 0.0, eEdge = 0.0, eSym = 0.0;
        for (double g : { -30.0, -24.0, -12.0, -3.0, 0.5, 6.0, 18.0, 30.0 })
            for (double q : { 0.025, 0.1, 0.7071, 2.0, 20.0, 40.0 })
            {
                const BandSpec b = band (Shape::bell, 1000.0, g, q);
                eCentre = std::max (eCentre, std::abs (analogDb (b, 1000.0) - g));
                const double h = 0.5 / q, r = std::sqrt (1.0 + h * h);
                eEdge = std::max (eEdge, std::abs (analogDb (b, 1000.0 * (r - h)) - 0.5 * g));
                eEdge = std::max (eEdge, std::abs (analogDb (b, 1000.0 * (r + h)) - 0.5 * g));
                for (double f : { 31.0, 400.0, 1300.0, 9000.0 })
                    eSym = std::max (eSym, std::abs (analogDb (b, f) + analogDb (band (Shape::bell, 1000.0, -g, q), f)));
            }
        testkit::check (eCentre < 1.0e-9, "bell: |H(f0)| = G (G +-30 dB, Q 0.025 .. 40)", "worst %.2e dB", eCentre);
        testkit::check (eEdge < 1.0e-9, "bell: G/2 at f0 (sqrt (1 + 1/4Q^2) +- 1/2Q)", "worst %.2e dB", eEdge);
        testkit::check (eSym < 1.0e-9, "bell: symmetric in dB (H_-G x H_G = 1)", "worst %.2e dB", eSym);

        // shelves: Butterworth shelving filter at Q 0.7071: |H|^2 = g (g + x^2N) / (1 + g x^2N) (low shelf,
        // g = 10^(G/20), x = f / f0); the high shelf is its mirror; G/2 at f0 for every order and Q
        double eBw = 0.0, eMid = 0.0, eEnds = 0.0;
        for (int s = 0; s < kNumSlopes; ++s)
        {
            const int n = slopeOrder ((Slope) s);
            for (double g : { -24.0, -6.0, 3.0, 24.0 })
            {
                const double gl = dbToGain (g);
                for (double x : { 0.01, 0.3, 0.8, 1.0, 1.25, 3.0, 50.0 })
                {
                    const double x2n = std::pow (x, 2.0 * n);
                    const double low = 10.0 * std::log10 (gl * (gl + x2n) / (1.0 + gl * x2n));
                    const double high = 10.0 * std::log10 (gl * (1.0 + gl * x2n) / (gl + x2n));
                    eBw = std::max (eBw, std::abs (analogDb (band (Shape::lowShelf, 500.0, g, kButterworthQ, (Slope) s), 500.0 * x) - low));
                    eBw = std::max (eBw, std::abs (analogDb (band (Shape::highShelf, 500.0, g, kButterworthQ, (Slope) s), 500.0 * x) - high));
                }
                for (double q : { 0.1, 0.7071, 3.0, 40.0 })
                    for (Shape sh : { Shape::lowShelf, Shape::highShelf })
                    {
                        const BandSpec b = band (sh, 500.0, g, q, (Slope) s);
                        eMid = std::max (eMid, std::abs (analogDb (b, 500.0) - 0.5 * g));
                        const double dcWant = sh == Shape::lowShelf ? g : 0.0, hfWant = sh == Shape::lowShelf ? 0.0 : g;
                        eEnds = std::max (eEnds, std::max (std::abs (analogDb (b, 1.0e-3) - dcWant), std::abs (analogDb (b, 5.0e8) - hfWant)));
                    }
            }
        }
        testkit::check (eBw < 1.0e-9, "shelves: Butterworth shelving magnitude at Q 0.7071 (all slopes)", "worst %.2e dB", eBw);
        testkit::check (eMid < 1.0e-9, "shelves: exactly G/2 at f0 (all slopes, Q 0.1 .. 40)", "worst %.2e dB", eMid);
        testkit::check (eEnds < 1.0e-6, "shelves: G on the shelf side, 0 dB on the other", "worst %.2e dB", eEnds);
        double over = -100.0, flatOver = 100.0;
        for (double f = 50.0; f < 5000.0; f *= 1.01)
        {
            over = std::max (over, analogDb (band (Shape::lowShelf, 500.0, 12.0, 2.0), f));
            flatOver = std::min (flatOver, 12.0 - analogDb (band (Shape::lowShelf, 500.0, 12.0, kButterworthQ), f));
        }
        testkit::check (over > 12.5 && flatOver > -1.0e-9, "shelf Q > 0.7071 overshoots, Q 0.7071 does not", "+12 dB Q 2: peak %.2f dB; Q 0.7071: max %.2e dB above G", over, -flatOver);

        // cuts: Butterworth (-3.01 dB at f0, 6N dB/oct), Q scales the highest-Q pair (|H(f0)| = Q / 0.7071 at 12 dB/oct)
        double eCorner = 0.0, eSlope = 0.0;
        for (int s = 0; s < kNumSlopes; ++s)
        {
            const int n = slopeOrder ((Slope) s);
            for (Shape sh : { Shape::lowCut, Shape::highCut })
            {
                const BandSpec b = band (sh, 1000.0, 0.0, kButterworthQ, (Slope) s);
                eCorner = std::max (eCorner, std::abs (analogDb (b, 1000.0) + 10.0 * std::log10 (2.0)));
                const double far = sh == Shape::lowCut ? 1.0 / 64.0 : 64.0;
                const double slope = std::abs (analogDb (b, 1000.0 * far) - analogDb (b, 2000.0 * far));
                eSlope = std::max (eSlope, std::abs (slope - 6.0206 * n));
            }
        }
        testkit::check (eCorner < 1.0e-9, "cuts: -3.01 dB at f0 (Q 0.7071, all slopes)", "worst %.2e dB", eCorner);
        testkit::check (eSlope < 0.01, "cuts: ultimate slope 6N dB/oct", "worst %.4f dB/oct off", eSlope);
        const double resonant = analogDb (band (Shape::lowCut, 1000.0, 0.0, 4.0, Slope::db12), 1000.0);
        // 12 dB/oct: the single pair's Q is 0.7071 * (Q / 0.7071) = Q, and a second-order cut peaks |H(f0)| = Q
        testkit::check (std::abs (resonant - gainToDb (4.0)) < 1.0e-9, "cut Q: 12 dB/oct pair Q = Q, |H(f0)| = Q", "Q 4: %.4f dB", resonant);

        // notch / band pass: -3 dB edges f0 (sqrt (1 + 1/4Q^2) +- 1/2Q) for every slope; skirts 6 dB/oct per section
        double eEdges = 0.0, eSkirt = 0.0, notchDepth = -std::numeric_limits<double>::infinity(), bpPeak = 0.0;
        for (int s = 0; s < kNumSlopes; ++s)
            for (double q : { 0.3, 1.0, 8.0 })
            {
                const double h = 0.5 / q, r = std::sqrt (1.0 + h * h);
                const BandSpec bp = band (Shape::bandPass, 1000.0, 0.0, q, (Slope) s), no = band (Shape::notch, 1000.0, 0.0, q, (Slope) s);
                for (double f : { 1000.0 * (r - h), 1000.0 * (r + h) })
                {
                    eEdges = std::max (eEdges, std::abs (analogDb (bp, f) + 10.0 * std::log10 (2.0)));
                    eEdges = std::max (eEdges, std::abs (analogDb (no, f) + 10.0 * std::log10 (2.0)));
                }
                bpPeak = std::max (bpPeak, std::abs (analogDb (bp, 1000.0)));
                notchDepth = std::max (notchDepth, analogDb (no, 1000.0));
                const int n = slopeOrder ((Slope) s);
                eSkirt = std::max (eSkirt, std::abs (analogDb (bp, 1.0e8) - analogDb (bp, 2.0e8) - 6.0206 * n));   // far beyond the corners
            }
        testkit::check (eEdges < 1.0e-6, "notch / band pass: -3 dB at f0 (sqrt (1 + 1/4Q^2) +- 1/2Q)", "worst %.2e dB (all slopes)", eEdges);
        testkit::check (bpPeak < 1.0e-9 && notchDepth < -200.0, "band pass 0 dB at f0; notch null at f0", "band pass %.1e dB, notch %.0f dB", bpPeak, notchDepth);
        testkit::check (eSkirt < 0.01, "band pass skirt 6 dB/oct per section (slope label)", "worst %.4f dB/oct off", eSkirt);

        // tilt shelf: -G/2 below, +G/2 above, 0 dB at f0
        double eTilt = 0.0;
        for (int s = 0; s < kNumSlopes; ++s)
            for (double g : { -24.0, 9.0 })
            {
                const BandSpec b = band (Shape::tiltShelf, 700.0, g, 1.0, (Slope) s);
                eTilt = std::max ({ eTilt, std::abs (analogDb (b, 1.0e-3) + 0.5 * g), std::abs (analogDb (b, 1.0e9) - 0.5 * g), std::abs (analogDb (b, 700.0)) });
            }
        testkit::check (eTilt < 1.0e-6, "tilt shelf: -G/2 below, +G/2 above, 0 dB at f0", "worst %.2e dB", eTilt);

        // flat tilt: a line of G/5 dB per octave through 0 dB at f0, ripple <= 0.3 dB over 20 Hz .. 20 kHz (the line,
        // not the ripple, goes through 0 dB at f0, so |H(f0)| is within the ripple of 0 dB)
        double ripple = 0.0, eSlopeFt = 0.0, eZero = 0.0, eIntercept = 0.0;
        for (double g : { -30.0, -12.0, 5.0, 30.0 })
            for (double f0 : { 20.0, 640.0, 20000.0 })
            {
                const BandSpec b = band (Shape::flatTilt, f0, g, 1.0);
                eZero = std::max (eZero, std::abs (analogDb (b, f0)));
                double sx = 0, sy = 0, sxx = 0, sxy = 0; int cnt = 0;
                for (double f = 20.0; f <= 20000.0; f *= std::pow (2.0, 1.0 / 24.0))
                {
                    const double x = std::log2 (f / f0), y = analogDb (b, f);
                    ripple = std::max (ripple, std::abs (y - g / 5.0 * x));
                    sx += x; sy += y; sxx += x * x; sxy += x * y; ++cnt;
                }
                const double fitted = (cnt * sxy - sx * sy) / (cnt * sxx - sx * sx);
                eSlopeFt = std::max (eSlopeFt, std::abs (fitted - g / 5.0));
                eIntercept = std::max (eIntercept, std::abs ((sy - fitted * sx) / cnt));   // the fitted line at f0
            }
        testkit::check (ripple <= 0.3, "flat tilt: straight line G/5 dB/oct, ripple <= 0.3 dB (20 Hz .. 20 kHz)", "worst deviation %.3f dB", ripple);
        testkit::check (eSlopeFt < 0.02 && eIntercept < 0.1 && eZero <= 0.3, "flat tilt: fitted line G/5 dB/oct through 0 dB at f0",
                        "slope off %.4f dB/oct, line at f0 %.3f dB, |H(f0)| %.3f dB", eSlopeFt, eIntercept, eZero);
    }

    //------------------------------------------------------------------------------------------------------------------
    std::printf ("\nDigital accuracy against |analogResponse| (dense grid, fs 44.1 / 48 / 96 / 192 kHz)\n");
    {
        // bells over the spec's range: f0 20 Hz .. 20 kHz, |G| <= 24, Q 0.1 .. 20
        Worst w40, w48;
        std::vector<double> f0s;
        for (double f = 20.0; f <= 20000.0; f *= 1.6) f0s.push_back (f);
        for (double f : { 9000.0, 13000.0, 16000.0, 17500.0, 19000.0, 20000.0 }) f0s.push_back (f);
        int designs = 0;
        for (double fs : kAccuracyRates)
            for (double f0 : f0s)
                for (double g : { -24.0, -12.0, -3.0, 3.0, 12.0, 24.0 })
                    for (double q : { 0.1, 0.3, 0.7071, 2.0, 6.0, 20.0 })
                    {
                        accuracy (band (Shape::bell, f0, g, q), fs, -400.0, w40, w48);
                        ++designs;
                    }
        for (int k = 0; k < 600; ++k)
        {
            const double fs = kAccuracyRates[k % 4];
            accuracy (band (Shape::bell, logUniform (rng, 20.0, 20000.0), uniform (-24.0, 24.0), logUniform (rng, 0.1, 20.0)), fs, -400.0, w40, w48);
            ++designs;
        }
        std::printf ("    bell (%d designs)\n", designs);
        w40.print ("worst up to 0.4 fs:");
        w48.print ("worst 0.4 .. 0.48 fs:");
        testkit::check (w40.e <= 0.1, "bell within 0.1 dB up to 0.4 fs", "%.4f dB", w40.e);
        testkit::check (w48.e <= 0.5, "bell within 0.5 dB up to 0.48 fs", "%.4f dB", w48.e);
    }
    {
        // shelves and tilt, every slope: grid corners plus random parameters (half of them above 5 kHz)
        for (Shape sh : { Shape::lowShelf, Shape::highShelf, Shape::tiltShelf })
        {
            Worst w40, w48;
            int designs = 0;
            for (int s = 0; s < kNumSlopes; ++s)
            {
                for (double fs : { 44100.0, 48000.0 })
                    for (double f0 : { 20.0, 2000.0, 12000.0, 17000.0, 20000.0 })
                        for (double g : { -24.0, 24.0 })
                            for (double q : { 0.1, 0.7071, 20.0 })
                            {
                                accuracy (band (sh, f0, g, q, (Slope) s), fs, -400.0, w40, w48);
                                ++designs;
                            }
                for (int k = 0; k < 40; ++k)
                {
                    const double f0 = k % 2 == 0 ? logUniform (rng, 20.0, 20000.0) : logUniform (rng, 5000.0, 20000.0);
                    accuracy (band (sh, f0, uniform (-24.0, 24.0), logUniform (rng, 0.1, 20.0), (Slope) s), kAccuracyRates[k % 4], -400.0, w40, w48);
                    ++designs;
                }
            }
            std::printf ("    %s (%d designs, all slopes)\n", kShapeNames[(int) sh], designs);
            w40.print ("worst up to 0.4 fs:");
            w48.print ("worst 0.4 .. 0.48 fs:");
            char what[96];
            std::snprintf (what, sizeof (what), "%s within 0.1 dB up to 0.4 fs, 0.5 dB up to 0.48 fs", kShapeNames[(int) sh]);
            testkit::check (w40.e <= 0.1 && w48.e <= 0.5, what, "%.4f / %.4f dB", w40.e, w48.e);
        }
    }
    {
        // cuts, notch, band pass, flat tilt (not covered by the spec's accuracy clause): cuts and flat tilt are held
        // to the bell tolerances where the analog magnitude is above -40 dB, and so are band passes up to 48 dB/oct
        // in their pass bands (above -6 dB). The other notch / band pass bounds characterise this design rather
        // than a requirement (about 1.5x the worst of 6000 random designs per shape): a steep (72 dB/oct ..
        // brickwall = 12 .. 16 sections) or wide (Q ~0.1) notch or band pass above ~fs/4 has skirts that the analog
        // prototype continues beyond fs / 2, and its identical sections are refitted as at most four groups.
        struct Case { Shape shape; double floorDb, tol40, tol48; int slopes; };
        constexpr int upTo48 = (int) Slope::db48 + 1;
        const Case cases[] = { { Shape::lowCut, -40.0, 0.1, 0.5, kNumSlopes }, { Shape::highCut, -40.0, 0.1, 0.5, kNumSlopes },
                               { Shape::bandPass, -6.0, 0.1, 0.5, upTo48 }, { Shape::bandPass, -6.0, 0.5, 3.0, kNumSlopes },
                               { Shape::bandPass, -20.0, 0.75, 3.0, kNumSlopes },
                               { Shape::notch, -6.0, 0.25, 0.5, upTo48 }, { Shape::notch, -6.0, 0.5, 2.0, kNumSlopes },
                               { Shape::notch, -20.0, 0.75, 3.0, kNumSlopes },
                               { Shape::flatTilt, -400.0, 0.1, 0.5, 1 } };
        for (const Case& c : cases)
        {
            Worst w40, w48;
            int designs = 0;
            const int slopes = c.slopes;
            for (int s = 0; s < slopes; ++s)
            {
                for (double f0 : { 20.0, 1000.0, 12000.0, 20000.0 })
                    for (double q : { 0.1, 0.7071, 5.0, 20.0 })
                    {
                        if (! usesQ (c.shape) && q != 0.7071) continue;
                        accuracy (band (c.shape, f0, 12.0, q, (Slope) s), 44100.0, c.floorDb, w40, w48);
                        ++designs;
                    }
                for (int k = 0; k < 30; ++k)
                {
                    const double f0 = k % 2 == 0 ? logUniform (rng, 20.0, 20000.0) : logUniform (rng, 5000.0, 20000.0);
                    accuracy (band (c.shape, f0, uniform (-24.0, 24.0), logUniform (rng, 0.1, 20.0), (Slope) s), kAccuracyRates[k % 4], c.floorDb, w40, w48);
                    ++designs;
                }
            }
            std::printf ("    %s (%d designs%s, above %.0f dB)\n", kShapeNames[(int) c.shape], designs,
                         slopes == kNumSlopes ? ", all slopes" : (slopes > 1 ? ", slopes up to 48 dB/oct" : ""), c.floorDb);
            w40.print ("worst up to 0.4 fs:");
            w48.print ("worst 0.4 .. 0.48 fs:");
            char what[128];
            std::snprintf (what, sizeof (what), "%s%s above %.0f dB: %.2g dB up to 0.4 fs, %.2g dB up to 0.48 fs", kShapeNames[(int) c.shape],
                           c.slopes < kNumSlopes && c.slopes > 1 ? " (<= 48 dB/oct)" : "", c.floorDb, c.tol40, c.tol48);
            testkit::check (w40.e <= c.tol40 && w48.e <= c.tol48, what, "%.4f / %.4f dB", w40.e, w48.e);
        }
    }

    //------------------------------------------------------------------------------------------------------------------
    std::printf ("\nCuts: corner and ultimate slope (digital)\n");
    {
        double eCorner = 0.0, eSlope = 0.0;
        BandSpec wc, ws;
        double wcFs = 0.0;
        for (int s = 0; s < kNumSlopes; ++s)
            for (Shape sh : { Shape::lowCut, Shape::highCut })
                for (double fs : kAccuracyRates)
                    for (double f0 : { 20.0, 100.0, 1000.0, 5000.0, 0.15 * fs, std::min (0.299 * fs, kMaxFreqHz) })
                    {
                        const BandSpec b = band (sh, f0, 0.0, kButterworthQ, (Slope) s);
                        SectionList l;
                        designDigital (b, fs, l);
                        const double e = std::abs (digitalDb (l, f0, fs) + 10.0 * std::log10 (2.0));
                        if (e > eCorner) { eCorner = e; wc = b; wcFs = fs; }
                    }
        // ultimate slope: per octave deep in the stop band (low cut: f0/16 .. f0/32; high cut: 16 f0 .. 32 f0)
        for (int s = 0; s < kNumSlopes; ++s)
            for (Shape sh : { Shape::lowCut, Shape::highCut })
                for (double fs : { 48000.0, 192000.0 })
                {
                    const double f0 = sh == Shape::lowCut ? 3000.0 : 150.0;
                    const BandSpec b = band (sh, f0, 0.0, kButterworthQ, (Slope) s);
                    SectionList l;
                    designDigital (b, fs, l);
                    const double fa = sh == Shape::lowCut ? f0 / 16.0 : 16.0 * f0, fb = sh == Shape::lowCut ? f0 / 32.0 : 32.0 * f0;
                    const double perOct = digitalDb (l, fa, fs) - digitalDb (l, fb, fs);
                    const double e = std::abs (std::abs (perOct) - 6.0206 * slopeOrder ((Slope) s));
                    if (e > eSlope) { eSlope = e; ws = b; }
                }
        testkit::check (eCorner <= 0.1, "cut corner within 0.1 dB of -3 dB (Q 0.7071, f0 < 0.3 fs)", "worst %.4f dB (%s %s dB/oct, f0 %.0f, fs %.0f)",
                        eCorner, kShapeNames[(int) wc.shape], kSlopeNames[(int) wc.slope], wc.freq, wcFs);
        testkit::check (eSlope <= 1.0, "cut ultimate slope within +-1 dB/oct of 6N", "worst %.4f dB/oct (%s %s dB/oct)", eSlope, kShapeNames[(int) ws.shape], kSlopeNames[(int) ws.slope]);
    }

    //------------------------------------------------------------------------------------------------------------------
    std::printf ("\nStability: all poles inside the unit circle (44.1 .. 384 kHz, every shape and slope)\n");
    {
        double worstR = 0.0;
        BandSpec wb;
        double wFs = 0.0;
        long designs = 0;
        bool finiteAll = true;
        auto probe = [&] (const BandSpec& b, double fs)
        {
            SectionList l;
            designDigital (b, fs, l);
            const double r = maxPoleRadius (l);
            finiteAll = finiteAll && finiteList (l);
            if (! (r <= worstR)) { worstR = r; wb = b; wFs = fs; }
            ++designs;
        };
        for (int sh = 0; sh < kNumShapes; ++sh)
            for (int s = 0; s < kNumSlopes; ++s)
            {
                if (! usesSlope ((Shape) sh) && s != (int) Slope::db12) continue;
                for (double fs : kStabilityRates)
                    for (double f0 : { 10.0, 20.0, 200.0, 2000.0, 12000.0, 20000.0, 30000.0 })
                        for (double g : { -30.0, -6.0, 0.0, 12.0, 30.0 })
                            for (double q : { 0.025, 0.1, 0.7071, 4.0, 40.0 })
                            {
                                if (! usesGain ((Shape) sh) && g != 12.0) continue;
                                probe (band ((Shape) sh, f0, g, q, (Slope) s), fs);
                            }
            }
        for (int k = 0; k < 6000; ++k)
        {
            const BandSpec b = band ((Shape) (k % kNumShapes), logUniform (rng, 10.0, 30000.0), uniform (-30.0, 30.0),
                                     logUniform (rng, 0.025, 40.0), (Slope) ((k / kNumShapes) % kNumSlopes));
            probe (b, kStabilityRates[(size_t) (k % 7)]);
        }
        testkit::check (worstR < 1.0 && finiteAll, "max pole radius < 1, coefficients finite", "%ld designs, max radius 1 - %.2e (%s, f0 %.0f, G %+.0f, Q %.3f, %s dB/oct, fs %.0f)",
                        designs, 1.0 - worstR, kShapeNames[(int) wb.shape], wb.freq, wb.gainDb, wb.q, kSlopeNames[(int) wb.slope], wFs);
        SectionList l;
        designDigital (band (Shape::bell, 10.0, 30.0, 40.0), 384000.0, l);
        const double rLow = maxPoleRadius (l);
        designDigital (band (Shape::bell, 30000.0, 30.0, 40.0), 44100.0, l);
        const double rHigh = maxPoleRadius (l);
        testkit::check (rLow < 1.0 && rHigh < 1.0, "extremes: bell 10 Hz @ 384 kHz and 30 kHz @ 44.1 kHz (Q 40, +30 dB)", "radii 1 - %.2e, 1 - %.2e", 1.0 - rLow, 1.0 - rHigh);
    }

    //------------------------------------------------------------------------------------------------------------------
    std::printf ("\nAbove 0.49 fs\n");
    {
        const double fs = 44100.0;
        // a notch or band pass above 0.49 fs is designed at 0.49 fs (its gain never exceeds 0 dB)
        bool same = true;
        for (Shape sh : { Shape::notch, Shape::bandPass })
        {
            SectionList a, b;
            designDigital (band (sh, 30000.0, 9.0, 2.0, Slope::db24), fs, a);
            designDigital (band (sh, kMaxDesignFraction * fs, 9.0, 2.0, Slope::db24), fs, b);
            same = same && sameList (a, b);
        }
        testkit::check (same, "notch / band pass above 0.49 fs design as f0 = 0.49 fs", "30 kHz at 44.1 kHz -> %.0f Hz", kMaxDesignFraction * fs);
        // every other shape follows its prototype at its own frequency (what the display draws), and a resonance
        // above Nyquist never rings at 0.49 fs
        double worst = 0.0, worstOver = -1.0e9;
        int worstShape = -1, overShape = -1, overSlope = -1; double worstF = 0.0, worstQ = 0.0, overF = 0.0, overQ = 0.0;
        for (int sh = 0; sh < kNumShapes; ++sh)
        {
            const Shape shape = (Shape) sh;
            if (shape == Shape::notch || shape == Shape::bandPass || shape == Shape::flatTilt) continue;
            for (double f0 : { 22000.0, 23000.0, 26000.0, 30000.0 })
                for (double q : { 0.7, 2.0, 10.0, 40.0 })
                    for (Slope sl : { Slope::db12, Slope::db24, Slope::db96 })
                    {
                        const BandSpec b = band (shape, f0, 12.0, q, sl);
                        SectionList d;
                        designDigital (b, fs, d);
                        double maxA = -1.0e9, maxD = -1.0e9;
                        for (double f = 20.0; f <= 0.5 * fs; f *= 1.02)
                        {
                            const double ad = analogDb (b, f), dd = digitalDb (d, f, fs);
                            maxA = std::max (maxA, ad); maxD = std::max (maxD, dd);
                            // stop bands below -60 dB carry no audible error (the design's own floor)
                            const double err = std::abs (std::max (dd, -60.0) - std::max (ad, -60.0));
                            if (f <= 0.4 * fs && err > worst) { worst = err; worstShape = sh; worstF = f0; worstQ = q; }
                        }
                        maxD = std::max (maxD, digitalDb (d, 0.5 * fs, fs));
                        maxA = std::max (maxA, analogDb (b, 0.5 * fs));
                        if (maxD - maxA > worstOver) { worstOver = maxD - maxA; overShape = sh; overF = f0; overQ = q; overSlope = (int) sl; }
                    }
        }
        testkit::check (worst < 0.5, "above 0.49 fs: digital follows the prototype at f0", "worst %.3f dB up to 0.4 fs (shape %d, f0 %.0f, Q %.1f)", worst, worstShape, worstF, worstQ);
        testkit::check (worstOver < 1.0, "above 0.49 fs: no peak above the prototype's in-band maximum", "worst %.3f dB over (shape %d, f0 %.0f, Q %.1f, slope %d)", worstOver, overShape, overF, overQ, overSlope);
        SectionList hc;
        designDigital (band (Shape::highCut, 30000.0, 0.0, kButterworthQ, Slope::db12), fs, hc);
        const double g1k = digitalDb (hc, 1000.0, fs), g10k = digitalDb (hc, 10000.0, fs);
        testkit::check (std::abs (g1k) < 0.01 && std::abs (g10k) < 0.3, "high cut above Nyquist passes the audio band", "1 kHz %.4f dB, 10 kHz %.3f dB", g1k, g10k);
        SectionList bl;
        const BandSpec bell = band (Shape::bell, 30000.0, 12.0, 1.0);
        designDigital (bell, fs, bl);
        double e = 0.0;
        for (double f = 1000.0; f <= 0.48 * fs; f *= 1.05) e = std::max (e, std::abs (digitalDb (bl, f, fs) - analogDb (bell, f)));
        testkit::check (e < 0.5, "bell above Nyquist: its analog tail", "worst %.4f dB vs analog at 30 kHz (1 kHz .. 0.48 fs)", e);
    }

    //------------------------------------------------------------------------------------------------------------------
    std::printf ("\nBrickwall\n");
    {
        bool same = true;
        for (Shape sh : { Shape::lowCut, Shape::highCut })
            for (double fs : { 44100.0, 96000.0 })
            {
                SectionList a, b;
                designDigital (band (sh, 3000.0, 0.0, kButterworthQ, Slope::brickwall), fs, a);
                designDigital (band (sh, 3000.0, 0.0, kButterworthQ, Slope::db96), fs, b);
                same = same && sameList (a, b);
            }
        testkit::check (same, "IIR brickwall cut = 16th-order Butterworth (96 dB/oct)", "");
        const double f0 = 1000.0, edge = std::pow (2.0, 0.5 / 24.0);
        const BandSpec lc = band (Shape::lowCut, f0, 0.0, 1.0, Slope::brickwall), hcut = band (Shape::highCut, f0, 0.0, 1.0, Slope::brickwall);
        const double below = linearPhaseMagnitude (lc, f0 / edge * 0.999), above = linearPhaseMagnitude (lc, f0 * edge * 1.001);
        const double mid = linearPhaseMagnitude (lc, f0), quarter = linearPhaseMagnitude (lc, f0 * std::pow (2.0, -0.25 / 24.0));
        testkit::check (below == 0.0 && above == 1.0 && std::abs (mid - 0.5) < 1.0e-12 && std::abs (quarter - (0.5 - 0.5 * std::cos (kPi * 0.25))) < 1.0e-9,
                        "linear-phase brickwall: 0 / raised cosine 1/24 oct / 1", "low cut: %.3f below, %.3f at f0, %.3f above", below, mid, above);
        testkit::check (std::abs (linearPhaseMagnitude (hcut, f0 / edge * 0.999) - 1.0) < 1.0e-12 && linearPhaseMagnitude (hcut, f0 * edge * 1.001) == 0.0,
                        "linear-phase brickwall high cut is the complement", "");
        const BandSpec ls = band (Shape::lowShelf, f0, -12.0, 1.0, Slope::brickwall);
        const double lsLow = gainToDb (linearPhaseMagnitude (ls, 300.0)), lsMid = gainToDb (linearPhaseMagnitude (ls, f0)), lsHigh = gainToDb (linearPhaseMagnitude (ls, 3000.0));
        testkit::check (std::abs (lsLow + 12.0) < 1.0e-9 && std::abs (lsMid + 6.0) < 1.0e-9 && std::abs (lsHigh) < 1.0e-12,
                        "linear-phase brickwall shelf steps G (G/2 at f0)", "%.2f / %.2f / %.2f dB", lsLow, lsMid, lsHigh);
        double lo = 0.0, hi = 0.0;
        {
            const double h = 0.5 / 2.0, r = std::sqrt (1.0 + h * h);
            lo = f0 * (r - h); hi = f0 * (r + h);
        }
        const BandSpec bp = band (Shape::bandPass, f0, 0.0, 2.0, Slope::brickwall), no = band (Shape::notch, f0, 0.0, 2.0, Slope::brickwall);
        testkit::check (linearPhaseMagnitude (bp, f0) == 1.0 && linearPhaseMagnitude (bp, lo / 1.1) == 0.0 && linearPhaseMagnitude (bp, hi * 1.1) == 0.0
                            && std::abs (linearPhaseMagnitude (bp, lo) - 0.5) < 1.0e-9 && linearPhaseMagnitude (no, f0) == 0.0 && linearPhaseMagnitude (no, hi * 1.1) == 1.0,
                        "linear-phase brickwall band pass / notch between the -3 dB edges", "edges %.1f / %.1f Hz (Q 2)", lo, hi);
        double eNon = 0.0;
        for (int sh = 0; sh < kNumShapes; ++sh)
            for (double f : { 50.0, 900.0, 7000.0 })
            {
                const BandSpec b = band ((Shape) sh, 1000.0, 6.0, 1.5, Slope::db24);
                eNon = std::max (eNon, std::abs (linearPhaseMagnitude (b, f) - std::abs (analogResponse (b, f))));
            }
        testkit::check (eNon < 1.0e-12, "linear-phase magnitude = |analog| for non-brickwall slopes", "worst %.1e", eNon);
    }

    //------------------------------------------------------------------------------------------------------------------
    std::printf ("\nDetector and audition regions\n");
    {
        const double fs = 48000.0, f0 = 1000.0;
        auto edges = [] (double q, double& lo, double& hi) { const double h = 0.5 / q, r = std::sqrt (1.0 + h * h); lo = 1000.0 * (r - h); hi = 1000.0 * (r + h); };
        double eBp = 0.0;
        for (Shape sh : { Shape::bell, Shape::notch, Shape::bandPass })
            for (double q : { 0.025, 0.3, 2.0, 12.0, 40.0 })
            {
                SectionList l;
                designDetector (band (sh, f0, 6.0, q), fs, l);
                const double qc = std::min (12.0, std::max (0.3, q));
                double lo = 0.0, hi = 0.0;
                edges (qc, lo, hi);
                eBp = std::max ({ eBp, std::abs (digitalDb (l, f0, fs)), std::abs (digitalDb (l, lo, fs) + 3.0103), std::abs (digitalDb (l, hi, fs) + 3.0103) });
            }
        // the detector is the plain matched design (no refinement: it only weights a level measurement)
        testkit::check (eBp < 0.1, "detector bell / notch / band pass: band pass, Q clamped 0.3 .. 12", "worst %.4f dB (0 dB at f0, -3 dB at the edges)", eBp);
        auto lowPassLike = [&] (const SectionList& l) { return digitalDb (l, 50.0, fs) > -0.01 && std::abs (digitalDb (l, f0, fs) + 3.0103) < 0.05 && digitalDb (l, 8.0 * f0, fs) < -35.0; };
        auto highPassLike = [&] (const SectionList& l) { return digitalDb (l, 20000.0, fs) > -0.05 && std::abs (digitalDb (l, f0, fs) + 3.0103) < 0.05 && digitalDb (l, f0 / 8.0, fs) < -35.0; };
        SectionList d1, d2, d3, d4, d5, d6;
        designDetector (band (Shape::lowShelf, f0, 6.0, 1.0), fs, d1);
        designDetector (band (Shape::lowCut, f0, 0.0, 1.0), fs, d2);
        designDetector (band (Shape::highShelf, f0, 6.0, 1.0), fs, d3);
        designDetector (band (Shape::highCut, f0, 0.0, 1.0), fs, d4);
        designDetector (band (Shape::tiltShelf, f0, 6.0, 1.0), fs, d5);
        designDetector (band (Shape::flatTilt, f0, 6.0, 1.0), fs, d6);
        testkit::check (lowPassLike (d1) && lowPassLike (d2), "detector low shelf / low cut: 2nd-order low pass at f0", "%.3f dB at f0, %.1f dB at 8 f0", digitalDb (d2, f0, fs), digitalDb (d2, 8.0 * f0, fs));
        testkit::check (highPassLike (d3) && highPassLike (d4), "detector high shelf / high cut: 2nd-order high pass at f0", "%.3f dB at f0, %.1f dB at f0/8", digitalDb (d4, f0, fs), digitalDb (d4, f0 / 8.0, fs));
        testkit::check (d5.n == 0 && d6.n == 0 && std::abs (digitalDb (d5, 3000.0, fs)) < 1.0e-12, "detector tilt / flat tilt: identity (full band)", "n = %d, %d", d5.n, d6.n);

        SectionList a1, a2, a3, a4, a5;
        designAudition (band (Shape::lowCut, f0, 0.0, 1.0), fs, a1);
        designAudition (band (Shape::highCut, f0, 0.0, 1.0), fs, a2);
        designAudition (band (Shape::lowShelf, f0, 6.0, 1.0), fs, a3);
        designAudition (band (Shape::bell, f0, 6.0, 20.0), fs, a4);
        designAudition (band (Shape::tiltShelf, f0, 6.0, 1.0), fs, a5);
        double lo = 0.0, hi = 0.0;
        edges (20.0, lo, hi);
        testkit::check (highPassLike (a1) && lowPassLike (a2), "audition low cut: high pass (pass band); high cut: low pass", "");
        testkit::check (lowPassLike (a3), "audition low shelf: low pass at f0 (the region it changes)", "");
        const double eA = std::max ({ std::abs (digitalDb (a4, f0, fs)), std::abs (digitalDb (a4, lo, fs) + 3.0103), std::abs (digitalDb (a4, hi, fs) + 3.0103) });
        testkit::check (eA < 0.05, "audition bell: band pass with the band's own Q (20, unclamped)", "worst %.4f dB", eA);
        testkit::check (a5.n == 0, "audition tilt: identity", "n = %d", a5.n);
    }

    //------------------------------------------------------------------------------------------------------------------
    std::printf ("\nNaN safety and out-of-range input\n");
    {
        const double nan = std::numeric_limits<double>::quiet_NaN(), inf = std::numeric_limits<double>::infinity();
        const double bad[] = { nan, inf, -inf, 0.0, -5.0, 1.0e300 };
        bool ok = true;
        int cases = 0;
        for (double v : bad)
            for (int field = 0; field < 4; ++field)
                for (int sh = -1; sh <= kNumShapes; ++sh)
                {
                    BandSpec b = band ((Shape) sh, 1000.0, 6.0, 1.0, (Slope) ((sh + 3) % 12 - 1));
                    double fs = 48000.0;
                    if (field == 0) b.freq = v;
                    if (field == 1) b.gainDb = v;
                    if (field == 2) b.q = v;
                    if (field == 3) fs = v;
                    SectionList l, d, a;
                    designDigital (b, fs, l);
                    designDetector (b, fs, d);
                    designAudition (b, fs, a);
                    const double resp = std::abs (digitalResponse (l, v, fs)) + std::abs (digitalResponse (l, 1000.0, fs));
                    const double an = std::abs (analogResponse (b, v)) + std::abs (analogResponse (b, 1000.0));
                    const double lp = linearPhaseMagnitude (b, v) + linearPhaseMagnitude (b, 1000.0);
                    ok = ok && finiteList (l) && finiteList (d) && finiteList (a) && maxPoleRadius (l) < 1.0 && maxPoleRadius (d) < 1.0
                         && maxPoleRadius (a) < 1.0 && std::isfinite (resp) && std::isfinite (an) && std::isfinite (lp);
                    ++cases;
                }
        testkit::check (ok, "non-finite / out-of-range fields, rates and enums give finite, stable designs", "%d cases", cases);
        SectionList junk;
        junk.n = 99;
        const double r = std::abs (digitalResponse (junk, 1000.0, 48000.0));
        junk.n = -3;
        const double r2 = std::abs (digitalResponse (junk, 1000.0, 48000.0));
        testkit::check (std::isfinite (r) && r2 == 1.0, "digitalResponse clamps a corrupt section count", "n 99 -> %.3f, n -3 -> %.3f", r, r2);
    }

    //------------------------------------------------------------------------------------------------------------------
    std::printf ("\nTime domain\n");
    {
        // the Tdf2 cascade's impulse response, transformed at a few frequencies, equals digitalResponse
        double worst = 0.0;
        const double fs = 48000.0;
        const BandSpec specs[] = { band (Shape::bell, 9000.0, 9.0, 3.0), band (Shape::highShelf, 15000.0, -12.0, 1.5, Slope::db36),
                                   band (Shape::lowCut, 200.0, 0.0, 2.0, Slope::db24), band (Shape::notch, 18000.0, 0.0, 4.0, Slope::db48),
                                   band (Shape::flatTilt, 1000.0, 10.0, 1.0) };
        for (const BandSpec& b : specs)
        {
            SectionList l;
            designDigital (b, fs, l);
            std::array<Tdf2, kMaxSections> st {};
            std::vector<double> h (48000);
            for (size_t i = 0; i < h.size(); ++i)
            {
                double x = i == 0 ? 1.0 : 0.0;
                for (int k = 0; k < l.n; ++k) x = st[(size_t) k].process (l.s[(size_t) k], x);
                h[i] = x;
            }
            for (double f : { 100.0, 1000.0, 9000.0, 17000.0, 21000.0 })
            {
                std::complex<double> acc (0.0, 0.0);
                for (size_t i = 0; i < h.size(); ++i) acc += h[i] * std::polar (1.0, -kTwoPi * f * (double) i / fs);
                const auto want = digitalResponse (l, f, fs);
                worst = std::max (worst, std::abs (acc - want) / std::max (1.0e-3, std::abs (want)));
            }
        }
        testkit::check (worst < 1.0e-6, "Tdf2 impulse response = digitalResponse (complex)", "worst relative error %.2e", worst);

        // phase (informative: magnitude-matched sections are minimum phase; the analog phase is too)
        SectionList l;
        const BandSpec b = band (Shape::bell, 5000.0, 12.0, 2.0);
        designDigital (b, fs, l);
        std::printf ("      phase, bell 5 kHz +12 dB Q 2 @ 48 kHz (digital - analog):");
        for (double f : { 1000.0, 5000.0, 10000.0, 18000.0 })
            std::printf ("  %.0f Hz %+.2f deg", f, std::arg (digitalResponse (l, f, fs) / analogResponse (b, f)) * 180.0 / kPi);
        std::printf ("\n");

        // extreme settings: two seconds of noise through the cascade stay finite and bounded
        bool finite = true;
        double peak = 0.0;
        const BandSpec extremes[] = { band (Shape::bell, 10.0, 30.0, 40.0), band (Shape::lowShelf, 10.0, 30.0, 40.0, Slope::db96),
                                      band (Shape::highCut, 30000.0, 0.0, 40.0, Slope::brickwall), band (Shape::bandPass, 25.0, 0.0, 40.0, Slope::db96),
                                      band (Shape::notch, 19000.0, 0.0, 0.025, Slope::db96), band (Shape::flatTilt, 10.0, 30.0, 1.0) };
        for (const BandSpec& e : extremes)
            for (double rate : { 44100.0, 384000.0 })
            {
                SectionList ll;
                designDigital (e, rate, ll);
                std::array<Tdf2, kMaxSections> st {};
                std::mt19937 nrng (3);
                testkit::Normal<double> nd (0.0, 0.1);
                for (int i = 0; i < (int) (2.0 * rate); ++i)
                {
                    double x = nd (nrng);
                    for (int k = 0; k < ll.n; ++k) x = st[(size_t) k].process (ll.s[(size_t) k], x);
                    finite = finite && std::isfinite (x);
                    peak = std::max (peak, std::abs (x));
                }
            }
        testkit::check (finite && peak < 1.0e4, "extreme bands: 2 s of noise stays finite and bounded", "peak %.1f (input sd 0.1)", peak);
    }

    //------------------------------------------------------------------------------------------------------------------
    std::printf ("\nContinuity, determinism, section counts\n");
    {
        // gain and frequency sweeps in small steps move the response in small steps (no jumps between designs):
        // the step of the digital response beyond the step of the analog one, below and above 0.4 fs (where the
        // accuracy tolerance is 0.1 / 0.5 dB, so two adjacent designs may differ by twice that at most)
        const double fs = 44100.0;
        double jumpLow = 0.0, jumpHigh = 0.0, jumpFLow = 0.0, jumpFHigh = 0.0;
        auto excess = [&] (const SectionList& l, const SectionList& prev, const BandSpec& b, const BandSpec& bPrev, double& lowOut, double& highOut)
        {
            for (double f = 20.0; f < 0.48 * fs; f *= 1.02)
            {
                const double e = std::abs ((digitalDb (l, f, fs) - digitalDb (prev, f, fs)) - (analogDb (b, f) - analogDb (bPrev, f)));
                double& out = f <= 0.4 * fs ? lowOut : highOut;
                out = std::max (out, e);
            }
        };
        for (Shape sh : { Shape::bell, Shape::highShelf, Shape::lowShelf })
        {
            SectionList prev;
            BandSpec bPrev;
            bool first = true;
            for (double g = -24.0; g <= 24.0; g += 0.25)
            {
                SectionList l;
                const BandSpec b = band (sh, 14000.0, g, 1.2, Slope::db24);
                designDigital (b, fs, l);
                if (! first) excess (l, prev, b, bPrev, jumpLow, jumpHigh);
                prev = l;
                bPrev = b;
                first = false;
            }
        }
        {
            SectionList prev;
            BandSpec bPrev;
            bool first = true;
            for (double f0 = 8000.0; f0 <= 21000.0; f0 *= 1.002)
            {
                SectionList l;
                const BandSpec b = band (Shape::bell, f0, 12.0, 3.0);
                designDigital (b, fs, l);
                if (! first) excess (l, prev, b, bPrev, jumpFLow, jumpFHigh);
                prev = l;
                bPrev = b;
                first = false;
            }
        }
        testkit::check (jumpLow < 0.1 && jumpFLow < 0.1 && jumpHigh < 0.5 && jumpFHigh < 0.5, "small parameter steps give small response steps (beyond the analog step)",
                        "gain 0.25 dB steps: %.3f / %.3f dB; f0 0.2 %% steps: %.3f / %.3f dB (<= 0.4 fs / 0.4 .. 0.48 fs)", jumpLow, jumpHigh, jumpFLow, jumpFHigh);

        SectionList zero;
        designDigital (band (Shape::bell, 3000.0, 0.0, 2.0), 48000.0, zero);
        double eZero = 0.0;
        for (double f = 20.0; f < 24000.0; f *= 1.1) eZero = std::max (eZero, std::abs (std::abs (digitalResponse (zero, f, 48000.0)) - 1.0));
        testkit::check (eZero < 1.0e-12, "0 dB bell is exactly flat", "worst %.1e", eZero);

        // determinism: the same band gives bitwise the same sections, whatever was designed before
        bool same = true;
        for (int k = 0; k < 200 && same; ++k)
        {
            const BandSpec b = band ((Shape) (k % kNumShapes), logUniform (rng, 20.0, 20000.0), uniform (-24.0, 24.0), logUniform (rng, 0.1, 20.0), (Slope) (k % kNumSlopes));
            const double rate = kAccuracyRates[k % 4];
            SectionList x, y, other;
            designDigital (b, rate, x);
            designDigital (band (Shape::bell, 17000.0, 20.0, 0.2), rate, other);
            designDigital (b, rate, y);
            same = sameList (x, y);
        }
        testkit::check (same, "deterministic (bitwise) and stateless", "200 random bands");

        // section counts depend on shape and slope only (the filter-state layout never changes under a band)
        bool constant = true;
        std::printf ("      sections per shape (slopes 6 .. 96, brickwall):\n");
        for (int sh = 0; sh < kNumShapes; ++sh)
        {
            std::printf ("        %-10s", kShapeNames[sh]);
            for (int s = 0; s < kNumSlopes; ++s)
            {
                int n = -1;
                for (double rate : { 44100.0, 192000.0 })
                    for (double f0 : { 10.0, 1000.0, 19000.0, 30000.0 })
                        for (double g : { -30.0, 0.0, 30.0 })
                            for (double q : { 0.025, 0.7071, 40.0 })
                            {
                                SectionList l;
                                designDigital (band ((Shape) sh, f0, g, q, (Slope) s), rate, l);
                                if (n < 0) n = l.n;
                                constant = constant && l.n == n;
                            }
                std::printf (" %2d", n);
            }
            std::printf ("\n");
        }
        testkit::check (constant, "section count constant per shape and slope", "over f0, gain, Q and fs");
    }

    //------------------------------------------------------------------------------------------------------------------
    std::printf ("\nReal-time safety and CPU\n");
    {
        std::vector<BandSpec> specs;
        std::vector<double> rates;
        for (int k = 0; k < 3000; ++k)
        {
            specs.push_back (band ((Shape) (k % kNumShapes), logUniform (rng, 20.0, 20000.0), uniform (-24.0, 24.0), logUniform (rng, 0.1, 20.0),
                                   (Slope) ((k / kNumShapes) % kNumSlopes)));
            rates.push_back (kAccuracyRates[k % 4]);
        }
        std::vector<double> times (specs.size());
        double acc = 0.0;
        gAllocs = 0;
        gCounting = true;
        for (size_t k = 0; k < specs.size(); ++k)
        {
            SectionList l, d, a;
            times[k] = testkit::timeIt ([&] { designDigital (specs[k], rates[k], l); });
            designDetector (specs[k], rates[k], d);
            designAudition (specs[k], rates[k], a);
            acc += std::abs (digitalResponse (l, 1000.0, rates[k])) + std::abs (analogResponse (specs[k], 1000.0)) + linearPhaseMagnitude (specs[k], 1000.0)
                   + std::abs (digitalResponse (d, 1000.0, rates[k])) + std::abs (digitalResponse (a, 1000.0, rates[k]));
        }
        gCounting = false;
        testkit::check (gAllocs.load() == 0 && std::isfinite (acc), "no allocation (design, detector, audition, responses)", "%lld allocations", gAllocs.load());

        std::vector<double> sorted = times;
        std::sort (sorted.begin(), sorted.end());
        double sum = 0.0;
        for (double t : times) sum += t;
        const double mean = sum / (double) times.size(), p99 = sorted[sorted.size() * 99 / 100], worst = sorted.back();
        const double scale = testkit::cpuGateScale();
        testkit::check (mean < 150.0e-6 * scale && p99 < 1.5e-3 * scale && worst < 6.0e-3 * scale, "designDigital CPU (random bands, every shape and slope)",
                        "mean %.1f us, p99 %.0f us, max %.0f us (gates 150 / 1500 / 6000 us x %.1f)", mean * 1e6, p99 * 1e6, worst * 1e6, scale);
        double bellSum = 0.0;
        int bells = 0;
        for (size_t k = 0; k < specs.size(); ++k)
            if (specs[k].shape == Shape::bell) { bellSum += times[k]; ++bells; }
        const double matchedOnly = testkit::timeIt ([&]
        {
            for (int k = 0; k < 1000; ++k)
            {
                SectionList l;
                designDigital (band (Shape::bell, 100.0 + k, 6.0, 1.0), 48000.0, l);
                acc += l.s[0].b0;
            }
        }) / 1000.0;
        std::printf ("      bells: mean %.1f us; a low bell (matched sections only, no fit needed): %.2f us\n", bellSum / std::max (1, bells) * 1e6, matchedOnly * 1e6);
    }

    return testkit::summary();
}
