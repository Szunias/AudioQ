// SpectrumAnalyzer (Analyzer.h): calibration (a full-scale sine reads 0 dB in renderRaw within 0.5 dB at any
// frequency between bins: every order 10 .. 16, sample rates 44.1 .. 384 kHz from 20 Hz up to 20 kHz, and to 30 kHz
// from 88.2 kHz, every smoothing and level, up to 1.25 bins from DC and Nyquist; the display and dense / sparse
// render grids too), the sample-rate rule (bin width, ultrasonic aliases, the analysis top), white noise flat with
// 1/3-octave smoothing at every rate (renderRaw and display, at the predicted level; and the default ballistics),
// the peak-preserving smoothing (a tone over noise, a weak steady tone, a tone that jumps, the clean floor beside a
// full-scale tone and no sidelobes drawn as tones, two close tones, a weak tone beside a strong one, noise on a
// strong tone's leakage, tremolo sidebands, the rate of false tones on noise, the band energy kept in renderRaw), the
// display ballistics in audio time (a steady signal draws a steady line at any update rate; the wall clock takes over
// when the audio stops),
// tilt exact, decay rate, peak hold, resonance finder on pink noise + resonance (rates, orders, room modes at
// 45 .. 120 Hz at the default order and the UI's threshold, two resonances, no false positives on plain pink noise
// or silence), CPU per second at 48 .. 384 kHz and per frame, order switch and limit, update() return value,
// frequencies outside the spectrum, no allocation after prepare, NaN safety, determinism. Every check prints the
// measured value.
#include "TestKit.h"
#include "../../Source/dsp/Analyzer.h"

#include <array>
#include <atomic>
#include <cstdarg>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <new>

using namespace vernier::dsp;
using testkit::Vec;

//======================================================================================================================
// allocation counter (real-time safety: nothing may allocate after prepare)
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
#if defined (__GNUC__)
 #define ANALYZER_TEST_PRINTF __attribute__ ((format (printf, 2, 3)))
#else
 #define ANALYZER_TEST_PRINTF
#endif

/** Appends printf-style text to a fixed buffer, truncating at its end. */
template <size_t N>
static void appendf (char (&buf)[N], const char* fmt, ...) ANALYZER_TEST_PRINTF;

template <size_t N>
static void appendf (char (&buf)[N], const char* fmt, ...)
{
    const size_t len = std::strlen (buf);
    if (len + 1 >= N) return;
    va_list args;
    va_start (args, fmt);
    std::vsnprintf (buf + len, N - len, fmt, args);
    va_end (args);
}

static double ampOf (double db) { return std::pow (10.0, db / 20.0); }
static double toDbPow (double p) { return 10.0 * std::log10 (std::max (p, 1e-30)); }

static Vec sineWave (double fs, double hz, size_t len, double amp = 1.0, double phase = 0.3)
{
    Vec v (len);
    for (size_t i = 0; i < len; ++i) v[i] = (float) (amp * std::sin (2.0 * testkit::kPi * hz * (double) i / fs + phase));
    return v;
}

static Vec whiteNoise (size_t len, double rms, unsigned seed)
{
    std::mt19937 rng (seed);
    testkit::Normal<double> nd (0.0, 1.0);
    Vec v (len);
    for (auto& x : v) x = (float) (rms * nd (rng));
    return v;
}

/** Pink noise: Paul Kellet's refined filter (within 0.05 dB of -3 dB/oct above 9.2 Hz at 44.1 kHz). */
static Vec pinkNoise (size_t len, double gain, unsigned seed)
{
    std::mt19937 rng (seed);
    testkit::Normal<double> nd (0.0, 1.0);
    double b0 = 0, b1 = 0, b2 = 0, b3 = 0, b4 = 0, b5 = 0, b6 = 0;
    Vec v (len);
    for (auto& x : v)
    {
        const double w = nd (rng);
        b0 = 0.99886 * b0 + w * 0.0555179; b1 = 0.99332 * b1 + w * 0.0750759; b2 = 0.96900 * b2 + w * 0.1538520;
        b3 = 0.86650 * b3 + w * 0.3104856; b4 = 0.55000 * b4 + w * 0.5329522; b5 = -0.7616 * b5 - w * 0.0168980;
        x = (float) (gain * (b0 + b1 + b2 + b3 + b4 + b5 + b6 + w * 0.5362));
        b6 = w * 0.115926;
    }
    return v;
}

/** A resonance: RBJ cookbook peaking EQ (bell (s^2 + s A/Q + 1) / (s^2 + s / (A Q) + 1), bilinear), in place. */
static void resonate (Vec& v, double fs, double f0, double gainDb, double q)
{
    const double A = std::pow (10.0, gainDb / 40.0), w0 = 2.0 * testkit::kPi * f0 / fs, alpha = std::sin (w0) / (2.0 * q);
    const double a0 = 1.0 + alpha / A;
    const double b0 = (1.0 + alpha * A) / a0, b1 = -2.0 * std::cos (w0) / a0, b2 = (1.0 - alpha * A) / a0;
    const double a1 = -2.0 * std::cos (w0) / a0, a2 = (1.0 - alpha / A) / a0;
    double s1 = 0, s2 = 0;
    for (auto& x : v)
    {
        const double y = b0 * x + s1;
        s1 = b1 * x - a1 * y + s2;
        s2 = b2 * x - a2 * y;
        x = (float) y;
    }
}

/** Pushes x in chunks, one update per chunk (dt seconds each). */
static void feed (SpectrumAnalyzer& a, const Vec& x, size_t chunk, double dt)
{
    for (size_t i = 0; i < x.size(); i += chunk)
    {
        a.push (x.data() + i, (int) std::min (chunk, x.size() - i));
        a.update (dt);
    }
}

/** As the editor does: 1/60 s of audio and an update (1/60 s) per display frame. */
static void feedRealtime (SpectrumAnalyzer& a, const Vec& x, double fs) { feed (a, x, (size_t) std::lround (fs / 60.0), 1.0 / 60.0); }

static std::vector<double> logFreqs (double lo, double hi, int num)
{
    std::vector<double> f ((size_t) num);
    for (int i = 0; i < num; ++i) f[(size_t) i] = lo * std::pow (hi / lo, (double) i / (num - 1));
    return f;
}

static AnalyzerSettings settings (int order, double smoothing = 1.0 / 6.0, double tilt = 0.0, double decay = 30.0, bool hold = false)
{
    AnalyzerSettings s;
    s.fftOrder = order; s.smoothingOct = smoothing; s.tiltDbPerOct = tilt; s.decayDbPerSec = decay; s.peakHold = hold;
    return s;
}

static float readRaw (const SpectrumAnalyzer& a, double f) { float v; a.renderRaw (&f, 1, &v); return v; }
static float readShown (const SpectrumAnalyzer& a, double f) { float v; a.render (&f, 1, &v); return v; }

/** The largest reading over +-r bins around f (0.1-bin steps). */
static float peakNear (const SpectrumAnalyzer& a, double f, double bin, bool raw, double r = 1.0)
{
    float best = -999.0f;
    for (double j = -r; j <= r + 1e-9; j += 0.1) best = std::max (best, raw ? readRaw (a, f + j * bin) : readShown (a, f + j * bin));
    return best;
}

//======================================================================================================================
// The documented sample-rate rule (Analyzer.h, "Sample rate"): decimation by D from 128 kHz up to fa = fs / D, and
// N = 2^(fftOrder + e) at fa with e = round (log2 (fa / 48 kHz)); a decimated analysis reads up to 0.36 fa.
struct Rate { int D = 1; int e = 0; double fa = 48000.0; };
static Rate rateRule (double fs)
{
    Rate r;
    while (fs / r.D >= 128000.0) r.D *= 2;
    r.fa = fs / r.D;
    r.e = (int) std::lround (std::log2 (r.fa / 48000.0));
    return r;
}
static int frameLen (double fs, int order) { return 1 << (order + rateRule (fs).e); }
static double binHzOf (double fs, int order) { return rateRule (fs).fa / frameLen (fs, order); }
static double topHzOf (double fs) { const Rate r = rateRule (fs); return r.D > 1 ? 0.36 * r.fa : 0.5 * r.fa; }
/** White noise of RMS s at fs reads 10 log10 (12 s^2 / (D N)). */
static double noiseLevelDb (double fs, int order, double rms) { return toDbPow (12.0 * rms * rms / (rateRule (fs).D * (double) frameLen (fs, order))); }
/** Input samples per hop. */
static size_t hopInput (double fs, int order) { return (size_t) (frameLen (fs, order) / 4) * (size_t) rateRule (fs).D; }

//======================================================================================================================
// Calibration: a sine of a given level at f0, after one frame of pure sine
struct SineReading { double raw, peak, shown; };

static SineReading readSine (SpectrumAnalyzer& a, double fs, int order, double f0, double levelDb, double phase = 0.3)
{
    a.reset();
    const int n = frameLen (fs, order);
    // a frame and a hop of tone (the newest frame holds only tone: the decimators' start-up lies before it)
    const Vec x = sineWave (fs, f0, (size_t) (n + n / 4 + 64) * (size_t) rateRule (fs).D, ampOf (levelDb), phase);
    a.push (x.data(), (int) x.size());
    a.update (0.0);
    SineReading r;
    r.raw = readRaw (a, f0);
    r.shown = readShown (a, f0);   // the tests run with tilt 0
    // the peak of a dense render grid (0.1-bin steps over +-3 bins)
    const double bin = binHzOf (fs, order);
    std::array<double, 61> f {};
    std::array<float, 61> v {};
    for (int i = 0; i < 61; ++i) f[(size_t) i] = f0 + (i - 30) * 0.1 * bin;
    a.renderRaw (f.data(), 61, v.data());
    r.peak = *std::max_element (v.begin(), v.end());
    return r;
}

/** Worst errors over log-spaced frequencies 20 Hz .. top (20 kHz; 30 kHz from 88.2 kHz), each at bin offsets 0, 1/4,
    1/2, 3/4 and two phases. */
struct SweepResult { double raw = 0, peak = 0, shown = 0, worstHz = 0, top = 0; int cases = 0; };

static SweepResult sweep (double fs, int order, double smoothing, double levelDb = 0.0, int perDecade = 8)
{
    SpectrumAnalyzer a;
    a.prepare (fs, 15);
    a.setSettings (settings (order, smoothing));
    const double bin = binHzOf (fs, order);
    SweepResult s;
    s.top = std::min ({ fs >= 88200.0 ? 30000.0 : 20000.0, 0.45 * fs, topHzOf (fs) });
    const int steps = (int) std::ceil (std::log10 (s.top / 20.0) * perDecade);
    for (int i = 0; i <= steps; ++i)
    {
        const double base = 20.0 * std::pow (s.top / 20.0, (double) i / steps);
        for (double t : { 0.0, 0.25, 0.5, 0.75 })
        {
            const double f0 = (std::floor (base / bin) + t) * bin;
            if (f0 < 20.0 || f0 > s.top) continue;
            for (double ph : { 0.3, 1.9 })
            {
                const auto r = readSine (a, fs, order, f0, levelDb, ph);
                const double e = std::abs (r.raw - levelDb);
                if (e > s.raw) { s.raw = e; s.worstHz = f0; }
                s.peak = std::max (s.peak, std::abs (r.peak - levelDb));
                s.shown = std::max (s.shown, std::abs (r.shown - levelDb));
                ++s.cases;
            }
        }
    }
    return s;
}

static void testCalibration()
{
    std::printf ("Calibration: a full-scale sine reads 0 dB (peak) in renderRaw within 0.5 dB between bins, at every rate\n");
    struct Case { double fs; int order; };
    for (const Case c : { Case { 44100, 12 }, Case { 44100, 13 }, Case { 44100, 15 }, Case { 48000, 12 }, Case { 48000, 13 },
                          Case { 48000, 14 }, Case { 48000, 15 }, Case { 88200, 13 }, Case { 96000, 12 }, Case { 96000, 13 },
                          Case { 96000, 15 }, Case { 176400, 12 }, Case { 176400, 13 }, Case { 192000, 12 }, Case { 192000, 13 },
                          Case { 192000, 15 }, Case { 352800, 13 }, Case { 384000, 12 }, Case { 384000, 13 } })
    {
        const auto s = sweep (c.fs, c.order, 1.0 / 6.0, 0.0, c.fs > 50000 ? 6 : 8);
        char what[96];
        std::snprintf (what, sizeof (what), "sine reads 0 dB, fs %g order %d, 20 Hz .. %.0f kHz", c.fs, c.order, s.top / 1000.0);
        testkit::check (s.raw <= 0.5 && s.peak <= 0.5 && s.shown <= 0.5, what,
                        "%d tones (bin %.2f Hz): worst raw %.3f dB (at %.1f Hz), grid peak %.3f, display %.3f",
                        s.cases, binHzOf (c.fs, c.order), s.raw, s.worstHz, s.peak, s.shown);
    }

    // any fractional bin position (33 offsets across one bin, at several frequencies)
    {
        SpectrumAnalyzer a;
        a.prepare (48000, 15);
        a.setSettings (settings (13));
        const double bin = 48000.0 / 8192;
        double worst = 0, worstT = 0;
        for (double base : { 60.0, 1000.0, 7000.0, 17000.0 })
            for (int j = 0; j <= 32; ++j)
            {
                const double t = j / 32.0, f0 = (std::floor (base / bin) + t) * bin;
                const double e = std::abs (readSine (a, 48000, 13, f0, 0.0).raw);
                if (e > worst) { worst = e; worstT = t; }
            }
        testkit::check (worst <= 0.5, "any position between bins (1/32-bin steps)", "worst %.3f dB at offset %.3f bin", worst, worstT);
    }

    // the extreme orders and rates, down to 1.25 bins from DC and up to 1.25 bins from Nyquist (closer, a real
    // tone interferes with its own mirror image inside the window's main lobe: documented, printed). A decimated
    // analysis (192 kHz) has no Nyquist edge: it ends at its analysis top (tested with the rate rule)
    {
        struct Edge { double fs; int order; bool nyquist; };
        for (const Edge c : { Edge { 48000, 10, true }, Edge { 48000, 16, true }, Edge { 96000, 12, true }, Edge { 192000, 12, false } })
        {
            SpectrumAnalyzer a;
            a.prepare (c.fs, 16);
            a.setSettings (settings (c.order));
            const int n = frameLen (c.fs, c.order), last = n / 2;
            const double bin = binHzOf (c.fs, c.order);
            double worst = 0, worstNear = 0;
            int cases = 0;
            const auto measure = [&] (double xb)
            {
                for (double ph : { 0.0, 0.7, 1.9 })
                {
                    const double e = std::abs (readSine (a, c.fs, c.order, xb * bin, 0.0, ph).raw);
                    const double dist = std::min (xb, last - xb);
                    if (dist >= 1.25) { worst = std::max (worst, e); ++cases; }
                    else worstNear = std::max (worstNear, e);
                }
            };
            for (double xb = 0.5; xb <= 12.0; xb += 0.25) measure (xb);
            if (c.nyquist)
                for (double xb = last - 12.0; xb <= last - 0.5; xb += 0.25) measure (xb);
            char what[96];
            std::snprintf (what, sizeof (what), "near DC%s, fs %g order %d (bin %.2f Hz)", c.nyquist ? " and Nyquist" : "", c.fs, c.order, bin);
            testkit::check (worst <= 0.5, what, "%d tones >= 1.25 bins from the edges: worst %.3f dB (closer: up to %.2f dB)", cases, worst, worstNear);
        }
    }

    // every smoothing: the peak-preserving smoothing keeps tones at their level
    for (double sm : { 0.0, 1.0 / 24.0, 1.0 / 3.0, 1.0, 2.0 })
    {
        const auto s = sweep (48000, 13, sm);
        char what[96];
        std::snprintf (what, sizeof (what), "sine reads 0 dB with smoothing %.3f oct", sm);
        testkit::check (s.raw <= 0.5 && s.peak <= 0.5 && s.shown <= 0.5, what,
                        "%d tones: worst raw %.3f dB (at %.1f Hz), grid peak %.3f, display %.3f", s.cases, s.raw, s.worstHz, s.peak, s.shown);
    }

    // level linearity
    for (double level : { -20.0, -60.0, -100.0 })
    {
        const auto s = sweep (48000, 13, 1.0 / 6.0, level, 4);
        char what[96];
        std::snprintf (what, sizeof (what), "a %.0f dBFS sine reads %.0f dB", level, level);
        testkit::check (s.raw <= 0.5 && s.shown <= 0.5, what, "%d tones: worst raw error %.3f dB, display %.3f", s.cases, s.raw, s.shown);
    }

    // a tone between the points of a sparse display grid (128 points, 20 Hz .. 20 kHz: 13 points / octave) is
    // still drawn at its level (each point takes the maximum over its cell)
    {
        SpectrumAnalyzer a;
        a.prepare (48000, 15);
        a.setSettings (settings (13, 1.0 / 6.0));
        const auto grid = logFreqs (20, 20000, 128);
        std::vector<float> v (grid.size());
        double worst = 0;
        for (double f0 : { 77.7, 1234.5, 5555.5, 14321.0 })
        {
            readSine (a, 48000, 13, f0, 0.0);
            a.renderRaw (grid.data(), (int) grid.size(), v.data());
            worst = std::max (worst, std::abs ((double) *std::max_element (v.begin(), v.end())));
            a.render (grid.data(), (int) grid.size(), v.data());
            worst = std::max (worst, std::abs ((double) *std::max_element (v.begin(), v.end())));
        }
        testkit::check (worst <= 0.5, "tone between sparse display points keeps its level", "128-point grid: worst peak error %.3f dB", worst);
    }
}

//======================================================================================================================
// The sample-rate rule: the resolution in Hz follows fftOrder at every rate, a decimated analysis ends at its top,
// and no ultrasonic tone aliases into it
static void testSampleRates()
{
    std::printf ("Sample-rate independence\n");

    // the displayed width of a tone (within 20 dB of its peak) is the same at every rate (it follows the bin width)
    {
        const auto widthHz = [] (double fs)
        {
            SpectrumAnalyzer a;
            a.prepare (fs, 15);
            a.setSettings (settings (13, 1.0 / 6.0, 0.0, 1000.0));
            readSine (a, fs, 13, 1000.3, 0.0);
            std::vector<double> f;
            for (double x = 1000.3 - 60.0; x <= 1000.3 + 60.0; x += 0.25) f.push_back (x);
            std::vector<float> v (f.size());
            a.render (f.data(), (int) f.size(), v.data());
            const float top = *std::max_element (v.begin(), v.end());
            return 0.25 * (double) std::count_if (v.begin(), v.end(), [top] (float y) { return y >= top - 20.0f; });
        };
        const double w48 = widthHz (48000);
        double worst = 0;
        char detail[256] = "48 kHz: ";
        appendf (detail, "%.2f Hz", w48);
        for (double fs : { 44100.0, 96000.0, 192000.0, 384000.0 })
        {
            const double w = widthHz (fs);
            worst = std::max (worst, std::abs (std::log2 (w / w48)));
            appendf (detail, "; %g: %.2f Hz", fs, w);
        }
        testkit::check (worst <= 0.5, "order 13 resolves the same in Hz at 44.1 .. 384 kHz", "tone width (20 dB): %s", detail);
    }

    // a decimated analysis reads the floor above its top (0.36 fa), and no full-scale ultrasonic tone (0.40 fa .. the
    // host's Nyquist) reads more than -120 dB inside it
    for (double fs : { 192000.0, 384000.0 })
    {
        const Rate r = rateRule (fs);
        SpectrumAnalyzer a;
        a.prepare (fs, 15);
        a.setSettings (settings (13));
        const auto f = logFreqs (20, 0.36 * r.fa, 1500);
        std::vector<float> v (f.size());
        double worst = -999, worstAt = 0, worstSrc = 0;
        for (double src = 0.40 * r.fa; src < 0.5 * fs; src *= 1.04)
        {
            a.reset();
            const Vec x = sineWave (fs, src, (size_t) (fs * 0.4));
            a.push (x.data(), (int) x.size());
            a.update (0.0);
            a.renderRaw (f.data(), (int) f.size(), v.data());
            for (size_t k = 0; k < f.size(); ++k)
                if (v[k] > worst) { worst = v[k]; worstAt = f[k]; worstSrc = src; }
        }
        readSine (a, fs, 13, 0.30 * r.fa, 0.0);
        const double inside = readRaw (a, 0.30 * r.fa), above = readRaw (a, 0.37 * r.fa);
        char what[96];
        std::snprintf (what, sizeof (what), "fs %g: decimated %d x to %g kHz, no ultrasonic alias", fs, r.D, r.fa / 1000.0);
        testkit::check (worst <= -120.0 && std::abs (inside) <= 0.5 && above == SpectrumAnalyzer::kFloorDb, what,
                        "tones %.0f .. %.0f kHz read <= %.1f dB below %.1f kHz (worst at %.0f Hz from %.0f Hz); a %.1f kHz tone %.2f dB, %.1f kHz: %.0f dB",
                        0.40 * r.fa / 1000.0, fs / 2000.0, worst, 0.36 * r.fa / 1000.0, worstAt, worstSrc, 0.30 * r.fa / 1000.0, inside, 0.37 * r.fa / 1000.0, above);
    }
}

//======================================================================================================================
// White noise: flat (+-1 dB) with 1/3-octave smoothing, at the predicted level 10 log10 (12 s^2 / (D N))
static void noiseFlatness (double fs, int order, double seconds, unsigned seed)
{
    const double rms = 0.25;
    const auto f = logFreqs (20, 20000, 241);
    const size_t hop = hopInput (fs, order);
    SpectrumAnalyzer a;
    a.prepare (fs, 15);
    a.setSettings (settings (order, 1.0 / 3.0, 0.0, 1000.0));   // fast decay: the display shows each frame
    const Vec x = whiteNoise ((size_t) (fs * seconds), rms, seed);
    std::vector<double> sumRaw (f.size(), 0.0), sumShown (f.size(), 0.0);
    std::vector<float> v (f.size());
    int frames = 0;
    for (size_t i = 0; i + hop <= x.size(); i += hop)
    {
        a.push (x.data() + i, (int) hop);   // one hop per update: exactly one frame each
        a.update ((double) hop / fs);
        if (i < 4 * hop) continue;   // warm-up: the first frames still hold the initial silence
        a.renderRaw (f.data(), (int) f.size(), v.data());
        for (size_t k = 0; k < f.size(); ++k) sumRaw[k] += std::pow (10.0, v[k] / 10.0);
        a.render (f.data(), (int) f.size(), v.data());
        for (size_t k = 0; k < f.size(); ++k) sumShown[k] += std::pow (10.0, v[k] / 10.0);
        ++frames;
    }
    auto spread = [&] (const std::vector<double>& sum, double& mean, double& lo, double& hi)
    {
        mean = 0; lo = 1e9; hi = -1e9;
        for (double s : sum) mean += toDbPow (s / frames) / (double) sum.size();
        for (double s : sum) { lo = std::min (lo, toDbPow (s / frames) - mean); hi = std::max (hi, toDbPow (s / frames) - mean); }
    };
    double mean, lo, hi, meanS, loS, hiS;
    spread (sumRaw, mean, lo, hi);
    spread (sumShown, meanS, loS, hiS);
    const double expected = noiseLevelDb (fs, order, rms);
    char what[96];
    std::snprintf (what, sizeof (what), "white noise flat, at its level, fs %g order %d (1/3 oct)", fs, order);
    testkit::check (lo >= -1.0 && hi <= 1.0 && std::abs (mean - expected) <= 0.5 && loS >= -1.0 && hiS <= 1.0 && std::abs (meanS - mean) <= 0.5, what,
                    "%d frames, 20 Hz .. 20 kHz: raw %+.2f / %+.2f dB around %.2f dB (12 s^2 / (D N): %.2f), display %+.2f / %+.2f around %.2f",
                    frames, lo, hi, mean, expected, loS, hiS, meanS);
}

/** The display of white noise with the default ballistics (30 dB/s, updates at 60 Hz): mean drawn dB per point. */
static void noiseBallistics (double fs, int order, double smoothing, double seconds, double loLimit, double hiLimit)
{
    const double rms = 0.25;
    const auto f = logFreqs (20, 20000, 241);
    SpectrumAnalyzer a;
    a.prepare (fs, 15);
    a.setSettings (settings (order, smoothing, 0.0, 30.0));
    const Vec x = whiteNoise ((size_t) (fs * seconds), rms, 17u);
    std::vector<double> sum (f.size(), 0.0), sq (f.size(), 0.0);
    std::vector<float> v (f.size());
    int count = 0;
    const size_t chunk = (size_t) std::lround (fs / 60.0);
    for (size_t i = 0; i + chunk <= x.size(); i += chunk)
    {
        a.push (x.data() + i, (int) chunk);
        a.update (1.0 / 60.0);
        if (i < (size_t) fs * 2) continue;
        a.render (f.data(), (int) f.size(), v.data());
        for (size_t k = 0; k < f.size(); ++k) { sum[k] += v[k]; sq[k] += (double) v[k] * v[k]; }
        ++count;
    }
    const double expected = noiseLevelDb (fs, order, rms);
    double lo = 1e9, hi = -1e9, sdMax = 0, sdHi = 0, mean = 0;
    for (size_t k = 0; k < f.size(); ++k)
    {
        const double m = sum[k] / count, sd = std::sqrt (std::max (0.0, sq[k] / count - m * m));
        lo = std::min (lo, m - expected); hi = std::max (hi, m - expected);
        mean += (m - expected) / (double) f.size();
        sdMax = std::max (sdMax, sd);
        if (f[k] >= 1000.0) sdHi = std::max (sdHi, sd);
    }
    char what[96];
    std::snprintf (what, sizeof (what), "noise, default ballistics: fs %g order %d, %.3f oct", fs, order, smoothing);
    testkit::check (lo >= loLimit && hi <= hiLimit, what, "drawn %+.2f .. %+.2f dB (mean %+.2f) from the calibrated level; jitter (sd) <= %.2f dB, above 1 kHz <= %.2f",
                    lo, hi, mean, sdMax, sdHi);
}

static void testWhiteNoise()
{
    std::printf ("White noise reads flat with 1/3-octave smoothing\n");
    noiseFlatness (48000, 13, 40, 24u);
    noiseFlatness (48000, 15, 90, 26u);
    for (double fs : { 176400.0, 192000.0, 384000.0 })
        for (int order : { 12, 13 })
            noiseFlatness (fs, order, order == 12 ? 12 : 20, 30u + (unsigned) order);

    // with the default ballistics (30 dB/s fall, updates at 60 Hz) the display rides the upper envelope of each
    // frame's fluctuation, which is larger where a band holds few bins: measured as the mean of the drawn dB. The
    // ballistics run in audio time, so the level does not sag between frames at any order or rate
    noiseBallistics (48000, 13, 1.0 / 6.0, 30, -1.0, 2.5);
    noiseBallistics (48000, 15, 1.0 / 3.0, 30, -1.0, 2.0);
    noiseBallistics (192000, 13, 1.0 / 3.0, 20, -1.0, 2.0);
    noiseBallistics (384000, 13, 1.0 / 3.0, 20, -1.0, 2.0);
}

//======================================================================================================================
// Peak-preserving smoothing: a tone over noise keeps its level; the display floor around it is the noise floor
static void testToneOverNoise()
{
    std::printf ("Tones over noise (1/3-octave smoothing)\n");
    const double fs = 48000, rms = 0.01, f0 = 5003.7, toneDb = -20.0;
    const int n = 8192, hop = n / 4;
    const double dt = hop / fs;
    SpectrumAnalyzer a;
    a.prepare (fs, 15);
    a.setSettings (settings (13, 1.0 / 3.0, 0.0, 1000.0));
    Vec x = whiteNoise ((size_t) (fs * 20), rms, 5u);
    const Vec s = sineWave (fs, f0, x.size(), ampOf (toneDb));
    for (size_t i = 0; i < x.size(); ++i) x[i] += s[i];
    const std::array<double, 3> f { f0, f0 * std::exp2 (-1.0 / 12.0), f0 * std::exp2 (1.0 / 12.0) };
    std::array<double, 3> raw {}, shown {};
    int frames = 0;
    for (size_t i = 0; i + (size_t) hop <= x.size(); i += (size_t) hop)
    {
        a.push (x.data() + i, hop);
        a.update (dt);
        if (i < (size_t) n) continue;
        for (size_t k = 0; k < 3; ++k)
        {
            raw[k] += std::pow (10.0, readRaw (a, f[k]) / 10.0);
            shown[k] += std::pow (10.0, readShown (a, f[k]) / 10.0);
        }
        ++frames;
    }
    for (size_t k = 0; k < 3; ++k) { raw[k] = toDbPow (raw[k] / frames); shown[k] = toDbPow (shown[k] / frames); }
    const double floorDb = toDbPow (12.0 * rms * rms / n);
    testkit::check (std::abs (raw[0] - toneDb) <= 0.5 && std::abs (shown[0] - toneDb) <= 0.5, "a -20 dB tone over noise reads -20 dB",
                    "renderRaw %.2f dB, display %.2f dB", raw[0], shown[0]);
    const double side = std::max (std::abs (shown[1] - floorDb), std::abs (shown[2] - floorDb));
    testkit::check (side <= 1.0, "display: the floor beside the tone is the noise floor",
                    "1/12 oct below / above: %.2f / %.2f dB, noise floor %.2f dB", shown[1], shown[2], floorDb);
    // renderRaw keeps the band's energy: the tone's power spread over its 1/3-octave band (+ the floor)
    const double bandBins = 5003.7 / (fs / n) * (std::exp2 (1.0 / 6.0) - std::exp2 (-1.0 / 6.0));
    const double expectRaw = toDbPow (std::pow (10.0, floorDb / 10.0) + 3.0 * std::pow (10.0, toneDb / 10.0) / bandBins);
    testkit::check (std::abs (raw[1] - expectRaw) <= 1.0 && std::abs (raw[2] - expectRaw) <= 1.0, "renderRaw: the band keeps the tone's energy",
                    "1/12 oct below / above: %.2f / %.2f dB, floor + tone power / band = %.2f dB", raw[1], raw[2], expectRaw);

    // a weak steady tone, 18 dB above the noise in its 3-bin reading (tonal on the short average, where the threshold
    // is 9.5 .. 15.5 dB; a single frame would need 17.5 .. 23.5 dB), keeps its level (reading = tone + noise in 3 bins)
    {
        SpectrumAnalyzer w;
        w.prepare (fs, 15);
        w.setSettings (settings (13, 1.0 / 3.0, 0.0, 1000.0));
        const double noise3 = 12.0 * rms * rms / n, tonePow = std::pow (10.0, 1.8) * noise3;
        Vec y = whiteNoise ((size_t) (fs * 20), rms, 6u);
        const Vec t = sineWave (fs, f0, y.size(), std::sqrt (tonePow));
        for (size_t i = 0; i < y.size(); ++i) y[i] += t[i];
        double sumRaw = 0, sumShown = 0;
        int count = 0;
        for (size_t i = 0; i + (size_t) hop <= y.size(); i += (size_t) hop)
        {
            w.push (y.data() + i, hop);
            w.update (dt);
            if (i < (size_t) n) continue;
            sumRaw += std::pow (10.0, readRaw (w, f0) / 10.0);
            sumShown += std::pow (10.0, readShown (w, f0) / 10.0);
            ++count;
        }
        const double expect = toDbPow (tonePow + noise3), gotRaw = toDbPow (sumRaw / count), gotShown = toDbPow (sumShown / count);
        const double diluted = toDbPow (std::pow (10.0, floorDb / 10.0) + 3.0 * tonePow / bandBins);
        testkit::check (std::abs (gotRaw - expect) <= 1.0 && std::abs (gotShown - expect) <= 1.0, "a weak steady tone (18 dB over its noise) keeps its level",
                        "%.1f dBFS tone: renderRaw %.2f dB, display %.2f dB, expected %.2f dB (band mean alone: %.2f dB)",
                        toDbPow (tonePow), gotRaw, gotShown, expect, diluted);
    }

    // a full-scale pure tone: the display floor beside it is clean (its leakage is not smeared into the band)
    {
        SpectrumAnalyzer p;
        p.prepare (fs, 15);
        p.setSettings (settings (15, 1.0 / 6.0, 0.0, 1000.0));
        feed (p, sineWave (fs, 1000.3, (size_t) 8192 * 12), 8192, 8192 / fs);   // one frame per update: shows the latest
        const double nearShown = std::max (readShown (p, 1000.3 + 23.4), readShown (p, 1000.3 - 23.4));
        const double octShown = std::max (readShown (p, 1000.3 * std::exp2 (1.0 / 12.0)), readShown (p, 1000.3 * std::exp2 (-1.0 / 12.0)));
        const double octRaw = readRaw (p, 1000.3 * std::exp2 (1.0 / 12.0));
        testkit::check (nearShown <= -80.0 && octShown <= -80.0 && std::abs (readShown (p, 1000.3)) <= 0.5,
                        "display: clean floor beside a full-scale pure tone (order 15, 1/6 oct)",
                        "tone %.2f dB; +-23 Hz %.1f dB, +-1/12 oct %.1f dB (renderRaw there, the band's energy: %.1f dB)",
                        readShown (p, 1000.3), nearShown, octShown, octRaw);
    }
}

//======================================================================================================================
// Several tones: two close tones, a weak tone beside a strong one, a strong tone's own sidelobes, tremolo sidebands,
// and the rate of false tones on noise
static void testTones()
{
    std::printf ("Close tones, sidelobes, sidebands, false tones\n");
    const double fs = 48000;

    // two equal -6 dBFS tones 3 .. 8 bins apart both read -6 dB, at every smoothing (the quieter side of a tone's
    // surroundings is free of the other one)
    for (int order : { 13, 15 })
    {
        const double bin = fs / (1 << order);
        double worst = 0, worstD = 0, worstSm = 0;
        int cases = 0;
        for (double sm : { 1.0 / 6.0, 1.0 / 3.0, 1.0 })
            for (double d : { 3.0, 4.0, 5.0, 6.0, 8.0 })
            {
                SpectrumAnalyzer a;
                a.prepare (fs, 15);
                a.setSettings (settings (order, sm, 0.0, 30.0));
                const double f1 = (std::floor (1000.0 / bin) + 0.3) * bin, f2 = f1 + d * bin;
                Vec x = sineWave (fs, f1, (size_t) fs * 3, 0.5, 0.1);
                const Vec y = sineWave (fs, f2, x.size(), 0.5, 1.3);
                for (size_t i = 0; i < x.size(); ++i) x[i] += y[i];
                feedRealtime (a, x, fs);
                for (double fx : { f1, f2 })
                    for (bool raw : { true, false })
                    {
                        const double e = std::abs (peakNear (a, fx, bin, raw) + 6.0);
                        if (e > worst) { worst = e; worstD = d; worstSm = sm; }
                        ++cases;
                    }
            }
        char what[96];
        std::snprintf (what, sizeof (what), "two equal tones 3 .. 8 bins apart both read -6 dB, order %d", order);
        testkit::check (worst <= 0.5, what, "%d readings (renderRaw, display; 1/6, 1/3, 1 oct): worst %.3f dB (%.0f bins apart, %.3f oct)",
                        cases, worst, worstD, worstSm);
    }

    // a weaker tone d bins above a 0 dBFS tone (1/6 oct, the display shows the latest frame): drawn at its level
    // where it stands out of the strong tone's main-lobe tail (a -20 dBFS tone from 4 bins, a -40 dBFS tone from 6
    // bins; 3 bins away a -6 or -10 dBFS tone, as a bin-power maximum, read a little high on the strong tone's skirt);
    // the table prints the drawn level of each case (closer than these, the strong tone's reading, which spans +-2.5
    // bins, buries a much weaker tone)
    for (int order : { 13, 15 })
    {
        const double bin = fs / (1 << order);
        const int n = 1 << order;
        char table[800] = "";
        double worst3 = 0, worst20 = 0, worst40 = 0;
        for (double d : { 3.0, 4.0, 5.0, 6.0, 8.0 })
        {
            appendf (table, "%s%.0f:", d > 3.0 ? "; " : "", d);
            for (double rel : { -6.0, -10.0, -20.0, -40.0, -60.0 })
            {
                SpectrumAnalyzer a;
                a.prepare (fs, 15);
                a.setSettings (settings (order, 1.0 / 6.0, 0.0, 1000.0));
                const double f1 = (std::floor (1000.0 / bin) + 0.25) * bin, f2 = f1 + d * bin;
                Vec x = sineWave (fs, f1, (size_t) n * 12, 1.0, 0.2);
                const Vec y = sineWave (fs, f2, x.size(), ampOf (rel), 0.9);
                const Vec nz = whiteNoise (x.size(), 1e-5, 3u);
                for (size_t i = 0; i < x.size(); ++i) x[i] += y[i] + nz[i];
                feed (a, x, (size_t) n / 4, (n / 4) / fs);
                const double shown = peakNear (a, f2, bin, false, 0.5);
                appendf (table, " %.1f", shown);
                if (d == 3.0 && rel >= -10.0) worst3 = std::max (worst3, std::abs (shown - rel));
                if (rel == -20.0 && d >= 4.0) worst20 = std::max (worst20, std::abs (shown - rel));
                if (rel == -40.0 && d >= 6.0) worst40 = std::max (worst40, std::abs (shown - rel));
            }
        }
        char what[96];
        std::snprintf (what, sizeof (what), "a weak tone beside a 0 dBFS tone is drawn, order %d", order);
        testkit::check (worst3 <= 2.0 && worst20 <= 1.0 && worst40 <= 1.0, what,
                        "-6 and -10 dBFS 3 bins away: within %.2f dB; -20 dBFS 4 .. 8 bins: %.2f dB; -40 dBFS 6 .. 8 bins: %.2f dB. Drawn (bins: -6/-10/-20/-40/-60 dBFS) %s",
                        worst3, worst20, worst40, table);
    }

    // a lone full-scale tone's own Hann sidelobes (monotonic beyond the main lobe) are not drawn as tones: beyond the
    // tone's own 3-bin reading (+-2.5 bins: its peak bin is within half a bin and the reading covers 2 bins on each
    // side) the display 3.5 .. 12.5 bins beside it shows a clean floor, not the window's leakage there (printed:
    // renderRaw without smoothing, which reads every bin as it is)
    for (int order : { 13, 15 })
    {
        const double bin = fs / (1 << order);
        double worstOwn = -999, worstBeyond = -999, leakLo = 999, leakHi = -999;
        for (double off : { 0.25, 0.5 })
        {
            SpectrumAnalyzer a, raw;
            a.prepare (fs, 15);
            a.setSettings (settings (order, 1.0 / 6.0, 0.0, 1000.0));
            raw.prepare (fs, 15);
            raw.setSettings (settings (order, 0.0, 0.0, 1000.0));
            const double f1 = (std::floor (1000.0 / bin) + off) * bin;
            Vec x = sineWave (fs, f1, (size_t) (1 << order) * 12, 1.0, 0.2);
            const Vec nz = whiteNoise (x.size(), 1e-7, 3u);
            for (size_t i = 0; i < x.size(); ++i) x[i] += nz[i];
            feed (a, x, (size_t) (1 << order) / 4, ((1 << order) / 4) / fs);
            feed (raw, x, (size_t) (1 << order) / 4, ((1 << order) / 4) / fs);
            for (double sign : { -1.0, 1.0 })
            {
                worstOwn = std::max (worstOwn, (double) readShown (a, f1 + sign * 2.5 * bin));
                for (int d = 4; d <= 12; ++d)
                {
                    worstBeyond = std::max (worstBeyond, (double) peakNear (a, f1 + sign * d * bin, bin, false, 0.5));
                    if (d <= 8)
                    {
                        const double leak = peakNear (raw, f1 + sign * d * bin, bin, true, 0.5);
                        leakLo = std::min (leakLo, leak);
                        leakHi = std::max (leakHi, leak);
                    }
                }
            }
        }
        char what[96];
        std::snprintf (what, sizeof (what), "a tone's own sidelobes are not drawn as tones, order %d", order);
        testkit::check (worstBeyond <= -70.0, what,
                        "display 3.5 .. 12.5 bins beside a 0 dBFS tone <= %.1f dB (the leakage 3.5 .. 8.5 bins away: %.1f .. %.1f dB); its own reading 2.5 bins away %.1f dB",
                        worstBeyond, leakLo, leakHi, worstOwn);
    }

    // noise on a strong tone's leakage slope makes no tones: a 0 dBFS tone over white noise whose floor crosses the
    // tone's leakage 6 .. 14 bins away (where a noisy bin on the falling slope could pass for a maximum); per frame, the
    // display 3.5 .. 14 bins beside the tone must not stand more than 10 dB over the noise floor
    for (int order : { 13, 15 })
    {
        const int n = 1 << order, hop = n / 4;
        const double bin = fs / n;
        long long frames = 0, over6 = 0, over10 = 0;
        double worst = -999;
        for (double rms : { 3e-3, 1e-2 })
            for (double off : { 0.25, 0.5 })
            {
                const double floorDb = toDbPow (12.0 * rms * rms / n);
                SpectrumAnalyzer a;
                a.prepare (fs, 15);
                a.setSettings (settings (order, 1.0 / 6.0, 0.0, 1000.0));
                const double f1 = (std::floor (1000.0 / bin) + off) * bin;
                Vec x = sineWave (fs, f1, (size_t) (fs * (order == 13 ? 15 : 30)), 1.0, 0.2);
                const Vec nz = whiteNoise (x.size(), rms, 9u);
                for (size_t i = 0; i < x.size(); ++i) x[i] += nz[i];
                for (size_t i = 0; i + (size_t) hop <= x.size(); i += (size_t) hop)
                {
                    a.push (x.data() + i, hop);
                    a.update (hop / fs);
                    if (i < (size_t) (2 * n)) continue;
                    double m = -999;
                    for (double d = 3.5; d <= 14.0; d += 0.1)
                        m = std::max ({ m, (double) readShown (a, f1 + d * bin), (double) readShown (a, f1 - d * bin) });
                    ++frames;
                    if (m > floorDb + 6.0) ++over6;
                    if (m > floorDb + 10.0) ++over10;
                    worst = std::max (worst, m - floorDb);
                }
            }
        char what[96];
        std::snprintf (what, sizeof (what), "noise on a strong tone's leakage makes no tones, order %d", order);
        testkit::check (over10 == 0, what, "%lld frames (noise 3e-3 and 1e-2 RMS): 3.5 .. 14 bins beside > floor + 6 dB in %.2f %%, > +10 dB in %.2f %%, worst %+.1f dB",
                        frames, 100.0 * over6 / frames, 100.0 * over10 / frames, worst);
    }

    // tremolo: a -6 dBFS 1 kHz carrier with 100 % amplitude modulation at 5 and 10 Hz (sidebands -12 dBFS, 3.4 and 6.8
    // bins away at order 15, on both sides): the far ring keeps the carrier tonal, the near ring each sideband
    {
        double worstC = 0, worstS = 0;
        char detail[200] = "";
        for (double fm : { 5.0, 10.0 })
            for (double sm : { 1.0 / 6.0, 1.0 })
            {
                SpectrumAnalyzer a;
                a.prepare (fs, 15);
                a.setSettings (settings (15, sm, 0.0, 30.0));
                Vec x ((size_t) fs * 4);
                for (size_t i = 0; i < x.size(); ++i)
                {
                    const double t = (double) i / fs;
                    x[i] = (float) (0.5 * (1.0 + std::sin (2 * testkit::kPi * fm * t)) * std::sin (2 * testkit::kPi * 1000.0 * t));
                }
                feedRealtime (a, x, fs);
                const double bin = fs / 32768;
                const double c = std::max (peakNear (a, 1000.0, bin, true), peakNear (a, 1000.0, bin, false));
                const double cLo = std::min (peakNear (a, 1000.0, bin, true), peakNear (a, 1000.0, bin, false));
                const double sLo = std::min (peakNear (a, 1000.0 - fm, bin, true, 0.5), peakNear (a, 1000.0 + fm, bin, false, 0.5));
                const double sHi = std::max (peakNear (a, 1000.0 - fm, bin, true, 0.5), peakNear (a, 1000.0 + fm, bin, false, 0.5));
                worstC = std::max ({ worstC, std::abs (c + 6.0), std::abs (cLo + 6.0) });
                worstS = std::max ({ worstS, std::abs (sLo + 12.0), std::abs (sHi + 12.0) });
                appendf (detail, "%s%.0f Hz %.3f oct: %.2f / %.2f", detail[0] ? "; " : "", fm, sm, c, sHi);
            }
        testkit::check (worstC <= 0.5 && worstS <= 0.5, "tremolo: carrier -6 dB and sidebands -12 dB (order 15)",
                        "carrier within %.2f dB, sidebands within %.2f dB (%s)", worstC, worstS, detail);
    }

    // false tones on white noise: renderRaw at every bin centre with 2-octave smoothing (the band level is then the
    // noise level within +-0.5 dB above bin 64): a bin taken for a tone stands out as a spike above it
    {
        const int order = 13, n = 1 << order, hop = n / 4;
        const double rms = 0.25, bin = fs / n, level = toDbPow (12.0 * rms * rms / n);
        SpectrumAnalyzer a;
        a.prepare (fs, 15);
        a.setSettings (settings (order, 2.0, 0.0, 1000.0));
        std::vector<double> f;
        for (int k = 64; k < n / 2 - 64; ++k) f.push_back (k * bin);
        std::vector<float> v (f.size());
        const Vec x = whiteNoise ((size_t) (fs * 150), rms, 77u);
        long long binFrames = 0, spikes3 = 0, spikes6 = 0;
        for (size_t i = 0; i + (size_t) hop <= x.size(); i += (size_t) hop)
        {
            a.push (x.data() + i, hop);
            a.update (hop / fs);
            if (i < (size_t) (4 * n)) continue;
            a.renderRaw (f.data(), (int) f.size(), v.data());
            for (size_t k = 1; k + 1 < v.size(); ++k)
            {
                ++binFrames;
                if (! (v[k] >= v[k - 1] && v[k] > v[k + 1])) continue;
                if (v[k] > level + 3.0) ++spikes3;
                if (v[k] > level + 6.0) ++spikes6;
            }
        }
        const double p3 = (double) spikes3 / (double) binFrames, p6 = (double) spikes6 / (double) binFrames;
        testkit::check (p3 <= 1.0e-5, "false tones on white noise are rare",
                        "%lld bin-frames (order 13, 2 oct): spikes > 3 dB above the noise p = %.1e, > 6 dB p = %.1e per bin and frame (%.2f / %.2f per second at 48 kHz)",
                        binFrames, p3, p6, p3 * (n / 2) * fs / hop, p6 * (n / 2) * fs / hop);
    }
}

//======================================================================================================================
static void testTilt()
{
    std::printf ("Tilt\n");
    SpectrumAnalyzer a;
    a.prepare (48000, 15);
    a.setSettings (settings (13, 1.0 / 6.0, 0.0));
    feed (a, pinkNoise (48000 * 2, 0.1, 3u), 800, 1.0 / 60.0);
    const auto f = logFreqs (10, 23000, 400);
    std::vector<float> flat (f.size()), tilted (f.size()), raw0 (f.size()), raw1 (f.size());
    a.render (f.data(), (int) f.size(), flat.data());
    a.renderRaw (f.data(), (int) f.size(), raw0.data());
    double worst = 0, rawDiff = 0;
    for (double t : { 4.5, -3.0, 6.0, 12.0 })
    {
        a.setSettings (settings (13, 1.0 / 6.0, t));
        a.render (f.data(), (int) f.size(), tilted.data());
        a.renderRaw (f.data(), (int) f.size(), raw1.data());
        for (size_t i = 0; i < f.size(); ++i)
        {
            worst = std::max (worst, std::abs ((double) tilted[i] - flat[i] - t * std::log2 (f[i] / 1000.0)));
            rawDiff = std::max (rawDiff, std::abs ((double) raw1[i] - raw0[i]));
        }
    }
    testkit::check (worst <= 1e-3, "render tilt is exactly t * log2(f / 1 kHz)", "tilts 4.5, -3, 6, 12 dB/oct, 10 Hz .. 23 kHz: max error %.2e dB", worst);
    testkit::check (rawDiff == 0.0, "renderRaw is untilted", "max change with tilt %.2e dB", rawDiff);
}

//======================================================================================================================
// Display ballistics: in audio time while audio flows (a steady signal draws a steady line, whatever the update
// rate), on the wall clock when it stops
static double fitSlope (const std::vector<double>& t, const std::vector<double>& y)
{
    double sx = 0, sy = 0, sxx = 0, sxy = 0;
    const double m = (double) t.size();
    for (size_t i = 0; i < t.size(); ++i) { sx += t[i]; sy += y[i]; sxx += t[i] * t[i]; sxy += t[i] * y[i]; }
    return (m * sxy - sx * sy) / (m * sxx - sx * sx);
}

static void testBallistics()
{
    std::printf ("Display ballistics\n");

    // a steady full-scale tone, the editor reading render() after each update at 60 Hz (1/60 s of audio each, which is
    // not a hop): the drawn level must not move between frames (it fell by decay x hop between frames before)
    {
        double worst = 0;
        char detail[400] = "";
        for (double fs : { 44100.0, 48000.0, 192000.0 })
            for (double decay : { 30.0, 120.0 })
                for (int order : { 12, 13, 14, 15 })
                {
                    if (fs == 192000.0 && (order == 12 || order == 14)) continue;
                    SpectrumAnalyzer a;
                    a.prepare (fs, 15);
                    a.setSettings (settings (order, 1.0 / 6.0, 4.5, decay));
                    const Vec x = sineWave (fs, 1000.0, (size_t) (fs * 4), 1.0);
                    const size_t chunk = (size_t) std::lround (fs / 60.0);
                    float lo = 1e9f, hi = -1e9f;
                    for (size_t i = 0; i + chunk <= x.size(); i += chunk)
                    {
                        a.push (x.data() + i, (int) chunk);
                        a.update (1.0 / 60.0);
                        if (i < (size_t) fs) continue;
                        const float v = readShown (a, 1000.0);
                        lo = std::min (lo, v);
                        hi = std::max (hi, v);
                    }
                    worst = std::max (worst, (double) (hi - lo));
                    if (order == 15 || fs == 192000.0)
                        appendf (detail, "%s%g/%.0f/%d: %.3f", detail[0] ? ", " : "", fs, decay, order, hi - lo);
                }
        testkit::check (worst < 0.2, "a steady tone draws a steady line (updates at 60 Hz, chunk != hop)",
                        "largest swing %.3f dB over orders 12 .. 15, 30 and 120 dB/s (fs / dB/s / order: %s)", worst, detail);
    }

    // when the audio stops (no more push), the display holds for a hop plus the 0.2 s slack and then falls at the
    // decay rate on the wall clock
    for (double rate : { 30.0, 120.0 })
    {
        const double fs = 48000;
        SpectrumAnalyzer a;
        a.prepare (fs, 15);
        a.setSettings (settings (13, 1.0 / 6.0, 0.0, rate));
        feedRealtime (a, sineWave (fs, 1000, (size_t) fs), fs);
        const double start = readShown (a, 1000);
        std::vector<double> t, level;
        double holdSeconds = 0;
        for (int u = 1; u <= 60 * 4; ++u)
        {
            a.update (1.0 / 60.0);
            const double lv = readShown (a, 1000);
            if (lv >= start - 1e-4) holdSeconds = u / 60.0;
            if (lv < start - 3.0 && lv > start - 90.0) { t.push_back (u / 60.0); level.push_back (lv); }
        }
        const double slope = t.size() > 3 ? fitSlope (t, level) : 0.0, expectHold = 2048 / fs + 0.2;
        char what[96];
        std::snprintf (what, sizeof (what), "audio stops: the display falls at %.0f dB/s on the wall clock", rate);
        testkit::check (std::abs (-slope - rate) <= 0.01 * rate && holdSeconds <= expectHold + 1.0 / 60.0, what,
                        "held %.3f s (hop + slack = %.3f s), then %.3f dB/s over %d updates", holdSeconds, expectHold, -slope, (int) t.size());
    }
}

static void testDecay()
{
    std::printf ("Decay\n");
    const double fs = 48000, dt = 1.0 / 60.0;
    const int chunk = 800;   // 1/60 s of audio per update
    for (double rate : { 10.0, 30.0, 120.0 })
    {
        SpectrumAnalyzer a;
        a.prepare (fs, 15);
        a.setSettings (settings (13, 1.0 / 6.0, 0.0, rate));
        feed (a, sineWave (fs, 1000, (size_t) fs), (size_t) chunk, dt);
        const double start = readShown (a, 1000);
        // silence: once the window has left the tone (8192 samples), the display must fall at exactly `rate`
        std::vector<double> t, level;
        const Vec silence ((size_t) chunk, 0.0f);
        for (int u = 1; u <= 60 * 8; ++u)
        {
            a.push (silence.data(), chunk);
            a.update (dt);
            const double lv = readShown (a, 1000);
            if (u * chunk > 8192 + 2048 && lv < start - 6.0 && lv > start - 100.0) { t.push_back (u * dt); level.push_back (lv); }
        }
        const double slope = fitSlope (t, level);
        char what[96];
        std::snprintf (what, sizeof (what), "display falls at %.0f dB/s", rate);
        testkit::check (t.size() > 10 && std::abs (-slope - rate) <= 0.01 * rate, what, "measured %.3f dB/s over %d updates", -slope, (int) t.size());
    }
}

//======================================================================================================================
static void testPeakHold()
{
    std::printf ("Peak hold\n");
    const double fs = 48000, dt = 1.0 / 60.0;
    SpectrumAnalyzer a;
    a.prepare (fs, 15);
    a.setSettings (settings (13, 1.0 / 6.0, 0.0, 60.0, true));
    feed (a, sineWave (fs, 1000, (size_t) (fs * 0.5)), 800, dt);
    feed (a, sineWave (fs, 1000, (size_t) (fs * 3.0), ampOf (-30.0)), 800, dt);
    const double heldLevel = readShown (a, 1000), live = readRaw (a, 1000);
    testkit::check (std::abs (heldLevel) <= 0.5 && std::abs (live + 30.0) <= 0.5, "hold keeps the loudest level",
                    "after 3 s at -30 dB: held %.2f dB, live %.2f dB", heldLevel, live);

    a.setSettings (settings (13, 1.0 / 6.0, 0.0, 60.0, false));
    const double released = readShown (a, 1000);
    testkit::check (std::abs (released + 30.0) <= 0.5, "hold off shows the live display again", "%.2f dB", released);

    a.setSettings (settings (13, 1.0 / 6.0, 0.0, 60.0, true));
    const double restart = readShown (a, 1000);
    feed (a, sineWave (fs, 1000, (size_t) (fs * 0.3), ampOf (-6.0)), 800, dt);
    feed (a, Vec ((size_t) (fs * 4.0), 0.0f), 800, dt);
    const double afterBurst = readShown (a, 1000);
    a.setSettings (settings (13, 1.0 / 6.0, 0.0, 60.0, false));
    const double liveAfter = readShown (a, 1000);
    testkit::check (std::abs (restart + 30.0) <= 0.5 && std::abs (afterBurst + 6.0) <= 0.5 && liveAfter <= SpectrumAnalyzer::kFloorDb + 1.0,
                    "hold restarts from the live level and never decays",
                    "on again: %.2f dB; -6 dB burst then 4 s silence: held %.2f dB, live %.1f dB", restart, afterBurst, liveAfter);
}

//======================================================================================================================
static int strongestNear (const SpectrumAnalyzer::Peak* p, int n, double hz, double tol)
{
    for (int i = 0; i < n; ++i)
        if (std::abs (p[i].freq / hz - 1.0) <= tol) return i;
    return -1;
}

static void testResonances()
{
    std::printf ("Resonance finder\n");
    struct Case { double fs; int order; double seconds; };
    for (const Case c : { Case { 48000, 13, 8 }, Case { 44100, 13, 8 }, Case { 48000, 15, 12 }, Case { 96000, 14, 8 }, Case { 192000, 13, 8 },
                          Case { 384000, 12, 8 }, Case { 384000, 10, 8 } })
    {
        SpectrumAnalyzer a;
        a.prepare (c.fs, 15);
        a.setSettings (settings (c.order));
        Vec x = pinkNoise ((size_t) (c.fs * c.seconds), 0.1, 21u);
        resonate (x, c.fs, 3000.0, 12.0, 10.0);
        feedRealtime (a, x, c.fs);
        std::array<SpectrumAnalyzer::Peak, 6> p {};
        const int n = a.findResonances (p.data(), (int) p.size(), 8.0);   // the UI's threshold
        const int i = n > 0 ? 0 : -1;
        const double err = i >= 0 ? 100.0 * (p[0].freq / 3000.0 - 1.0) : 999.0;
        char what[96];
        std::snprintf (what, sizeof (what), "3 kHz +12 dB Q 10 on pink noise found, fs %g order %d", c.fs, c.order);
        testkit::check (i == 0 && std::abs (err) <= 2.0, what, "%d found >= 8 dB; strongest %.1f Hz (%+.2f %%), prominence %.1f dB, Q %.1f, display %.1f dB",
                        n, i >= 0 ? p[0].freq : 0.0, err, i >= 0 ? p[0].prominenceDb : 0.0f, i >= 0 ? p[0].q : 0.0f, i >= 0 ? p[0].db : 0.0f);
        if (c.order == 13 && c.fs == 48000)
            testkit::check (i == 0 && std::abs (p[0].prominenceDb - 11.0) <= 2.0 && std::abs (p[0].q / 10.0 - 1.0) <= 0.25,
                            "its prominence and Q describe the resonance", "prominence %.2f dB (12, of which the baseline takes 1 .. 2), Q %.2f (10)",
                            p[0].prominenceDb, p[0].q);
    }

    // room modes: +12 dB at 45 .. 120 Hz, Q 4 and 10, on pink noise, at the default order and the UI's (order 12)
    // lowest; 3 seeds each. Found (>= 6 dB, the API default) within max(2 %, 1 / (4 Q)) of f0 (a quarter of the
    // mode's bandwidth: noise moves the top of a broad peak), and marked at the UI's 8 dB
    for (int order : { 13, 12 })
    {
        int total = 0, found6 = 0, found8 = 0;
        double promLo = 99, promHi = -99, worstErr = 0;
        char missed[200] = "";
        for (double f0 : { 45.0, 63.0, 90.0, 120.0 })
            for (double q : { 4.0, 10.0 })
                for (unsigned seed : { 1u, 2u, 3u })
                {
                    SpectrumAnalyzer a;
                    a.prepare (48000, 15);
                    a.setSettings (settings (order));
                    Vec x = pinkNoise ((size_t) (48000 * 10), 0.1, 40u + seed);
                    resonate (x, 48000, f0, 12.0, q);
                    feedRealtime (a, x, 48000);
                    std::array<SpectrumAnalyzer::Peak, 8> p {};
                    const int n = a.findResonances (p.data(), (int) p.size(), 6.0);
                    const double tol = std::max (0.02, 0.25 / q);
                    const int i = strongestNear (p.data(), n, f0, tol);
                    ++total;
                    if (i >= 0)
                    {
                        ++found6;
                        if (p[(size_t) i].prominenceDb >= 8.0) ++found8;
                        promLo = std::min (promLo, (double) p[(size_t) i].prominenceDb);
                        promHi = std::max (promHi, (double) p[(size_t) i].prominenceDb);
                        worstErr = std::max (worstErr, std::abs (p[(size_t) i].freq / f0 - 1.0) / tol);
                    }
                    if (i < 0 || p[(size_t) i].prominenceDb < 8.0)
                        appendf (missed, "%s%.0f Hz Q %.0f #%u (%.1f dB)", missed[0] ? ", " : "", f0, q, seed,
                                       i >= 0 ? p[(size_t) i].prominenceDb : 0.0f);
                }
        char what[96];
        std::snprintf (what, sizeof (what), "room modes 45 .. 120 Hz found at order %d (48 kHz)", order);
        testkit::check (found6 == total && found8 >= total - 3, what,
                        "%d / %d at >= 6 dB (worst error %.0f %% of the tolerance), %d at the UI's 8 dB; prominence %.1f .. %.1f dB; under 8 dB: %s",
                        found6, total, 100.0 * worstErr, found8, promLo, promHi, missed[0] ? missed : "none");
    }

    // the finder's result does not depend on the display order or the rate: a 63 Hz Q 10 mode at 44.1 .. 384 kHz
    {
        double lo = 99, hi = -99, worstErr = 0;
        int found = 0, total = 0;
        for (double fs : { 44100.0, 96000.0, 192000.0, 384000.0 })
            for (int order : { 12, 15 })
            {
                SpectrumAnalyzer a;
                a.prepare (fs, 15);
                a.setSettings (settings (order));
                Vec x = pinkNoise ((size_t) (fs * 10), 0.1, 44u);
                resonate (x, fs, 63.0, 12.0, 10.0);
                feedRealtime (a, x, fs);
                std::array<SpectrumAnalyzer::Peak, 8> p {};
                const int n = a.findResonances (p.data(), (int) p.size(), 8.0);
                const int i = strongestNear (p.data(), n, 63.0, 0.025);
                ++total;
                if (i < 0) continue;
                ++found;
                lo = std::min (lo, (double) p[(size_t) i].prominenceDb);
                hi = std::max (hi, (double) p[(size_t) i].prominenceDb);
                worstErr = std::max (worstErr, 100.0 * std::abs (p[(size_t) i].freq / 63.0 - 1.0));
            }
        testkit::check (found == total, "a 63 Hz Q 10 mode is marked at 44.1 .. 384 kHz, orders 12 and 15",
                        "%d / %d at >= 8 dB, within %.2f %%, prominence %.1f .. %.1f dB", found, total, worstErr, lo, hi);
    }

    // two resonances, both found, strongest first
    {
        SpectrumAnalyzer a;
        a.prepare (48000, 15);
        a.setSettings (settings (13));
        Vec x = pinkNoise ((size_t) (48000 * 8), 0.1, 22u);
        resonate (x, 48000, 3000.0, 12.0, 10.0);
        resonate (x, 48000, 310.0, 9.0, 6.0);
        feed (a, x, 800, 1.0 / 60.0);
        std::array<SpectrumAnalyzer::Peak, 6> p {};
        const int n = a.findResonances (p.data(), (int) p.size(), 6.0);
        const int i3 = strongestNear (p.data(), n, 3000, 0.02), i0 = strongestNear (p.data(), n, 310, 0.02);
        testkit::check (n == 2 && i3 >= 0 && i0 >= 0 && p[(size_t) std::min (i3, i0)].prominenceDb >= p[(size_t) std::max (i3, i0)].prominenceDb,
                        "two resonances: both found, more prominent first",
                        "%d found: %.1f Hz (%.1f dB, Q %.1f), %.1f Hz (%.1f dB, Q %.1f)", n, n > 0 ? p[0].freq : 0.0, n > 0 ? p[0].prominenceDb : 0.0f,
                        n > 0 ? p[0].q : 0.0f, n > 1 ? p[1].freq : 0.0, n > 1 ? p[1].prominenceDb : 0.0f, n > 1 ? p[1].q : 0.0f);
    }

    // plain pink noise: nothing narrow stands 6 dB above the baseline, at any rate or order
    {
        int n6 = 0, runs = 0, candidates = 0;
        double most = 0;
        for (double fs : { 44100.0, 48000.0, 96000.0, 192000.0 })
            for (int order : { 12, 13, 15 })
                for (unsigned seed : { 23u, 24u })
                {
                    SpectrumAnalyzer a;
                    a.prepare (fs, 15);
                    a.setSettings (settings (order));
                    feedRealtime (a, pinkNoise ((size_t) (fs * 8), 0.1, seed), fs);
                    std::array<SpectrumAnalyzer::Peak, 32> p {};
                    n6 += a.findResonances (p.data(), (int) p.size(), 6.0);
                    const int all = a.findResonances (p.data(), (int) p.size(), 0.0);
                    candidates += all;
                    if (all > 0) most = std::max (most, (double) p[0].prominenceDb);
                    ++runs;
                }
        testkit::check (n6 == 0, "no resonance on plain pink noise", "%d runs (44.1 .. 192 kHz, orders 12 .. 15): %d at >= 6 dB; most prominent candidate %.2f dB (%d candidates >= 3 dB)",
                        runs, n6, most, candidates);
    }

    // silence: nothing
    {
        SpectrumAnalyzer a;
        a.prepare (48000, 15);
        feed (a, Vec (48000 * 3, 0.0f), 800, 1.0 / 60.0);
        std::array<SpectrumAnalyzer::Peak, 4> p {};
        const int n = a.findResonances (p.data(), (int) p.size(), 0.0);
        testkit::check (n == 0, "no resonance in silence", "%d", n);
    }
}

//======================================================================================================================
// CPU. The UI thread runs three analysers (pre, post, side-chain); the budget is 10 % of one core for the three at
// 48 kHz, so 3.3 % each. Measured as the editor drives them: 1/60 s of audio, push and update, 60 times a second.
// At 48 kHz one analyser stays under 3 % of a core; from 88.2 kHz, where the analysis covers 30 kHz, under 6 %, and
// the cost does not grow with the rate beyond that. Per frame at 48 kHz: order 13 makes 23.4 frames/s, so 1.25 ms
// per frame is 2.9 %; order 15 makes 5.9 frames/s, so 5 ms per frame is 2.9 % (about 1.9 ms of it is RealFft's
// order-15 transform, 0.4 ms the low band's 8192-point one every 0.17 s).
static void testCpu()
{
    std::printf ("CPU (thread time)\n");
    const double scale = testkit::cpuGateScale();
    for (double fs : { 48000.0, 96000.0, 192000.0, 384000.0 })
    {
        double worst = 0;
        char detail[160] = "";
        for (int order : { 13, 15 })
        {
            SpectrumAnalyzer a;
            a.prepare (fs, 15);
            a.setSettings (settings (order));
            const Vec x = pinkNoise ((size_t) (fs * (order == 15 ? 10.0 : 5.0)), 0.1, 5u);
            const size_t chunk = (size_t) std::lround (fs / 60.0);
            size_t i = 0;
            for (; i + chunk <= (size_t) fs; i += chunk) { a.push (x.data() + i, (int) chunk); a.update (1.0 / 60.0); }   // warm-up
            const size_t start = i;
            const double t = testkit::timeIt ([&] { for (; i + chunk <= x.size(); i += chunk) { a.push (x.data() + i, (int) chunk); a.update (1.0 / 60.0); } });
            const double share = 100.0 * t / ((double) (i - start) / fs);
            worst = std::max (worst, share);
            appendf (detail, "%sorder %d: %.2f %%", order == 13 ? "" : ", ", order, share);
        }
        const double gate = (fs < 88200.0 ? 3.0 : 6.0) * scale;
        char what[96];
        std::snprintf (what, sizeof (what), "one analyser at %g kHz, push + update at 60 Hz (gate %.1f %%)", fs / 1000.0, gate);
        testkit::check (worst <= gate, what, "%s of a core", detail);
    }

    // the editor-closed path: one update for 0.1 s of audio at 384 kHz (it took 13 ms when the analysis ran at fs)
    {
        const double fs = 384000;
        SpectrumAnalyzer a;
        a.prepare (fs, 15);
        a.setSettings (settings (13));
        const Vec x = pinkNoise ((size_t) (fs * 1.1), 0.1, 6u);
        double worst = 0;
        for (size_t i = 0; i + (size_t) (fs * 0.1) <= x.size(); i += (size_t) (fs * 0.1))
        {
            a.push (x.data() + i, (int) (fs * 0.1));
            worst = std::max (worst, testkit::timeIt ([&] { a.update (0.1); }));
        }
        testkit::check (worst * 1e3 <= 6.0 * scale, "a 0.1 s backlog at 384 kHz in one update", "worst %.2f ms (gate %.1f ms)", worst * 1e3, 6.0 * scale);
    }

    for (int order : { 13, 15 })
    {
        const int hop = (1 << order) / 4;
        const int frames = order == 13 ? 400 : 120;
        SpectrumAnalyzer a;
        a.prepare (48000, 15);
        a.setSettings (settings (order));
        const Vec x = whiteNoise ((size_t) hop * (size_t) (frames + 8), 0.2, 9u);
        for (int i = 0; i < 8; ++i) { a.push (x.data() + (size_t) i * (size_t) hop, hop); a.update (1.0 / 60.0); }
        double t = 0, worst = 0;
        for (int i = 8; i < frames + 8; ++i)
        {
            a.push (x.data() + (size_t) i * (size_t) hop, hop);
            const double ti = testkit::timeIt ([&] { a.update (1.0 / 60.0); });   // exactly one frame (+ the low band, resonances)
            t += ti;
            worst = std::max (worst, ti);
        }
        const double perFrameMs = 1e3 * t / frames;
        const double gateMs = (order == 13 ? 1.25 : 5.0) * scale;
        char what[96];
        std::snprintf (what, sizeof (what), "update() per frame, order %d (gate %.2f ms)", order, gateMs);
        const double fps = 48000.0 / hop;
        testkit::check (perFrameMs <= gateMs, what, "%.3f ms/frame (worst %.3f); at 48 kHz %.1f frames/s = %.2f %% of a core",
                        perFrameMs, worst * 1e3, fps, perFrameMs * fps / 10.0);

        const auto f = logFreqs (10, 30000, 1024);
        std::vector<float> v (f.size());
        const double tr = testkit::timeIt ([&] { for (int r = 0; r < 100; ++r) a.render (f.data(), (int) f.size(), v.data()); }) / 100.0;
        std::array<SpectrumAnalyzer::Peak, 6> p {};
        const double tf = testkit::timeIt ([&] { for (int r = 0; r < 100; ++r) a.findResonances (p.data(), 6); }) / 100.0;
        std::snprintf (what, sizeof (what), "render(1024 points) and findResonances, order %d", order);
        testkit::check (tr * 1e3 <= 0.5 * scale && tf * 1e3 <= 0.05 * scale, what, "render %.3f ms, findResonances %.4f ms", tr * 1e3, tf * 1e3);
    }
}

//======================================================================================================================
static void testBehaviour()
{
    std::printf ("Behaviour\n");
    const double fs = 48000;

    // order switch keeps the audio history: the next update shows the new resolution, calibrated
    {
        SpectrumAnalyzer a;
        a.prepare (fs, 15);
        a.setSettings (settings (13));
        feed (a, sineWave (fs, 1000, (size_t) fs), 800, 1.0 / 60.0);
        a.setSettings (settings (15));
        const bool changed = a.update (0.0);
        const double v15 = readRaw (a, 1000);
        a.setSettings (settings (12));
        a.update (0.0);
        const double v12 = readRaw (a, 1000);
        testkit::check (changed && std::abs (v15) <= 0.5 && std::abs (v12) <= 0.5, "order switch shows the new resolution at once",
                        "order 15: %.3f dB, then order 12: %.3f dB", v15, v12);
    }

    // maxFftOrder limits the order (and a larger prepare restores the requested one): the displayed width of a
    // tone (within 20 dB of its peak) follows the bin width
    {
        const auto toneWidthHz = [] (const SpectrumAnalyzer& a, double f0)
        {
            std::vector<double> f;
            for (double x = f0 - 120.0; x <= f0 + 120.0; x += 0.25) f.push_back (x);
            std::vector<float> v (f.size());
            a.render (f.data(), (int) f.size(), v.data());
            const float top = *std::max_element (v.begin(), v.end());
            return 0.25 * (double) std::count_if (v.begin(), v.end(), [top] (float y) { return y >= top - 20.0f; });
        };
        SpectrumAnalyzer a;
        a.setSettings (settings (15, 1.0 / 6.0, 0.0, 1000.0));
        a.prepare (fs, 12);
        feed (a, sineWave (fs, 1000, (size_t) fs), 800, 1.0 / 60.0);
        const double v12 = readRaw (a, 1000), w12 = toneWidthHz (a, 1000);
        a.prepare (fs, 15);
        feed (a, sineWave (fs, 1000, (size_t) fs), 800, 1.0 / 60.0);
        const double v15 = readRaw (a, 1000), w15 = toneWidthHz (a, 1000);
        testkit::check (std::abs (v12) <= 0.5 && std::abs (v15) <= 0.5 && w12 / w15 > 6.0 && w12 / w15 < 10.0,
                        "the order is limited by prepare's maxFftOrder",
                        "max 12: tone %.2f dB, %.1f Hz wide (%.1f bins); max 15 (restored): %.2f dB, %.1f Hz wide (%.1f bins)",
                        v12, w12, w12 / (fs / 4096), v15, w15, w15 / (fs / 32768));
    }

    // a tone that jumps 5 bins reads its level in the first frame that holds only the new note (the short
    // average still holds the old one there: the current-frame tonality keeps it)
    {
        SpectrumAnalyzer a;
        a.prepare (fs, 15);
        a.setSettings (settings (13, 1.0 / 6.0, 0.0));
        const int hop = 2048;
        const double bin = fs / 8192, fa = 170.4 * bin, fb = fa + 5.0 * bin;
        const Vec x = sineWave (fs, fa, (size_t) hop * 48);
        const Vec y = sineWave (fs, fb, (size_t) hop * 4);
        for (size_t i = 0; i < x.size(); i += (size_t) hop) { a.push (x.data() + i, hop); a.update (1.0 / 60.0); }
        double worstRaw = 0, worstShown = 0;
        for (size_t i = 0; i < y.size(); i += (size_t) hop) { a.push (y.data() + i, hop); a.update (1.0 / 60.0); }
        worstRaw = std::abs (readRaw (a, fb));
        worstShown = std::abs (readShown (a, fb));
        testkit::check (worstRaw <= 0.5 && worstShown <= 0.5, "a tone that jumps reads its level in its first clean frame",
                        "%.0f -> %.0f Hz (5 bins): renderRaw %.3f dB, display %.3f dB from 0", fa, fb, -worstRaw, -worstShown);
    }

    // update() reports changes: nothing to do -> false; a frame -> true; a short wait for the next block (within the
    // slack) -> false; audio overdue, the display falling -> true; fully decayed -> false
    {
        SpectrumAnalyzer a;
        a.prepare (fs, 15);
        a.setSettings (settings (13, 1.0 / 6.0, 0.0, 120.0));
        const bool idle = a.update (1.0 / 60.0);
        const Vec x = sineWave (fs, 1000, 2048);
        a.push (x.data(), 2048);
        const bool frame = a.update (1.0 / 60.0);
        const bool waiting = a.update (1.0 / 60.0);
        const bool decaying = a.update (1.0);
        for (int i = 0; i < 200; ++i) a.update (1.0 / 60.0);   // 3.3 s at 120 dB/s: far below the floor
        const bool settled = a.update (1.0 / 60.0);
        testkit::check (! idle && frame && ! waiting && decaying && ! settled, "update() returns whether anything changed",
                        "idle %d, new frame %d, waiting %d, overdue and falling %d, decayed %d", (int) idle, (int) frame, (int) waiting, (int) decaying, (int) settled);
    }

    // frequencies outside the spectrum read the floor
    {
        SpectrumAnalyzer a;
        a.prepare (44100, 15);
        feed (a, whiteNoise (44100, 0.3, 2u), 735, 1.0 / 60.0);
        const std::array<double, 6> f { 23000.0, 30000.0, 0.0, -5.0, std::numeric_limits<double>::quiet_NaN(), std::numeric_limits<double>::infinity() };
        std::array<float, 6> v {};
        a.render (f.data(), 6, v.data());
        bool ok = true;
        for (float x : v) ok = ok && x == SpectrumAnalyzer::kFloorDb;
        SpectrumAnalyzer unprepared;
        float u = 0;
        const double k1 = 1000.0;
        unprepared.render (&k1, 1, &u);
        unprepared.push (v.data(), 6);
        const bool upd = unprepared.update (1.0);
        testkit::check (ok && u == SpectrumAnalyzer::kFloorDb && ! upd, "above Nyquist, invalid frequencies, unprepared: the floor",
                        "%.0f %.0f %.0f %.0f %.0f %.0f; unprepared %.0f", v[0], v[1], v[2], v[3], v[4], v[5], u);
    }
}

//======================================================================================================================
static void testRealtime()
{
    std::printf ("Real-time safety, NaN safety, determinism\n");
    const double fs = 48000;
    SpectrumAnalyzer a, hi;
    a.prepare (fs, 15);
    a.setSettings (settings (13));
    hi.prepare (192000, 15);   // with the decimators
    hi.setSettings (settings (13));
    Vec x = pinkNoise ((size_t) fs * 3, 0.1, 31u);
    resonate (x, fs, 2000, 12, 8);
    const auto f = logFreqs (10, 30000, 512);
    std::vector<float> v (f.size());
    std::array<SpectrumAnalyzer::Peak, 6> p {};

    gAllocs.store (0);
    gCounting.store (true);
    feed (a, x, 800, 1.0 / 60.0);
    feed (hi, x, 3200, 1.0 / 60.0);
    a.render (f.data(), (int) f.size(), v.data());
    a.renderRaw (f.data(), (int) f.size(), v.data());
    a.findResonances (p.data(), 6);
    hi.render (f.data(), (int) f.size(), v.data());
    hi.findResonances (p.data(), 6);
    a.setSettings (settings (15, 1.0 / 3.0, 4.5, 60.0, true));
    a.update (0.0);
    a.setSettings (settings (12, 0.0, 4.5, 60.0, false));
    feed (a, x, 4800, 0.1);
    a.update (5.0);
    a.reset();
    a.update (0.1);
    hi.setSettings (settings (15));
    feed (hi, x, 19200, 0.1);
    hi.reset();
    gCounting.store (false);
    testkit::check (gAllocs.load() == 0, "no allocation after prepare", "%lld allocations in push / update / render / findResonances / setSettings / reset (48 and 192 kHz)",
                    gAllocs.load());

    // NaN safety: non-finite samples, time steps and settings leave no trace
    for (double rate : { 48000.0, 192000.0 })
    {
        SpectrumAnalyzer b;
        b.prepare (rate, 15);
        b.setSettings (settings (13));
        Vec bad = sineWave (rate, 1000, (size_t) (rate * 0.4));
        for (size_t i = 0; i < bad.size(); i += 97) bad[i] = std::numeric_limits<float>::quiet_NaN();
        for (size_t i = 40; i < bad.size(); i += 101) bad[i] = std::numeric_limits<float>::infinity();
        for (size_t i = 70; i < bad.size(); i += 103) bad[i] = -1.0e30f;
        feedRealtime (b, bad, rate);
        b.update (std::numeric_limits<double>::quiet_NaN());
        b.update (-1.0);
        AnalyzerSettings s = settings (13);
        s.tiltDbPerOct = std::numeric_limits<double>::quiet_NaN();
        s.smoothingOct = std::numeric_limits<double>::infinity();
        s.decayDbPerSec = std::numeric_limits<double>::quiet_NaN();
        s.fftOrder = 99;
        b.setSettings (s);
        b.update (1.0 / 60.0);
        bool finite = true;
        b.render (f.data(), (int) f.size(), v.data());
        for (float y : v) finite = finite && std::isfinite (y);
        b.renderRaw (f.data(), (int) f.size(), v.data());
        for (float y : v) finite = finite && std::isfinite (y);
        const int np = b.findResonances (p.data(), 6, std::numeric_limits<double>::quiet_NaN());
        for (int i = 0; i < np; ++i) finite = finite && std::isfinite (p[(size_t) i].freq) && std::isfinite (p[(size_t) i].db) && std::isfinite (p[(size_t) i].q);
        // then clean audio reads calibrated again (order clamped to 15)
        b.setSettings (settings (13));
        feedRealtime (b, sineWave (rate, 1000, (size_t) rate), rate);
        const double after = readRaw (b, 1000);
        char what[96];
        std::snprintf (what, sizeof (what), "non-finite input / settings / time leave finite state, fs %g", rate);
        testkit::check (finite && std::abs (after) <= 0.5, what, "outputs finite: %d; clean tone afterwards %.3f dB", (int) finite, after);
    }

    // determinism: same input and calls -> identical outputs
    {
        SpectrumAnalyzer c1, c2;
        for (auto* c : { &c1, &c2 }) { c->prepare (fs, 15); c->setSettings (settings (13, 1.0 / 6.0, 4.5)); feed (*c, x, 800, 1.0 / 60.0); }
        std::vector<float> v1 (f.size()), v2 (f.size()), r1 (f.size()), r2 (f.size());
        c1.render (f.data(), (int) f.size(), v1.data()); c2.render (f.data(), (int) f.size(), v2.data());
        c1.renderRaw (f.data(), (int) f.size(), r1.data()); c2.renderRaw (f.data(), (int) f.size(), r2.data());
        std::array<SpectrumAnalyzer::Peak, 6> p1 {}, p2 {};
        const int n1 = c1.findResonances (p1.data(), 6), n2 = c2.findResonances (p2.data(), 6);
        const bool same = std::memcmp (v1.data(), v2.data(), v1.size() * sizeof (float)) == 0
                       && std::memcmp (r1.data(), r2.data(), r1.size() * sizeof (float)) == 0
                       && n1 == n2 && std::memcmp (p1.data(), p2.data(), sizeof (p1)) == 0;
        testkit::check (same, "deterministic", "two instances bit-identical (render, renderRaw, %d resonances: %.1f Hz)", n1, n1 > 0 ? p1[0].freq : 0.0);
    }
}

int main()
{
    std::printf ("SpectrumAnalyzer\n");
    testCalibration();
    testSampleRates();
    testWhiteNoise();
    testToneOverNoise();
    testTones();
    testTilt();
    testBallistics();
    testDecay();
    testPeakHold();
    testResonances();
    testBehaviour();
    testRealtime();
    testCpu();
    return testkit::summary();
}
