// SpectrumAnalyzer (Analyzer.h): calibration (a full-scale sine reads 0 dB in renderRaw within 0.5 dB at any
// frequency between bins: every order 10 .. 16, sample rates 44.1 .. 192 kHz, every smoothing and level, up to
// 1.25 bins from DC and Nyquist; the display and dense / sparse render grids too), white noise flat with
// 1/3-octave smoothing (renderRaw and display, at the predicted level; and the default ballistics), the
// peak-preserving smoothing (a tone over noise, a weak steady tone, a tone that jumps, the clean floor beside a
// full-scale tone, the band energy kept in renderRaw), tilt exact, decay rate, peak hold, resonance finder on pink
// noise + resonance (rates, orders, two resonances, no false positives on plain pink noise or silence), update()
// cost per frame at orders 13 and 15, order switch and limit, update() return value, frequencies outside the
// spectrum, no allocation after prepare, NaN safety, determinism. Every check prints the measured value.
#include "TestKit.h"
#include "../../Source/dsp/Analyzer.h"

#include <array>
#include <atomic>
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

//======================================================================================================================
// Calibration: a sine of a given level at f0, after one frame of pure sine (N + hop samples pushed at once)
struct SineReading { double raw, peak, shown; };

static SineReading readSine (SpectrumAnalyzer& a, double fs, int order, double f0, double levelDb)
{
    a.reset();
    const int n = 1 << order;
    const Vec x = sineWave (fs, f0, (size_t) (n + n / 4), ampOf (levelDb));
    a.push (x.data(), (int) x.size());
    a.update (0.0);
    SineReading r;
    r.raw = readRaw (a, f0);
    r.shown = readShown (a, f0);   // the tests run with tilt 0
    // the peak of a dense render grid (0.1-bin steps over +-3 bins)
    const double bin = fs / n;
    std::array<double, 61> f {};
    std::array<float, 61> v {};
    for (int i = 0; i < 61; ++i) f[(size_t) i] = f0 + (i - 30) * 0.1 * bin;
    a.renderRaw (f.data(), 61, v.data());
    r.peak = *std::max_element (v.begin(), v.end());
    return r;
}

/** Worst errors over log-spaced frequencies 20 Hz .. 20 kHz, each at bin offsets 0, 1/4, 1/2, 3/4. */
struct SweepResult { double raw = 0, peak = 0, shown = 0, worstHz = 0; int cases = 0; };

static SweepResult sweep (double fs, int order, double smoothing, double levelDb = 0.0, int perDecade = 8)
{
    SpectrumAnalyzer a;
    a.prepare (fs, 15);
    a.setSettings (settings (order, smoothing));
    const double bin = fs / (1 << order);
    SweepResult s;
    for (int i = 0; i <= 3 * perDecade; ++i)
    {
        const double base = 20.0 * std::pow (10.0, (double) i / perDecade);
        for (double t : { 0.0, 0.25, 0.5, 0.75 })
        {
            const double f0 = (std::floor (base / bin) + t) * bin;
            if (f0 < 20.0 || f0 > std::min (20000.0, 0.45 * fs)) continue;
            const auto r = readSine (a, fs, order, f0, levelDb);
            const double e = std::abs (r.raw - levelDb);
            if (e > s.raw) { s.raw = e; s.worstHz = f0; }
            s.peak = std::max (s.peak, std::abs (r.peak - levelDb));
            s.shown = std::max (s.shown, std::abs (r.shown - levelDb));
            ++s.cases;
        }
    }
    return s;
}

static void testCalibration()
{
    std::printf ("Calibration: a full-scale sine reads 0 dB (peak) in renderRaw within 0.5 dB between bins\n");
    struct Case { double fs; int order; };
    for (const Case c : { Case { 44100, 12 }, Case { 44100, 13 }, Case { 44100, 15 }, Case { 48000, 12 }, Case { 48000, 13 },
                          Case { 48000, 14 }, Case { 48000, 15 }, Case { 96000, 13 }, Case { 96000, 15 }, Case { 192000, 15 } })
    {
        const auto s = sweep (c.fs, c.order, 1.0 / 6.0);
        char what[96];
        std::snprintf (what, sizeof (what), "sine reads 0 dB, fs %g order %d (1/6 oct)", c.fs, c.order);
        testkit::check (s.raw <= 0.5 && s.peak <= 0.5 && s.shown <= 0.5, what,
                        "%d tones: worst raw %.3f dB (at %.1f Hz), grid peak %.3f, display %.3f", s.cases, s.raw, s.worstHz, s.peak, s.shown);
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
    // tone interferes with its own mirror image inside the window's main lobe: documented, printed)
    {
        struct Edge { double fs; int order; };
        for (const Edge c : { Edge { 48000, 10 }, Edge { 48000, 16 }, Edge { 192000, 12 } })
        {
            SpectrumAnalyzer a;
            a.prepare (c.fs, 16);
            a.setSettings (settings (c.order));
            const int n = 1 << c.order, last = n / 2;
            const double bin = c.fs / n;
            double worst = 0, worstNear = 0;
            int cases = 0;
            const auto measure = [&] (double xb)
            {
                for (double ph : { 0.0, 0.7, 1.9 })
                {
                    a.reset();
                    const Vec x = sineWave (c.fs, xb * bin, (size_t) (n + n / 4), 1.0, ph);
                    a.push (x.data(), (int) x.size());
                    a.update (0.0);
                    const double e = std::abs (readRaw (a, xb * bin));
                    const double dist = std::min (xb, last - xb);
                    if (dist >= 1.25) { worst = std::max (worst, e); ++cases; }
                    else worstNear = std::max (worstNear, e);
                }
            };
            for (double xb = 0.5; xb <= 12.0; xb += 0.25) measure (xb);
            for (double xb = last - 12.0; xb <= last - 0.5; xb += 0.25) measure (xb);
            char what[96];
            std::snprintf (what, sizeof (what), "near DC and Nyquist, fs %g order %d (bin %.2f Hz)", c.fs, c.order, bin);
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
// White noise: flat (+-1 dB) with 1/3-octave smoothing, at the predicted level 10 log10 (12 s^2 / N)
static void testWhiteNoise()
{
    std::printf ("White noise reads flat with 1/3-octave smoothing\n");
    const double fs = 48000, rms = 0.25;
    const auto f = logFreqs (20, 20000, 241);
    for (int order : { 13, 15 })
    {
        const int n = 1 << order, hop = n / 4;
        SpectrumAnalyzer a;
        a.prepare (fs, 15);
        a.setSettings (settings (order, 1.0 / 3.0, 0.0, 1000.0));   // fast decay: the display shows each frame
        const Vec x = whiteNoise ((size_t) (fs * (order == 13 ? 40 : 90)), rms, 11u + (unsigned) order);
        std::vector<double> sumRaw (f.size(), 0.0), sumShown (f.size(), 0.0);
        std::vector<float> v (f.size());
        int frames = 0;
        for (size_t i = 0; i + (size_t) hop <= x.size(); i += (size_t) hop)
        {
            a.push (x.data() + i, hop);   // one hop per update: exactly one frame each
            a.update (1.0);
            if (i < (size_t) n) continue;   // warm-up: the first frames still hold the initial silence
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
        const double expected = toDbPow (12.0 * rms * rms / n);
        char what[96];
        std::snprintf (what, sizeof (what), "white noise flat in renderRaw, order %d (1/3 oct)", order);
        testkit::check (lo >= -1.0 && hi <= 1.0, what, "%d frames, 20 Hz .. 20 kHz: %+.2f / %+.2f dB around %.2f dB", frames, lo, hi, mean);
        std::snprintf (what, sizeof (what), "white noise at the predicted level, order %d", order);
        testkit::check (std::abs (mean - expected) <= 0.5, what, "mean %.2f dB, 10 log10 (12 s^2 / N) = %.2f dB", mean, expected);
        std::snprintf (what, sizeof (what), "white noise flat on the display too, order %d", order);
        testkit::check (loS >= -1.0 && hiS <= 1.0 && std::abs (meanS - mean) <= 0.5, what, "%+.2f / %+.2f dB around %.2f dB", loS, hiS, meanS);
    }

    // with the default ballistics (30 dB/s fall, updates at 60 Hz) the display rides the upper envelope of each
    // frame's fluctuation, which is larger where a band holds few bins: measured as the mean of the drawn dB
    {
        SpectrumAnalyzer a;
        a.prepare (fs, 15);
        a.setSettings (settings (13, 1.0 / 6.0, 0.0, 30.0));
        const Vec x = whiteNoise ((size_t) (fs * 30), rms, 17u);
        std::vector<double> sum (f.size(), 0.0), sq (f.size(), 0.0);
        std::vector<float> v (f.size());
        int count = 0;
        for (size_t i = 0; i + 800 <= x.size(); i += 800)
        {
            a.push (x.data() + i, 800);
            a.update (1.0 / 60.0);
            if (i < (size_t) fs * 2) continue;
            a.render (f.data(), (int) f.size(), v.data());
            for (size_t k = 0; k < f.size(); ++k) { sum[k] += v[k]; sq[k] += (double) v[k] * v[k]; }
            ++count;
        }
        const double expected = toDbPow (12.0 * rms * rms / 8192);
        double lo = 1e9, hi = -1e9, sdMax = 0, sdHi = 0;
        for (size_t k = 0; k < f.size(); ++k)
        {
            const double m = sum[k] / count, sd = std::sqrt (std::max (0.0, sq[k] / count - m * m));
            lo = std::min (lo, m - expected); hi = std::max (hi, m - expected);
            sdMax = std::max (sdMax, sd);
            if (f[k] >= 1000.0) sdHi = std::max (sdHi, sd);
        }
        testkit::check (lo >= -1.0 && hi <= 2.5, "display of white noise with default ballistics (1/6 oct, 30 dB/s)",
                        "drawn level %+.2f .. %+.2f dB from the calibrated noise level; jitter (sd) <= %.2f dB, above 1 kHz <= %.2f dB",
                        lo, hi, sdMax, sdHi);
    }
}

//======================================================================================================================
// Peak-preserving smoothing: a tone over noise keeps its level; the display floor around it is the noise floor
static void testToneOverNoise()
{
    std::printf ("Tones over noise (1/3-octave smoothing)\n");
    const double fs = 48000, rms = 0.01, f0 = 5003.7, toneDb = -20.0;
    const int n = 8192, hop = n / 4;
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
        a.update (1.0);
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

    // a weak steady tone, 18 dB above the noise in its 3-bin reading (tonal on the short average; a single frame
    // would need 16 .. 22 dB), keeps its level (reading = tone + noise in 3 bins)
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
            w.update (1.0);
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
        feed (p, sineWave (fs, 1000.3, (size_t) 8192 * 12), 8192, 1.0 / 60.0);   // one frame per update: shows the latest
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
        double sx = 0, sy = 0, sxx = 0, sxy = 0;
        const double m = (double) t.size();
        for (size_t i = 0; i < t.size(); ++i) { sx += t[i]; sy += level[i]; sxx += t[i] * t[i]; sxy += t[i] * level[i]; }
        const double slope = (m * sxy - sx * sy) / (m * sxx - sx * sx);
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
    for (const Case c : { Case { 48000, 13, 8 }, Case { 44100, 13, 8 }, Case { 48000, 15, 12 }, Case { 96000, 14, 8 } })
    {
        SpectrumAnalyzer a;
        a.prepare (c.fs, 15);
        a.setSettings (settings (c.order));
        Vec x = pinkNoise ((size_t) (c.fs * c.seconds), 0.1, 21u);
        resonate (x, c.fs, 3000.0, 12.0, 10.0);
        feed (a, x, (size_t) (c.fs / 60), 1.0 / 60.0);
        std::array<SpectrumAnalyzer::Peak, 6> p {};
        const int n = a.findResonances (p.data(), (int) p.size(), 6.0);
        const int i = n > 0 ? 0 : -1;
        const double err = i >= 0 ? 100.0 * (p[0].freq / 3000.0 - 1.0) : 999.0;
        char what[96];
        std::snprintf (what, sizeof (what), "3 kHz +12 dB Q 10 on pink noise found, fs %g order %d", c.fs, c.order);
        testkit::check (i == 0 && std::abs (err) <= 2.0, what, "%d found; strongest %.1f Hz (%+.2f %%), prominence %.1f dB, Q %.1f, display %.1f dB",
                        n, i >= 0 ? p[0].freq : 0.0, err, i >= 0 ? p[0].prominenceDb : 0.0f, i >= 0 ? p[0].q : 0.0f, i >= 0 ? p[0].db : 0.0f);
        if (c.order == 13 && c.fs == 48000)
            testkit::check (i == 0 && std::abs (p[0].prominenceDb - 12.0) <= 2.0 && std::abs (p[0].q / 10.0 - 1.0) <= 0.25,
                            "its prominence and Q describe the resonance", "prominence %.2f dB (12), Q %.2f (10)", p[0].prominenceDb, p[0].q);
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
        testkit::check (n == 2 && i3 == 0 && i0 == 1, "two resonances: both found, more prominent first",
                        "%d found: %.1f Hz (%.1f dB, Q %.1f), %.1f Hz (%.1f dB, Q %.1f)", n, n > 0 ? p[0].freq : 0.0, n > 0 ? p[0].prominenceDb : 0.0f,
                        n > 0 ? p[0].q : 0.0f, n > 1 ? p[1].freq : 0.0, n > 1 ? p[1].prominenceDb : 0.0f, n > 1 ? p[1].q : 0.0f);
    }

    // plain pink noise: nothing narrow stands 6 dB above the baseline
    {
        SpectrumAnalyzer a;
        a.prepare (48000, 15);
        a.setSettings (settings (13));
        feed (a, pinkNoise ((size_t) (48000 * 8), 0.1, 23u), 800, 1.0 / 60.0);
        std::array<SpectrumAnalyzer::Peak, 32> p {};
        const int n6 = a.findResonances (p.data(), (int) p.size(), 6.0);
        const int all = a.findResonances (p.data(), (int) p.size(), 0.0);
        testkit::check (n6 == 0, "no resonance on plain pink noise", "%d at >= 6 dB; most prominent candidate %.2f dB (%d candidates >= 3 dB)",
                        n6, all > 0 ? p[0].prominenceDb : 0.0f, all);
    }

    // silence: nothing
    {
        SpectrumAnalyzer a;
        a.prepare (48000, 15);
        feed (a, Vec (48000, 0.0f), 800, 1.0 / 60.0);
        std::array<SpectrumAnalyzer::Peak, 4> p {};
        const int n = a.findResonances (p.data(), (int) p.size(), 0.0);
        testkit::check (n == 0, "no resonance in silence", "%d", n);
    }
}

//======================================================================================================================
// Gates: the UI thread runs three analysers (pre, post, side-chain). At 48 kHz order 13 makes 23.4 frames/s each,
// so 1 ms per frame keeps all three under 7 % of the message thread; order 15 makes 5.9 frames/s, so 4 ms keeps
// them under 7 % too (about 2 ms of it is RealFft's order-15 transform).
static void testCpu()
{
    std::printf ("CPU (thread time)\n");
    const double scale = testkit::cpuGateScale();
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
            const double ti = testkit::timeIt ([&] { a.update (1.0 / 60.0); });   // exactly one frame (+ resonance analysis)
            t += ti;
            worst = std::max (worst, ti);
        }
        const double perFrameMs = 1e3 * t / frames;
        const double gateMs = (order == 13 ? 1.0 : 4.0) * scale;
        char what[96];
        std::snprintf (what, sizeof (what), "update() per frame, order %d (gate %.1f ms)", order, gateMs);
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

    // update() reports changes: nothing to do -> false; a frame -> true; decaying -> true; fully decayed -> false
    {
        SpectrumAnalyzer a;
        a.prepare (fs, 15);
        a.setSettings (settings (13, 1.0 / 6.0, 0.0, 120.0));
        const bool idle = a.update (1.0 / 60.0);
        const Vec x = sineWave (fs, 1000, 2048);
        a.push (x.data(), 2048);
        const bool frame = a.update (1.0 / 60.0);
        const bool decaying = a.update (1.0 / 60.0);
        for (int i = 0; i < 200; ++i) a.update (1.0 / 60.0);   // 3.3 s at 120 dB/s: far below the floor
        const bool settled = a.update (1.0 / 60.0);
        testkit::check (! idle && frame && decaying && ! settled, "update() returns whether anything changed",
                        "idle %d, new frame %d, decaying %d, decayed %d", (int) idle, (int) frame, (int) decaying, (int) settled);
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
    SpectrumAnalyzer a;
    a.prepare (fs, 15);
    a.setSettings (settings (13));
    Vec x = pinkNoise ((size_t) fs * 3, 0.1, 31u);
    resonate (x, fs, 2000, 12, 8);
    const auto f = logFreqs (10, 30000, 512);
    std::vector<float> v (f.size());
    std::array<SpectrumAnalyzer::Peak, 6> p {};

    gAllocs.store (0);
    gCounting.store (true);
    feed (a, x, 800, 1.0 / 60.0);
    a.render (f.data(), (int) f.size(), v.data());
    a.renderRaw (f.data(), (int) f.size(), v.data());
    a.findResonances (p.data(), 6);
    a.setSettings (settings (15, 1.0 / 3.0, 4.5, 60.0, true));
    a.update (0.0);
    a.setSettings (settings (12, 0.0, 4.5, 60.0, false));
    feed (a, x, 4800, 0.1);
    a.reset();
    a.update (0.1);
    gCounting.store (false);
    testkit::check (gAllocs.load() == 0, "no allocation after prepare", "%lld allocations in push / update / render / findResonances / setSettings / reset",
                    gAllocs.load());

    // NaN safety: non-finite samples, time steps and settings leave no trace
    {
        SpectrumAnalyzer b;
        b.prepare (fs, 15);
        b.setSettings (settings (13));
        Vec bad = sineWave (fs, 1000, 20000);
        for (size_t i = 0; i < bad.size(); i += 97) bad[i] = std::numeric_limits<float>::quiet_NaN();
        for (size_t i = 40; i < bad.size(); i += 101) bad[i] = std::numeric_limits<float>::infinity();
        for (size_t i = 70; i < bad.size(); i += 103) bad[i] = -1.0e30f;
        feed (b, bad, 800, 1.0 / 60.0);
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
        feed (b, sineWave (fs, 1000, (size_t) fs), 800, 1.0 / 60.0);
        const double after = readRaw (b, 1000);
        testkit::check (finite && std::abs (after) <= 0.5, "non-finite input / settings / time leave finite state",
                        "outputs finite: %d; clean tone afterwards %.3f dB", (int) finite, after);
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
    testWhiteNoise();
    testToneOverNoise();
    testTilt();
    testDecay();
    testPeakHold();
    testResonances();
    testBehaviour();
    testRealtime();
    testCpu();
    return testkit::summary();
}
