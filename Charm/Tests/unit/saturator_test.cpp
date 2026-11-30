// Saturator unit tests: measurable requirements from DESIGN.md section 1, plus robustness and CPU.

#include "Saturator.h"
#include "TestKit.h"

#include <algorithm>
#include <complex>
#include <cstdio>
#include <ctime>
#include <limits>
#include <random>

using namespace testkit;
using charm::Saturator;

namespace
{
Saturator::Params makeParams (float drive, float character, float bias = 0, float tone = 0, float mix = 1)
{
    Saturator::Params p;
    p.drive = drive; p.character = character; p.bias = bias; p.tone = tone; p.mix = mix;
    return p;
}

/** Processes L/R in place in blocks of `block` samples (last block clamped). */
void runBlocks (Saturator& s, Vec& L, Vec& R, int block)
{
    for (size_t i = 0; i < L.size(); i += (size_t) block)
        s.process (&L[i], &R[i], (int) std::min ((size_t) block, L.size() - i));
}

/** Runs a mono test signal through both channels (in blocks). Returns the left output. */
Vec render (double sr, const Vec& in, const Saturator::Params& p, int block = 256, Vec* rightOut = nullptr)
{
    Saturator s;
    s.setParams (p);
    s.prepare (sr, block);
    Vec L = in, R = in;
    for (size_t i = 0; i < L.size(); i += (size_t) block)
    {
        const int n = (int) std::min ((size_t) block, L.size() - i);
        s.process (&L[i], &R[i], n);
    }
    if (rightOut != nullptr) *rightOut = R;
    return L;
}

Vec pinkNoise (double sr, double seconds, double targetRms, unsigned seed = 7)
{
    std::mt19937 rng (seed);
    testkit::Normal<double> nd (0.0, 1.0);
    Vec v ((size_t) (sr * seconds));
    double b0 = 0, b1 = 0, b2 = 0;   // Paul Kellet's economy pink filter (-3 dB/oct, +-0.5 dB)
    for (auto& x : v)
    {
        const double w = nd (rng);
        b0 = 0.99765 * b0 + w * 0.0990460;
        b1 = 0.96300 * b1 + w * 0.2965164;
        b2 = 0.57000 * b2 + w * 1.0526913;
        x = (float) (b0 + b1 + b2 + w * 0.1848);
    }
    const double r = rms (v);
    for (auto& x : v) x = (float) (x * targetRms / r);
    return v;
}

/** THD (harmonics 2..10 below 0.45 fs and 20 kHz) relative to the fundamental, in dB. */
double thdDb (const Vec& y, double sr, double f0, size_t a, size_t b)
{
    const double h1 = toneAmplitude (y, sr, f0, a, b);
    double e = 0;
    for (int h = 2; h <= 10; ++h)
    {
        const double f = h * f0;
        if (f > std::min (0.45 * sr, 20000.0)) break;
        const double m = toneAmplitude (y, sr, f, a, b);
        e += m * m;
    }
    return db (std::sqrt (e) / std::max (h1, 1e-30));
}

/** In-place iterative radix-2 FFT. */
void fft (std::vector<std::complex<double>>& x)
{
    const size_t n = x.size();
    for (size_t i = 1, j = 0; i < n; ++i)
    {
        size_t bit = n >> 1;
        for (; j & bit; bit >>= 1) j ^= bit;
        j ^= bit;
        if (i < j) std::swap (x[i], x[j]);
    }
    for (size_t len = 2; len <= n; len <<= 1)
    {
        const double ang = -2.0 * kPi / (double) len;
        const std::complex<double> wl (std::cos (ang), std::sin (ang));
        for (size_t i = 0; i < n; i += len)
        {
            std::complex<double> w (1.0, 0.0);
            for (size_t k = 0; k < len / 2; ++k)
            {
                const auto u = x[i + k], t = w * x[i + k + len / 2];
                x[i + k] = u + t;
                x[i + k + len / 2] = u - t;
                w *= wl;
            }
        }
    }
}

/** Blackman-Harris (4-term, -92 dB sidelobes) magnitude spectrum of y[a, a+n). */
std::vector<double> spectrum (const Vec& y, size_t a, size_t n)
{
    std::vector<std::complex<double>> x (n);
    for (size_t i = 0; i < n; ++i)
    {
        const double t = 2.0 * kPi * (double) i / (double) n;
        const double w = 0.35875 - 0.48829 * std::cos (t) + 0.14128 * std::cos (2 * t) - 0.01168 * std::cos (3 * t);
        x[i] = w * y[a + i];
    }
    fft (x);
    std::vector<double> m (n / 2);
    for (size_t i = 0; i < n / 2; ++i) m[i] = std::abs (x[i]);
    return m;
}

/** Largest non-harmonic component (dB re fundamental) in 20 Hz .. 20 kHz for a sine at f0. Bins within
    +-12 of the true (unaliased, below fs/2) harmonics and of DC are excluded. */
double worstAliasDb (const Vec& y, double sr, double f0, double* atHz = nullptr)
{
    const size_t n = 32768, a = y.size() - n - 1000;
    const auto m = spectrum (y, a, n);
    const double binHz = sr / (double) n;
    double fund = 0;
    const size_t f0bin = (size_t) std::lround (f0 / binHz);
    for (size_t i = f0bin - 3; i <= f0bin + 3; ++i) fund = std::max (fund, m[i]);
    double worst = 0, worstHz = 0;
    for (size_t i = (size_t) (20.0 / binHz); i < m.size() && (double) i * binHz <= 20000.0; ++i)
    {
        bool harmonic = false;
        for (double h = f0; h < 0.5 * sr; h += f0)
            if (std::abs ((double) i - h / binHz) <= 12.0) harmonic = true;
        if (harmonic) continue;
        if (m[i] > worst) { worst = m[i]; worstHz = (double) i * binHz; }
    }
    if (atHz != nullptr) *atHz = worstHz;
    return db (worst / fund);
}

double maxJump (const Vec& y, size_t a, size_t b)
{
    double j = 0;
    for (size_t i = std::max<size_t> (a, 1); i < std::min (b, y.size()); ++i) j = std::max (j, (double) std::abs (y[i] - y[i - 1]));
    return j;
}
} // namespace

// =====================================================================================================

static void testFilterDesign()
{
    std::printf ("\n[half-band design / linear path]\n");
    // Designed coefficient sets: verify the stopband numerically on the polyphase transfer function.
    struct Case { double tbw; double minDb; } cases[] = { { 0.0465, 100 }, { 0.0833, 100 }, { 0.22, 100 } };
    for (const auto& c : cases)
    {
        const int n = charm::saturator_detail::halfbandCoefsFor (c.minDb, c.tbw, 8);
        double a[8];
        charm::saturator_detail::designHalfband (n, c.tbw, a);
        double worstStop = 0, worstPass = 0;
        for (int i = 0; i <= 8000; ++i)
        {
            const double f = 0.5 * i / 8000.0;
            const std::complex<double> z = std::polar (1.0, 2.0 * kPi * f), z2 = z * z;
            std::complex<double> A0 = 1.0, A1 = 1.0;
            for (int k = 0; k < n; ++k) ((k & 1) ? A1 : A0) *= (a[k] + 1.0 / z2) / (1.0 + a[k] / z2);
            const double mag = std::abs (0.5 * (A0 + A1 / z));
            if (f >= 0.25 + c.tbw / 2) worstStop = std::max (worstStop, mag);
            if (f <= 0.25 - c.tbw / 2) worstPass = std::max (worstPass, std::abs (db (mag)));
        }
        char what[96];
        std::snprintf (what, sizeof (what), "half-band tbw %.4f (%d coefs): stopband >= 100 dB, flat passband", c.tbw, n);
        check (db (worstStop) <= -100.0 && worstPass < 1e-3, what, "stop %.1f dB, ripple %.1e dB", db (worstStop), worstPass);
    }

    // Engaged but linear (drive 1e-4): the up/down chain must be magnitude-flat over the audio band, and
    // the oversampled-domain dry/wet blend must not comb-filter (mix 0.5 == mix 1).
    for (double sr : { 44100.0, 48000.0 })
    {
        double worst = 0, worstMix = 0;
        for (double f : { 30.0, 100.0, 1000.0, 5000.0, 10000.0, 15000.0, 18000.0, 20000.0 })
        {
            const Vec in = sine (sr, f, 1.0, 0.25f);
            const Vec y1 = render (sr, in, makeParams (1e-4f, 1.0f, 0, 0.7f, 1.0f));
            const Vec y2 = render (sr, in, makeParams (1e-4f, 1.0f, 0, 0.7f, 0.5f));
            const size_t a = in.size() / 2, b = in.size();
            const double g1 = db (rms (y1, a, b) / rms (in, a, b));
            const double g2 = db (rms (y2, a, b) / rms (in, a, b));
            worst = std::max (worst, std::abs (g1));
            worstMix = std::max (worstMix, std::abs (g2));
        }
        char what[96];
        std::snprintf (what, sizeof (what), "linear path flat 30 Hz..20 kHz @ %.1f kHz (mix 1 / mix 0.5)", sr / 1000);
        check (worst < 0.1 && worstMix < 0.1, what, "max dev %.4f dB / %.4f dB", worst, worstMix);
    }

    // Measured group delay matches the reported one (2 kHz tone: far enough above the DC blocker that its
    // phase lead is < 0.01 samples, low enough that the half-band group delay is still its LF value).
    {
        const double sr = 48000;
        Saturator s;
        s.prepare (sr, 256);
        const Vec in = sine (sr, 2000.0, 1.0, 0.25f);
        const Vec y = render (sr, in, makeParams (1e-4f, 0.0f));
        // cross-correlate the second half at fractional lags
        double best = -1e9, bestLag = 0;
        for (double lag = 0; lag < 20; lag += 0.01)
        {
            double acc = 0;
            for (size_t i = 24000; i < 48000; ++i)
            {
                const double ref = 0.25 * std::sin (2 * kPi * 2000.0 * ((double) i - lag) / sr);
                acc += ref * y[i];
            }
            if (acc > best) { best = acc; bestLag = lag; }
        }
        check (std::abs (bestLag - s.getGroupDelaySamples()) < 0.1, "measured group delay == getGroupDelaySamples()",
               "measured %.2f, reported %.2f samples (stopband %.0f dB)", bestLag, s.getGroupDelaySamples(), s.getStopbandDb());
    }
}

static void testTransparency()
{
    std::printf ("\n[drive 0 transparency]\n");
    const double sr = 48000;
    Vec in = noise (sr, 1.0, 0.3f, 3);
    const Vec s = sine (sr, 997.0, 1.0, 0.5f);
    for (size_t i = 0; i < in.size(); ++i) in[i] += s[i];

    double worst = 0;
    for (float c : { 0.0f, 1.0f, 2.0f })
        for (float bias : { -1.0f, 0.0f, 1.0f })
            for (float tone : { -1.0f, 1.0f })
            {
                const Vec y = render (sr, in, makeParams (0.0f, c, bias, tone, 1.0f));
                for (size_t i = 0; i < in.size(); ++i) worst = std::max (worst, (double) std::abs (y[i] - in[i]));
            }
    check (worst == 0.0, "drive 0: output == input (bit-exact, all character/bias/tone)", "max |diff| %.3g", worst);

    {
        const Vec y = render (sr, in, makeParams (0.8f, 2.0f, 0.5f, 0.0f, 0.0f));
        double w = 0;
        for (size_t i = 0; i < in.size(); ++i) w = std::max (w, (double) std::abs (y[i] - in[i]));
        check (w == 0.0, "mix 0: output == input (bit-exact)", "max |diff| %.3g", w);
    }

    // automate drive 0.6 -> 0: after the release the path is bypassed again and output == input
    {
        Saturator sat;
        sat.setParams (makeParams (0.6f, 1.0f, 0.3f, 0.2f));
        sat.prepare (sr, 256);
        Vec L = in, R = in;
        const size_t half = L.size() / 4;
        for (size_t i = 0; i < L.size(); i += 256)
        {
            if (i >= half) sat.setParams (makeParams (0.0f, 1.0f, 0.3f, 0.2f));
            const int n = (int) std::min<size_t> (256, L.size() - i);
            sat.process (&L[i], &R[i], n);
        }
        double res = 0;
        for (size_t i = L.size() / 2; i < L.size(); ++i) res = std::max (res, (double) std::abs (L[i] - in[i]));
        check (db (res) < -90.0 && ! sat.isEngaged(), "drive 0.6 -> 0: residual vs input after release", "%.1f dB", db (res));
    }

    // THD at drive 0 and at the smallest engaged drive (linear path through the oversampler)
    {
        const Vec x = sine (sr, 1000.0, 2.0, 0.5f);
        const Vec y0 = render (sr, x, makeParams (0.0f, 1.0f));
        const Vec y1 = render (sr, x, makeParams (1e-4f, 2.0f, 0.0f, 1.0f));
        const double t0 = thdDb (y0, sr, 1000, 48000, 96000), t1 = thdDb (y1, sr, 1000, 48000, 96000);
        check (t0 < -90.0, "drive 0: THD < -90 dB", "%.1f dB", t0);
        check (t1 < -90.0, "drive 1e-4 (engaged, oversampled): THD < -90 dB", "%.1f dB", t1);
        const double lvl = db (rms (y1, 48000, 96000) / rms (x, 48000, 96000));
        check (std::abs (lvl) < 0.01, "drive 1e-4: no level change", "%.4f dB", lvl);
    }

    // tone is an emphasis pair, not an EQ: on the linear path it cancels
    {
        const Vec x = pinkNoise (sr, 1.0, 0.1);
        const Vec yA = render (sr, x, makeParams (1e-4f, 0.0f, 0, -1.0f));
        const Vec yB = render (sr, x, makeParams (1e-4f, 0.0f, 0, 1.0f));
        const Vec yC = render (sr, x, makeParams (1e-4f, 0.0f, 0, 0.0f));
        double res = 0;
        for (size_t i = 4800; i < x.size(); ++i) res = std::max ({ res, (double) std::abs (yA[i] - yC[i]), (double) std::abs (yB[i] - yC[i]) });
        check (db (res / peak (x)) < -80.0, "tone +-1 cancels on the linear path (P * D = 1)", "residual %.1f dB re peak", db (res / peak (x)));
    }
}

static void testThdMonotonic()
{
    std::printf ("\n[THD vs drive, 1 kHz sine at -18 dBFS]\n");
    const double sr = 48000;
    const Vec x = sine (sr, 1000.0, 3.0, 0.1259f);
    for (float c : { 0.0f, 0.5f, 1.0f, 1.5f, 2.0f })
    {
        std::printf ("    char %.1f:", c);
        double prev = -1e9;
        bool mono = true;
        for (int i = 0; i <= 20; ++i)
        {
            const float d = (float) i / 20.0f;
            const Vec y = render (sr, x, makeParams (d, c));
            const double t = thdDb (y, sr, 1000, 96000, 144000);
            if (i % 4 == 0) std::printf (" d%.1f=%.1f", d, t);
            if (! (t > prev)) mono = false;
            prev = t;
        }
        std::printf ("\n");
        char what[80];
        std::snprintf (what, sizeof (what), "THD strictly increasing with drive (character %.1f)", c);
        check (mono, what, "21 steps");
    }

    // also at a hot level (-6 dBFS), where the curves are deep in saturation
    for (float c : { 0.0f, 1.0f, 2.0f })
    {
        const Vec xh = sine (sr, 1000.0, 3.0, 0.5f);
        double prev = -1e9;
        bool mono = true;
        for (int i = 0; i <= 10; ++i)
        {
            const Vec y = render (sr, xh, makeParams ((float) i / 10.0f, c));
            const double t = thdDb (y, sr, 1000, 96000, 144000);
            if (! (t > prev)) mono = false;
            prev = t;
        }
        char what[80];
        std::snprintf (what, sizeof (what), "THD increasing with drive at -6 dBFS (character %.0f)", c);
        check (mono, what, "max THD %.1f dB", prev);
    }
}

static void testLevelTracking()
{
    std::printf ("\n[auto gain: output level tracks input, drive 0..1]\n");
    const double sr = 48000;
    const Vec sn = sine (sr, 1000.0, 5.0, 0.1259f);          // -18 dBFS sine (RMS -21 dBFS)
    const Vec pk = pinkNoise (sr, 5.0, 0.1259 / std::sqrt (2.0)); // -18 dBFS (AES17 RMS) pink noise
    struct Sig { const char* name; const Vec* v; } sigs[] = { { "sine", &sn }, { "pink", &pk } };
    for (const auto& s : sigs)
        for (float c : { 0.0f, 0.5f, 1.0f, 1.5f, 2.0f })
        {
            double worst = 0;
            for (int i = 0; i <= 10; ++i)
            {
                const Vec y = render (sr, *s.v, makeParams ((float) i / 10.0f, c));
                const size_t a = (size_t) (3.5 * sr), b = s.v->size();
                const double dev = db (rms (y, a, b) / rms (*s.v, a, b));
                if (std::abs (dev) > std::abs (worst)) worst = dev;
            }
            char what[96];
            std::snprintf (what, sizeof (what), "level within +-1.5 dB, %s, character %.1f", s.name, c);
            check (std::abs (worst) <= 1.5, what, "worst %+.2f dB", worst);
        }

    // extra: tone extremes and bias (not in the spec, but the auto gain should still hold)
    {
        double worst = 0;
        for (float tone : { -1.0f, 1.0f })
            for (float bias : { -1.0f, 1.0f })
                for (float d : { 0.3f, 0.7f, 1.0f })
                    for (float c : { 0.0f, 1.0f, 2.0f })
                    {
                        const Vec y = render (sr, pk, makeParams (d, c, bias, tone));
                        const size_t a = (size_t) (3.5 * sr), b = pk.size();
                        const double dev = db (rms (y, a, b) / rms (pk, a, b));
                        if (std::abs (dev) > std::abs (worst)) worst = dev;
                    }
        check (std::abs (worst) <= 1.5, "level within +-1.5 dB with tone/bias extremes (pink)", "worst %+.2f dB", worst);
    }
    // dynamic behaviour on 21 dB level steps (band-limited noise -33 / -12 dBFS): the makeup must not swell
    // or hang for long, and must never boost a quiet passage by more than the 3 dB window after 200 ms
    {
        Vec x = noise (sr, 6.0, 1.0f, 3);
        float lp = 0;
        for (size_t i = 0; i < x.size(); ++i)
        {
            lp += 0.2f * (x[i] - lp);
            const double t = (double) i / sr;
            x[i] = 2.0f * lp * ((t < 1.5 || (t >= 3.0 && t < 4.5)) ? 0.0316f : 0.398f);
        }
        for (float c : { 0.0f, 1.0f, 2.0f })
            for (float d : { 0.5f, 1.0f })
            {
                const Vec y = render (sr, x, makeParams (d, c));
                double worstLate = 0, worstEarly = 0;
                for (double stepAt : { 1.5, 3.0, 4.5 })
                {
                    // 100 ms windows (in 50 ms steps): 50 ms of saturated noise has ~0.5 dB of estimation noise of its
                    // own, which made the result depend on the noise realisation rather than on the makeup gain
                    for (double t = stepAt; t < stepAt + 1.35; t += 0.05)
                    {
                        const size_t a = (size_t) (t * sr), b = a + (size_t) (0.1 * sr);
                        const double dev = db (rms (y, a, b) / rms (x, a, b));
                        if (t < stepAt + 0.2) worstEarly = std::max (worstEarly, std::abs (dev));
                        else worstLate = std::max (worstLate, std::abs (dev));
                    }
                }
                char what[96];
                std::snprintf (what, sizeof (what), "21 dB level steps, character %.0f drive %.1f: settles (<= 3.5 dB after 200 ms)", c, d);
                check (worstLate <= 3.5, what, "first 200 ms %.1f dB, after %.1f dB", worstEarly, worstLate);
            }
    }
    // extra: a hot master-bus level
    {
        const Vec hot = pinkNoise (sr, 5.0, 0.25, 11);    // -12 dBFS RMS
        double worst = 0;
        for (float d : { 0.5f, 1.0f })
            for (float c : { 0.0f, 1.0f, 2.0f })
            {
                const Vec y = render (sr, hot, makeParams (d, c));
                const double dev = db (rms (y, (size_t) (3.5 * sr), hot.size()) / rms (hot, (size_t) (3.5 * sr), hot.size()));
                if (std::abs (dev) > std::abs (worst)) worst = dev;
            }
        check (std::abs (worst) <= 1.5, "level within +-1.5 dB at -12 dBFS RMS pink", "worst %+.2f dB", worst);
    }
}

static void testAliasing()
{
    std::printf ("\n[aliasing, 7 kHz sine]\n");
    const double sr = 48000;
    {
        const Vec x = sine (sr, 7000.0, 2.0, 0.5f);   // -6 dBFS
        const Vec y = render (sr, x, makeParams (0.7f, 2.0f));
        double hz = 0;
        const double a = worstAliasDb (y, sr, 7000.0, &hz);
        check (a < -60.0, "fuzz, drive 0.7, -6 dBFS: non-harmonic < -60 dB re fundamental", "%.1f dB (at %.0f Hz)", a, hz);
    }
    // informative sweep (levels / characters / drive)
    std::printf ("    worst alias dB re fundamental:\n");
    for (float amp : { 0.25f, 0.5f, 0.9f })
    {
        std::printf ("      %5.1f dBFS:", db (amp));
        for (float c : { 0.0f, 1.0f, 2.0f })
            for (float d : { 0.7f, 1.0f })
            {
                const Vec x = sine (sr, 7000.0, 2.0, amp);
                const Vec y = render (sr, x, makeParams (d, c));
                std::printf ("  c%.0f/d%.1f %6.1f", c, d, worstAliasDb (y, sr, 7000.0));
            }
        std::printf ("\n");
    }
    {
        const Vec x = sine (sr, 7000.0, 2.0, 0.25f);   // -12 dBFS
        const Vec y = render (sr, x, makeParams (0.7f, 2.0f));
        const double a = worstAliasDb (y, sr, 7000.0);
        check (a < -60.0, "fuzz, drive 0.7, -12 dBFS: non-harmonic < -60 dB", "%.1f dB", a);
    }
    {
        const Vec x = sine (44100, 7000.0, 2.0, 0.5f);
        const Vec y = render (44100, x, makeParams (0.7f, 2.0f));
        const double a = worstAliasDb (y, 44100, 7000.0);
        check (a < -60.0, "fuzz, drive 0.7, -6 dBFS @ 44.1 kHz: non-harmonic < -60 dB", "%.1f dB", a);
    }
}

static void testCharacter()
{
    std::printf ("\n[character]\n");
    const double sr = 48000;
    const Vec x = sine (sr, 1000.0, 2.0, 0.1259f);
    double h2[3], h3[3];
    for (int c = 0; c < 3; ++c)
    {
        const Vec y = render (sr, x, makeParams (0.5f, (float) c));
        const double f = toneAmplitude (y, sr, 1000, 48000, 96000);
        h2[c] = db (toneAmplitude (y, sr, 2000, 48000, 96000) / f);
        h3[c] = db (toneAmplitude (y, sr, 3000, 48000, 96000) / f);
    }
    std::printf ("    drive 0.5, -18 dBFS: H2/H3 tape %.1f/%.1f  tube %.1f/%.1f  fuzz %.1f/%.1f dB\n",
                 h2[0], h3[0], h2[1], h3[1], h2[2], h3[2]);
    check (h2[1] > h2[0] + 20.0, "tube: stronger 2nd harmonic than tape (> +20 dB)", "tube %.1f dB vs tape %.1f dB", h2[1], h2[0]);
    check (h3[0] > h2[0] + 20.0, "tape: odd-heavy (H3 >> H2)", "H3 %.1f vs H2 %.1f dB", h3[0], h2[0]);

    // fuzz is the densest: more energy in harmonics 5..19 than tube and tape at the same drive
    {
        const Vec xs = sine (sr, 500.0, 2.0, 0.1259f);
        double dense[3];
        for (int c = 0; c < 3; ++c)
        {
            const Vec y = render (sr, xs, makeParams (0.6f, (float) c));
            const double f = toneAmplitude (y, sr, 500, 48000, 96000);
            double e = 0;
            for (int h = 5; h < 20; ++h) { const double m = toneAmplitude (y, sr, 500.0 * h, 48000, 96000); e += m * m; }
            dense[c] = db (std::sqrt (e) / f);
        }
        check (dense[2] > dense[1] + 6 && dense[2] > dense[0] + 6, "fuzz: densest upper harmonics (H5..H19)",
               "tape %.1f tube %.1f fuzz %.1f dB", dense[0], dense[1], dense[2]);
    }

    // tone changes the distortion colour: energy of the upper harmonics of a 200 Hz tone
    {
        const Vec xs = sine (sr, 200.0, 2.0, 0.25f);
        double up[3];
        int idx = 0;
        for (float tone : { -1.0f, 0.0f, 1.0f })
        {
            const Vec y = render (sr, xs, makeParams (0.5f, 1.0f, 0.0f, tone));
            const double f = toneAmplitude (y, sr, 200, 48000, 96000);
            double e = 0;
            for (int h = 10; h <= 60; ++h) { const double m = toneAmplitude (y, sr, 200.0 * h, 48000, 96000); e += m * m; }
            up[idx++] = db (std::sqrt (e) / f);
        }
        check (up[2] > up[1] + 3 && up[1] > up[0] + 3, "tone: bright -> more upper harmonics, dark -> fewer",
               "dark %.1f / mid %.1f / bright %.1f dB", up[0], up[1], up[2]);
    }

    // tape: gentle HF loss. Two-tone at a level where the curve is still linear (the auto gain levels the
    // broadband RMS, so the HF loss shows as the 15 kHz / 1 kHz balance).
    {
        Vec two = sine (sr, 1000.0, 2.0, 0.002f);
        const Vec hf = sine (sr, 15000.0, 2.0, 0.0005f);
        for (size_t i = 0; i < two.size(); ++i) two[i] += hf[i];
        const Vec y = render (sr, two, makeParams (1.0f, 0.0f));
        const double ratioIn = db (0.0005 / 0.002);
        const double ratioOut = db (toneAmplitude (y, sr, 15000, 48000, 96000) / toneAmplitude (y, sr, 1000, 48000, 96000));
        const Vec yT = render (sr, two, makeParams (1.0f, 1.0f));   // tube: no HF loss
        const double ratioTube = db (toneAmplitude (yT, sr, 15000, 48000, 96000) / toneAmplitude (yT, sr, 1000, 48000, 96000));
        check (ratioOut - ratioIn < -0.5 && ratioOut - ratioIn > -3.0 && std::abs (ratioTube - ratioIn) < 0.1,
               "tape: gentle HF loss at 15 kHz (-0.5..-3 dB; tube flat)", "tape %.2f dB, tube %.2f dB", ratioOut - ratioIn, ratioTube - ratioIn);
    }
}

static void testDc()
{
    std::printf ("\n[DC with bias]\n");
    const double sr = 48000;
    double worst = 0, worstSil = 0;
    for (float c : { 0.0f, 1.0f, 2.0f })
        for (float bias : { -1.0f, 1.0f })
        {
            const Vec x = sine (sr, 1000.0, 3.0, 0.25f);
            const Vec y = render (sr, x, makeParams (0.7f, c, bias));
            double mean = 0;
            for (size_t i = 2 * 48000; i < 3 * 48000; ++i) mean += y[i];
            worst = std::max (worst, std::abs (mean / 48000.0));

            const Vec z (48000, 0.0f);
            const Vec ys = render (sr, z, makeParams (0.7f, c, bias));
            worstSil = std::max (worstSil, peak (ys));
        }
    check (db (worst) < -80.0, "DC < -80 dBFS with bias +-1 (sine, drive 0.7, all characters)", "%.1f dBFS", db (worst));
    check (db (worstSil) < -80.0, "silence in -> silence out with bias +-1", "peak %.1f dBFS", db (worstSil));

    // and the bias really adds even harmonics
    const Vec x = sine (sr, 1000.0, 2.0, 0.1259f);
    const Vec y0 = render (sr, x, makeParams (0.5f, 0.0f, 0.0f)), y1 = render (sr, x, makeParams (0.5f, 0.0f, 1.0f));
    const double a0 = db (toneAmplitude (y0, sr, 2000, 48000, 96000)), a1 = db (toneAmplitude (y1, sr, 2000, 48000, 96000));
    check (a1 > a0 + 20, "bias adds asymmetry (tape H2 +20 dB with bias 1)", "%.1f -> %.1f dBFS", a0, a1);
}

static void testStability()
{
    std::printf ("\n[stability under random automation]\n");
    for (double sr : { 44100.0, 48000.0, 96000.0, 192000.0 })
    {
        Saturator s;
        s.prepare (sr, 1024);
        std::mt19937 rng (1234);
        testkit::UniformReal<float> u01 (0.0f, 1.0f);
        const size_t total = (size_t) (sr * 6.0);
        Vec L (total), R (total);
        testkit::Normal<float> nd (0.0f, 1.0f);
        // test signal: segments of noise, sines, bursts, silence and overs
        for (size_t i = 0; i < total; ++i)
        {
            const double t = (double) i / sr;
            const int seg = (int) (t * 2.0) % 6;
            float v = 0;
            switch (seg)
            {
                case 0: v = 0.5f * nd (rng); break;
                case 1: v = 0.9f * (float) std::sin (2 * kPi * 110.0 * t); break;
                case 2: v = (std::fmod (t, 0.25) < 0.01) ? 1.0f : 0.0f; break;              // clicks
                case 3: v = 0.0f; break;                                                      // silence
                case 4: v = 2.0f * (float) std::sin (2 * kPi * 3000.0 * t); break;           // +6 dBFS over
                default: v = 1e-30f * nd (rng); break;                                        // denormal-range input
            }
            L[i] = v;
            R[i] = (seg == 1) ? -v : v * 0.7f;
        }
        double pk = 0;
        bool finiteOk = true;
        for (size_t i = 0; i < total;)
        {
            const int n = 1 + (int) (u01 (rng) * 1023.0f);
            const int len = (int) std::min<size_t> ((size_t) n, total - i);
            Saturator::Params p;
            p.drive = u01 (rng) < 0.15f ? 0.0f : u01 (rng);
            p.character = 2.0f * u01 (rng);
            p.bias = 2.0f * u01 (rng) - 1.0f;
            p.tone = 2.0f * u01 (rng) - 1.0f;
            p.mix = u01 (rng) < 0.1f ? 0.0f : u01 (rng);
            if (u01 (rng) < 0.2f) { p.drive = 1; p.bias = u01 (rng) < 0.5f ? -1.0f : 1.0f; p.tone = u01 (rng) < 0.5f ? -1.0f : 1.0f; }
            s.setParams (p);
            s.process (&L[i], &R[i], len);
            for (int k = 0; k < len; ++k)
            {
                if (! std::isfinite (L[i + (size_t) k]) || ! std::isfinite (R[i + (size_t) k])) finiteOk = false;
                pk = std::max ({ pk, (double) std::abs (L[i + (size_t) k]), (double) std::abs (R[i + (size_t) k]) });
            }
            i += (size_t) len;
        }
        char what[96];
        std::snprintf (what, sizeof (what), "random automation @ %.1f kHz: finite, peak bounded (< +12 dBFS)", sr / 1000);
        check (finiteOk && pk < 4.0, what, "peak %.2f (input peak 2.0)", pk);
    }

    // NaN in the input must not poison the state forever
    {
        Saturator s;
        s.setParams (makeParams (0.5f, 1.0f));
        s.prepare (48000, 64);
        Vec L = sine (48000, 440, 1.0, 0.3f), R = L;
        L[1000] = std::numeric_limits<float>::quiet_NaN();
        runBlocks (s, L, R, 64);
        bool ok = true;
        for (size_t i = 24000; i < L.size(); ++i) if (! std::isfinite (L[i])) ok = false;
        check (ok && rms (L, 24000, 48000) > 0.1, "recovers from a NaN input sample", "rms after %.3f", rms (L, 24000, 48000));
    }

    // No denormal stall: silence after a loud signal (and denormal-range input) must cost the same CPU as
    // signal. That is the classic trap: recursive states decay into denormals and each op gets ~100x
    // slower. Checked for every curve, with and without bias.
    {
        double worstRatio = 0;
        for (float c : { 0.0f, 1.0f, 2.0f })
            for (float bias : { 0.0f, 0.4f })
            {
                Saturator s;
                s.setParams (makeParams (0.5f, c, bias, 0.3f, 0.7f));
                s.prepare (48000, 256);
                Vec warm = noise (48000, 1.0, 0.5f), warmR = warm;
                runBlocks (s, warm, warmR, 256);
                double tSil = 1e9, tSig = 1e9;
                for (int run = 0; run < 2; ++run)
                {
                    Vec Ls (48000 * 3, 0.0f), Rs = Ls;
                    for (size_t i = 0; i < Ls.size(); i += 7) Ls[i] = Rs[i] = 1.0e-41f;   // denormal input
                    Vec Ln = noise (48000, 3.0, 0.3f, (unsigned) run + 2), Rn = Ln;
                    std::clock_t c0 = std::clock();
                    runBlocks (s, Ls, Rs, 256);
                    tSil = std::min (tSil, (double) (std::clock() - c0));
                    c0 = std::clock();
                    runBlocks (s, Ln, Rn, 256);
                    tSig = std::min (tSig, (double) (std::clock() - c0));
                    runBlocks (s, warm, warmR, 256);   // loud again before the next silence
                }
                worstRatio = std::max (worstRatio, tSil / std::max (tSig, 1.0));
            }
        check (worstRatio < 1.5, "no denormal stall in silence after signal (all curves, bias)", "silence / signal CPU = %.2f", worstRatio);
    }
}

static void testSmoothing()
{
    std::printf ("\n[parameter smoothing: no clicks on jumps]\n");
    const double sr = 48000;
    const Vec x = sine (sr, 220.0, 3.0, 0.25f);
    struct Jump { const char* name; Saturator::Params a, b; } jumps[] = {
        { "drive 0.2 -> 0.9", makeParams (0.2f, 1.0f), makeParams (0.9f, 1.0f) },
        { "drive 0.9 -> 0.2", makeParams (0.9f, 1.0f), makeParams (0.2f, 1.0f) },
        { "drive 0 -> 0.7 (engage)", makeParams (0.0f, 2.0f), makeParams (0.7f, 2.0f) },
        { "drive 0.7 -> 0 (disengage)", makeParams (0.7f, 2.0f), makeParams (0.0f, 2.0f) },
        { "character 0 -> 2", makeParams (0.6f, 0.0f), makeParams (0.6f, 2.0f) },
        { "character 2 -> 0.5", makeParams (0.6f, 2.0f), makeParams (0.6f, 0.5f) },
        { "bias -1 -> 1", makeParams (0.6f, 1.0f, -1.0f), makeParams (0.6f, 1.0f, 1.0f) },
        { "tone -1 -> 1", makeParams (0.6f, 1.0f, 0, -1.0f), makeParams (0.6f, 1.0f, 0, 1.0f) },
        { "mix 1 -> 0.3", makeParams (0.8f, 2.0f, 0, 0, 1.0f), makeParams (0.8f, 2.0f, 0, 0, 0.3f) },
        { "mix 0 -> 1 (engage)", makeParams (0.8f, 2.0f, 0, 0, 0.0f), makeParams (0.8f, 2.0f, 0, 0, 1.0f) },
        { "everything at once", makeParams (0.1f, 0.0f, -1.0f, -1.0f, 0.4f), makeParams (1.0f, 2.0f, 1.0f, 1.0f, 1.0f) },
    };
    for (const auto& j : jumps)
    {
        Saturator s;
        s.setParams (j.a);
        s.prepare (sr, 64);
        Vec L = x, R = x;
        const size_t at = (size_t) (1.5 * sr);
        for (size_t i = 0; i < L.size(); i += 64)
        {
            if (i == at) s.setParams (j.b);
            s.process (&L[i], &R[i], 64);
        }
        const double steadyA = maxJump (L, (size_t) (1.0 * sr), at);
        const double trans = maxJump (L, at, at + (size_t) (0.5 * sr));
        const double steadyB = maxJump (L, (size_t) (2.5 * sr), L.size());
        const double ref = std::max (steadyA, steadyB);
        char what[80];
        std::snprintf (what, sizeof (what), "no click: %s", j.name);
        check (trans <= 1.25 * ref + 1e-3, what, "max step %.4f vs steady %.4f/%.4f", trans, steadyA, steadyB);
    }

    // continuous fast automation (all parameters on LFOs) on a low sine: the step size stays near the
    // envelope of what the extreme static settings produce
    {
        Saturator s;
        s.setParams (makeParams (0.5f, 1.0f));
        s.prepare (sr, 32);
        Vec L = x, R = x;
        for (size_t i = 0; i < L.size(); i += 32)
        {
            const double t = (double) i / sr;
            s.setParams (makeParams ((float) (0.5 + 0.5 * std::sin (2 * kPi * 3.1 * t)), (float) (1.0 + std::sin (2 * kPi * 1.7 * t)),
                                     (float) std::sin (2 * kPi * 2.3 * t), (float) std::sin (2 * kPi * 4.1 * t),
                                     (float) (0.5 + 0.5 * std::sin (2 * kPi * 0.9 * t))));
            s.process (&L[i], &R[i], 32);
        }
        double ref = 0;
        for (float d : { 1.0f }) for (float c : { 0.0f, 1.0f, 2.0f }) for (float b : { -1.0f, 1.0f }) for (float t : { -1.0f, 1.0f })
        {
            const Vec y = render (sr, x, makeParams (d, c, b, t), 64);
            ref = std::max (ref, maxJump (y, (size_t) sr, y.size()));
        }
        const double got = maxJump (L, (size_t) (0.5 * sr), L.size());
        check (got <= 1.25 * ref, "fast LFO automation of all params: no steps beyond static extremes", "max step %.4f vs static max %.4f", got, ref);
    }
}

static void testReset()
{
    std::printf ("\n[reset]\n");
    const double sr = 48000;
    Saturator s;
    s.setParams (makeParams (1.0f, 2.0f, 1.0f, 1.0f, 0.7f));
    s.prepare (sr, 256);
    Vec L = noise (sr, 1.0, 0.8f), R = L;
    runBlocks (s, L, R, 256);
    s.reset();
    Vec Z (4800, 0.0f), ZR = Z;
    runBlocks (s, Z, ZR, 256);
    check (peak (Z) < 1e-6 && peak (ZR) < 1e-6, "reset() clears state: silence in -> silence out", "peak %.2g", std::max (peak (Z), peak (ZR)));

    // determinism: same input after reset -> identical output
    const Vec in = noise (sr, 0.5, 0.4f, 9);
    Vec A = in, AR = in, B = in, BR = in;
    s.reset();
    runBlocks (s, A, AR, 256);
    s.reset();
    runBlocks (s, B, BR, 256);
    double diff = 0;
    for (size_t i = 0; i < A.size(); ++i) diff = std::max (diff, (double) std::abs (A[i] - B[i]));
    check (diff == 0.0, "reset() -> deterministic output", "max diff %.3g", diff);

    // block-size independence (control rate is internal, chunked at 32): 1-sample vs 512-sample blocks
    {
        Saturator s1, s2;
        s1.setParams (makeParams (0.7f, 1.3f, 0.2f, -0.4f, 0.8f));
        s2.setParams (makeParams (0.7f, 1.3f, 0.2f, -0.4f, 0.8f));
        s1.prepare (sr, 1); s2.prepare (sr, 512);
        Vec X1 = in, X1R = in, X2 = in, X2R = in;
        runBlocks (s1, X1, X1R, 1);
        runBlocks (s2, X2, X2R, 512);
        double dd = 0;
        for (size_t i = 0; i < X1.size(); ++i) dd = std::max (dd, (double) std::abs (X1[i] - X2[i]));
        check (db (dd) < -60.0, "block-size independence (1 vs 512 samples)", "max diff %.1f dB", db (dd));
    }

    // mono (right == nullptr) == left channel of a stereo call with identical channels
    {
        Saturator sm, ss;
        sm.setParams (makeParams (0.6f, 0.8f, 0.1f)); ss.setParams (makeParams (0.6f, 0.8f, 0.1f));
        sm.prepare (sr, 256); ss.prepare (sr, 256);
        Vec M = in, SL = in, SR = in;
        for (size_t i = 0; i < M.size(); i += 256)
        {
            const int n = (int) std::min<size_t> (256, M.size() - i);
            sm.process (&M[i], nullptr, n);
            ss.process (&SL[i], &SR[i], n);
        }
        double dd = 0;
        for (size_t i = 0; i < M.size(); ++i) dd = std::max (dd, (double) std::abs (M[i] - SL[i]));
        check (dd == 0.0, "mono call (right == nullptr) matches stereo left", "max diff %.3g", dd);
    }
}

static void testCpu()
{
    std::printf ("\n[CPU, stereo 48 kHz, 256-sample blocks; best of 3 runs, CPU time (wall time in brackets)]\n");
    const double sr = 48000, seconds = 5.0;
    const Vec src = noise (sr, seconds, 0.25f, 5);
    struct Cfg { const char* name; Saturator::Params p; } cfgs[] = {
        { "tape (drive 0.5)", makeParams (0.5f, 0.0f) },
        { "tube/fuzz blend, mix 0.8 (typical)", makeParams (0.6f, 1.4f, 0.2f, 0.3f, 0.8f) },
        { "tape/tube blend (2 curves)", makeParams (0.8f, 0.5f, -0.3f, -0.5f) },
        { "fuzz (drive 1)", makeParams (1.0f, 2.0f, 0.5f, 0.5f) },
    };
    double worst = 0;
    for (const auto& c : cfgs)
    {
        Saturator s;
        s.setParams (c.p);
        s.prepare (sr, 256);
        double bestCpu = 1e9, bestWall = 1e9;
        for (int run = 0; run < 3; ++run)
        {
            Vec L = src, R = src;
            const std::clock_t c0 = std::clock();
            const double wall = timeIt ([&] { runBlocks (s, L, R, 256); });
            const double cpu = (double) (std::clock() - c0) / CLOCKS_PER_SEC;
            bestCpu = std::min (bestCpu, cpu);
            bestWall = std::min (bestWall, wall);
        }
        const double pct = 100.0 * bestCpu / seconds;
        std::printf ("    %-40s %.3f %% of one core  (%.3f %%)\n", c.name, pct, 100.0 * bestWall / seconds);
        worst = std::max (worst, pct);
    }
    check (worst < 1.0 * testkit::cpuGateScale(), "CPU < 1 % of one core (stereo 48 kHz, worst config)", "%.3f %%", worst);
}

int main()
{
    std::printf ("CHARM Saturator tests\n");
    testFilterDesign();
    testTransparency();
    testThdMonotonic();
    testLevelTracking();
    testAliasing();
    testCharacter();
    testDc();
    testStability();
    testSmoothing();
    testReset();
    testCpu();
    return summary();
}
