// CHARM Space (FDN reverb + shimmer) - measurement-based unit tests.
//   g++ -std=c++17 -O2 -Wall -Wextra -Wshadow -I Source/dsp -I Tests/unit Tests/unit/space_test.cpp -o space_test

#include "Space.h"
#include "RealFFT.h"
#include "TestKit.h"

#include <algorithm>
#include <cfenv>
#include <cstdio>
#include <ctime>
#include <random>

using namespace testkit;
using charm::Space;

namespace
{
struct Stereo { Vec l, r; };

Space::Params defaults() { return Space::Params(); }

/** Prepared Space with `p` applied immediately (reset() snaps the smoothing). */
void setup (Space& s, double rate, const Space::Params& p)
{
    s.prepare (rate, 512);
    s.setParams (p);
    s.reset();
}

Stereo run (Space& s, const Vec& inL, const Vec& inR, int block = 256)
{
    Stereo o { Vec (inL.size(), 0.0f), Vec (inL.size(), 0.0f) };
    for (size_t i = 0; i < inL.size(); i += (size_t) block)
    {
        const int n = (int) std::min<size_t> ((size_t) block, inL.size() - i);
        s.process (inL.data() + i, inR.data() + i, o.l.data() + i, o.r.data() + i, n);
    }
    return o;
}

Stereo impulseResponse (double rate, const Space::Params& p, double seconds)
{
    Space s;
    setup (s, rate, p);
    const Vec imp = impulse (rate, seconds);
    return run (s, imp, imp);
}

Vec filtered (const Vec& x, charm::Biquad::Type t, float hz, float q, double rate, int stages = 1)
{
    Vec y = x;
    for (int k = 0; k < stages; ++k)
    {
        charm::Biquad f;
        f.set (t, hz, q, 0.0f, (float) rate);
        for (auto& v : y) v = f.process (v);
    }
    return y;
}

/** RT60 in a one-octave band (2 cascaded 2nd-order band-passes, Q = 1.41). */
double bandRt60 (const Vec& ir, double rate, float hz)
{
    return rt60 (filtered (ir, charm::Biquad::Type::bandpass, hz, 1.41f, rate, 2), rate);
}

double kurtosis (const Vec& v, size_t a, size_t b)
{
    double m2 = 0, m4 = 0;
    for (size_t i = a; i < b; ++i) { const double x = v[i]; m2 += x * x; m4 += x * x * x * x; }
    m2 /= (double) (b - a);
    m4 /= (double) (b - a);
    return m4 / (m2 * m2 + 1e-300);
}

double correlation (const Vec& x, const Vec& y, size_t a, size_t b)
{
    double xy = 0, xx = 0, yy = 0;
    for (size_t i = a; i < std::min (b, x.size()); ++i) { xy += (double) x[i] * y[i]; xx += (double) x[i] * x[i]; yy += (double) y[i] * y[i]; }
    return xy / std::sqrt (xx * yy + 1e-300);
}

/** Max |normalised autocorrelation| of the envelope-flattened tail over lags [lagMin, lagMax]. */
double tailAcfMax (const Vec& ir, double rate, double t0, double t1, double lagMin, double lagMax, int* atLag = nullptr)
{
    const size_t a = (size_t) (t0 * rate), b = (size_t) (t1 * rate);
    const double T = rt60 (ir, rate);
    Vec x (b - a);
    for (size_t i = a; i < b; ++i) x[i - a] = (float) (ir[i] * std::pow (10.0, 3.0 * (double) i / rate / T));
    double e0 = 0;
    for (auto v : x) e0 += (double) v * v;
    double worst = 0;
    for (int lag = (int) (lagMin * rate); lag < (int) (lagMax * rate); ++lag)
    {
        double c = 0;
        for (size_t i = 0; i + (size_t) lag < x.size(); ++i) c += (double) x[i] * x[i + (size_t) lag];
        c /= e0;
        if (std::abs (c) > worst) { worst = std::abs (c); if (atLag) *atLag = lag; }
    }
    return worst;
}

/** 4th-order high-pass peak detector for clicks. */
double hfPeak (const Vec& x, double rate, float hz, size_t a, size_t b)
{
    const Vec h = filtered (x, charm::Biquad::Type::highpass, hz, 0.7071f, rate, 2);
    double p = 0;
    for (size_t i = a; i < std::min (b, h.size()); ++i) p = std::max (p, (double) std::abs (h[i]));
    return p;
}

double peakStereo (const Stereo& s) { return std::max (peak (s.l), peak (s.r)); }
bool finiteStereo (const Stereo& s) { return finite (s.l) && finite (s.r); }

/** Magnitude spectrum (Hann) of x[a, a + 2^order). */
std::vector<double> spectrum (const Vec& x, size_t a, int order)
{
    const int n = 1 << order;
    RealFFT fft (order);
    std::vector<float> d ((size_t) n + 2, 0.0f);
    for (int i = 0; i < n; ++i)
        d[(size_t) i] = x[a + (size_t) i] * (float) (0.5 - 0.5 * std::cos (2.0 * kPi * i / n));
    fft.forward (d.data());
    std::vector<double> m ((size_t) n / 2);
    for (int k = 0; k < n / 2; ++k) m[(size_t) k] = std::hypot ((double) d[(size_t) (2 * k)], (double) d[(size_t) (2 * k + 1)]);
    return m;
}

/** Fraction of the pitch-shifter input/output: measure a sine through the GrainShifter alone. */
struct ShiftResult { double freq, ampTarget, ampOriginal, gainDb; };
ShiftResult shiftSine (double rate, double hz, float semitones)
{
    Space::GrainShifter g;
    g.prepare (rate);
    const float ratio = Space::semitonesToRatio (semitones);
    const Vec in = sine (rate, hz, 1.0, 0.5f);
    Vec out (in.size());
    for (size_t i = 0; i < in.size(); ++i) out[i] = g.process (in[i], ratio);
    const size_t a = (size_t) (0.3 * rate), b = (size_t) (0.8 * rate);
    const double expect = hz * ratio;
    ShiftResult r;
    r.freq = dominantFrequency (out, rate, a, b, expect * 0.96, expect * 1.04);
    r.ampTarget = toneAmplitude (out, rate, expect, a, b);
    r.ampOriginal = toneAmplitude (out, rate, hz, a, b);
    r.gainDb = db (rms (out, a, b) / rms (in, a, b));
    return r;
}

/** % of one core for stereo processing (block 256). Process CPU time (std::clock), best of 5 runs, so a busy
    machine does not inflate the number; wall-clock time is returned too for reference. */
double cpuPercent (double rate, const Space::Params& p, double seconds = 4.0, double* wallPercent = nullptr)
{
    const Vec inL = noise (rate, seconds, 0.3f, 11), inR = noise (rate, seconds, 0.3f, 12);
    Vec oL (inL.size()), oR (inL.size());
    double best = 1e9, bestWall = 1e9;
    for (int rep = 0; rep < 5; ++rep)
    {
        Space s;
        setup (s, rate, p);
        const std::clock_t c0 = std::clock();
        const double wall = timeIt ([&]
        {
            for (size_t i = 0; i < inL.size(); i += 256)
            {
                const int n = (int) std::min<size_t> (256, inL.size() - i);
                s.process (inL.data() + i, inR.data() + i, oL.data() + i, oR.data() + i, n);
            }
        });
        best = std::min (best, (double) (std::clock() - c0) / CLOCKS_PER_SEC);
        bestWall = std::min (bestWall, wall);
    }
    if (wallPercent) *wallPercent = 100.0 * bestWall / seconds;
    return 100.0 * best / seconds;
}

Space::Params randomParams (std::mt19937& rng)
{
    testkit::UniformReal<float> u (0.0f, 1.0f);
    Space::Params p;
    p.size = u (rng);
    p.decay = 0.2f * std::pow (100.0f, u (rng));           // 0.2 .. 20 s
    p.damping = u (rng);
    p.preDelay = 0.25f * u (rng);
    p.diffusion = u (rng);
    p.modulation = u (rng);
    p.shimmer = u (rng) < 0.3f ? 1.0f : u (rng);
    p.shimmerInterval = -24.0f + 48.0f * u (rng);
    p.lowCut = 20.0f * std::pow (100.0f, u (rng));         // 20 .. 2000 Hz
    p.width = u (rng);
    return p;
}
} // namespace

int main()
{
    const double sr = 48000.0;

    //================================================================================================
    std::printf ("Space: RT60 (size 0.5, damping 0, modulation 0.3)\n");
    for (float decay : { 0.5f, 2.0f, 6.0f })
    {
        Space::Params p = defaults();
        p.size = 0.5f; p.decay = decay; p.damping = 0.0f; p.modulation = 0.3f; p.preDelay = 0.0f;
        const Stereo ir = impulseResponse (sr, p, 1.6 * decay + 1.0);
        const double tl = rt60 (ir.l, sr), tr = rt60 (ir.r, sr);
        const double tm = bandRt60 (ir.l, sr, 1000.0f);
        char what[96];
        std::snprintf (what, sizeof (what), "broadband RT60 within 15%% of decay %.1f s (L, R)", decay);
        check (std::abs (tl / decay - 1) < 0.15 && std::abs (tr / decay - 1) < 0.15, what, "L %.3f  R %.3f s", tl, tr);
        std::snprintf (what, sizeof (what), "1 kHz octave RT60 within 15%% of decay %.1f s", decay);
        check (std::abs (tm / decay - 1) < 0.15, what, "%.3f s", tm);
    }
    {
        bool ok = true;
        char detail[256] = {};
        int pos = 0;
        for (double rate : { 44100.0, 96000.0, 192000.0 })
        {
            Space::Params p = defaults();
            p.decay = 2.0f; p.damping = 0.0f; p.preDelay = 0.0f;
            const double t = rt60 (impulseResponse (rate, p, 4.0).l, rate);
            ok = ok && std::abs (t / 2.0 - 1) < 0.15;
            pos += std::snprintf (detail + pos, sizeof (detail) - (size_t) pos, "%.0fk %.3f  ", rate / 1000, t);
        }
        check (ok, "RT60 2 s holds at 44.1 / 96 / 192 kHz", "%s", detail);
    }
    {
        bool ok = true;
        char detail[256] = {};
        int pos = 0;
        for (float size : { 0.0f, 1.0f })
        {
            Space::Params p = defaults();
            p.size = size; p.decay = 2.0f; p.damping = 0.0f; p.preDelay = 0.0f;
            const double t = rt60 (impulseResponse (sr, p, 4.0).l, sr);
            ok = ok && std::abs (t / 2.0 - 1) < 0.15;
            pos += std::snprintf (detail + pos, sizeof (detail) - (size_t) pos, "size %.0f: %.3f s  ", size, t);
        }
        check (ok, "RT60 2 s holds at size 0 and 1", "%s", detail);
    }

    //================================================================================================
    std::printf ("\nSpace: damping (frequency-dependent decay)\n");
    {
        double hf[3] = {}, lo[3] = {};
        const float damp[3] = { 0.0f, 0.5f, 1.0f };
        for (int k = 0; k < 3; ++k)
        {
            Space::Params p = defaults();
            p.decay = 2.5f; p.damping = damp[k]; p.preDelay = 0.0f; p.lowCut = 20.0f;
            const Stereo ir = impulseResponse (sr, p, 5.0);
            hf[k] = bandRt60 (ir.l, sr, 6000.0f);
            lo[k] = bandRt60 (ir.l, sr, 400.0f);
        }
        check (std::abs (lo[2] / 2.5 - 1) < 0.15 && std::abs (lo[1] / 2.5 - 1) < 0.15,
               "low/mid (400 Hz) RT60 stays at decay with damping 0.5 / 1", "%.3f / %.3f s", lo[1], lo[2]);
        check (hf[0] > hf[1] && hf[1] > hf[2], "6 kHz RT60 falls monotonically with damping", "%.3f > %.3f > %.3f s", hf[0], hf[1], hf[2]);
        // design: RT(6 kHz) = decay / (1 + 6 d^1.5) -> 0.80 s at 0.5, 0.36 s at 1 (+ a little interpolation loss)
        check (hf[1] > 0.55 && hf[1] < 1.0 && hf[2] > 0.25 && hf[2] < 0.45,
               "6 kHz RT60 matches the damping design (0.80 / 0.36 s)", "%.3f / %.3f s", hf[1], hf[2]);
    }

    //================================================================================================
    std::printf ("\nSpace: density, flutter, stereo\n");
    {
        Space::Params p = defaults();
        p.preDelay = 0.0f; p.damping = 0.0f;
        const Stereo ir = impulseResponse (sr, p, 3.0);

        double kmax = 0, ksum = 0;
        int nwin = 0;
        for (size_t a = (size_t) (0.05 * sr); a + 480 <= (size_t) (0.6 * sr); a += 480)
        {
            const double k = std::max (kurtosis (ir.l, a, a + 480), kurtosis (ir.r, a, a + 480));
            kmax = std::max (kmax, k);
            ksum += k;
            ++nwin;
        }
        check (kmax < 5.0 && ksum / nwin < 3.6, "echo density: 10 ms kurtosis after 50 ms (Gaussian = 3)",
               "mean %.2f  max %.2f", ksum / nwin, kmax);

        size_t first = 0;
        for (size_t i = 0; i < ir.l.size(); ++i) if (std::abs (ir.l[i]) > 1e-5f || std::abs (ir.r[i]) > 1e-5f) { first = i; break; }
        check (first > 0 && first < (size_t) (0.012 * sr), "onset within 12 ms (no dead gap before the tail)", "%.2f ms", 1000.0 * (double) first / sr);

        int lag = 0;
        const double acf = std::max (tailAcfMax (ir.l, sr, 0.3, 1.5, 0.002, 0.12, &lag), tailAcfMax (ir.r, sr, 0.3, 1.5, 0.002, 0.12));
        check (acf < 0.15, "no flutter: tail autocorrelation over 2..120 ms lags < 0.15", "max %.3f (lag %.2f ms)", acf, 1000.0 * lag / sr);

        const double c = correlation (ir.l, ir.r, (size_t) (0.05 * sr), (size_t) (2.0 * sr));
        check (std::abs (c) < 0.3, "stereo: L/R correlation of the tail < 0.3 at width 1 (mono impulse)", "%.3f", c);

        const Vec n = noise (sr, 4.0, 0.3f, 5);
        Space s;
        setup (s, sr, defaults());
        const Stereo o = run (s, n, n);
        const double cn = correlation (o.l, o.r, (size_t) sr, o.l.size());
        check (std::abs (cn) < 0.3, "stereo: L/R correlation < 0.3 for mono noise at width 1", "%.3f", cn);

        Space::Params p0 = defaults();
        p0.width = 0.0f;
        Space s0;
        setup (s0, sr, p0);
        const Stereo o0 = run (s0, n, n);
        const double c0 = correlation (o0.l, o0.r, (size_t) sr, o0.l.size());
        const double lv = db (rms (o0.l, (size_t) sr) / rms (o.l, (size_t) sr));
        check (c0 > 0.999, "width 0 is mono", "corr %.4f", c0);
        check (std::abs (lv) < 1.5, "width keeps the level (power-compensated M/S)", "width 0 vs 1: %+.2f dB", lv);
    }
    {
        // modulation keeps modes moving: magnitude spectra of two successive tail windows correlate less.
        auto persistence = [&] (float modulation)
        {
            Space::Params p = defaults();
            p.preDelay = 0.0f; p.damping = 0.3f; p.decay = 4.0f; p.modulation = modulation;
            const Stereo ir = impulseResponse (sr, p, 2.5);
            const auto a = spectrum (ir.l, (size_t) (0.5 * sr), 15), b = spectrum (ir.l, (size_t) (1.4 * sr), 15);
            // compare within 2..8 kHz (modal region where ringing is heard as "metallic")
            const size_t k0 = (size_t) (2000.0 / sr * 32768), k1 = (size_t) (8000.0 / sr * 32768);
            Vec x, y;
            for (size_t k = k0; k < k1; ++k) { x.push_back ((float) std::log (a[k] + 1e-12)); y.push_back ((float) std::log (b[k] + 1e-12)); }
            double mx = 0, my = 0;
            for (size_t k = 0; k < x.size(); ++k) { mx += x[k]; my += y[k]; }
            mx /= (double) x.size(); my /= (double) y.size();
            for (size_t k = 0; k < x.size(); ++k) { x[k] -= (float) mx; y[k] -= (float) my; }
            return correlation (x, y, 0, x.size());
        };
        const double p0 = persistence (0.0f), p1 = persistence (1.0f);
        check (p1 < p0 - 0.1, "modulation breaks up static modes (spectral persistence 0.5 s vs 1.4 s)",
               "mod 0: %.3f  mod 1: %.3f", p0, p1);
    }

    //================================================================================================
    std::printf ("\nSpace: shimmer pitch shifter\n");
    {
        struct Case { float semis; const char* name; };
        for (const Case c : { Case { 12.0f, "+12 st: 440 Hz -> 880 Hz (+-0.5 %)" }, Case { 7.0f, "+7 st: 440 Hz -> 659.3 Hz (+-0.5 %)" },
                              Case { -12.0f, "-12 st: 440 Hz -> 220 Hz (+-0.5 %)" }, Case { 19.0f, "+19 st: 440 Hz -> 1318.5 Hz (+-0.5 %)" },
                              Case { 4.5f, "+4.5 st (fractional): 440 Hz -> 570.6 Hz (+-0.5 %)" } })
        {
            const ShiftResult r = shiftSine (sr, 440.0, c.semis);
            const double expect = 440.0 * Space::semitonesToRatio (c.semis);
            check (std::abs (r.freq / expect - 1) < 0.005, c.name, "%.2f Hz (%+.3f %%)", r.freq, 100.0 * (r.freq / expect - 1));
        }
        const ShiftResult o = shiftSine (sr, 440.0, 12.0f);
        check (db (o.ampOriginal / o.ampTarget) < -40.0, "shifted output has no residue of the original pitch", "%.1f dB", db (o.ampOriginal / o.ampTarget));
        check (std::abs (o.gainDb) < 3.0, "grain crossfade keeps the level (sine, +12 st)", "%+.2f dB", o.gainDb);
        {
            // splice alignment: a harmonic complex (110 Hz series) is shifted without grain-rate sidebands
            Space::GrainShifter g;
            g.prepare (sr);
            const double f0[4] = { 110.0, 220.0, 330.0, 440.0 };
            Vec in ((size_t) (1.5 * sr)), out (in.size());
            for (size_t i = 0; i < in.size(); ++i)
            {
                double v = 0;
                for (double f : f0) v += 0.2 * std::sin (2.0 * kPi * f * (double) i / sr);
                in[i] = (float) v;
                out[i] = g.process (in[i], 2.0f);
            }
            const size_t a = (size_t) (0.5 * sr), b = (size_t) (1.5 * sr);
            double tones = 0;
            for (double f : f0) { const double am = toneAmplitude (out, sr, 2.0 * f, a, b); tones += 0.5 * am * am; }
            const double frac = tones / (rms (out, a, b) * rms (out, a, b));
            check (frac > 0.98, "harmonic complex +12 st: energy in the shifted partials (no grain sidebands)", "%.1f %%", 100.0 * frac);
        }
        const ShiftResult o96 = shiftSine (96000.0, 440.0, 12.0f);
        check (std::abs (o96.freq / 880.0 - 1) < 0.005, "+12 st exact at 96 kHz", "%.2f Hz", o96.freq);
        {
            // unity ratio is transparent (constant-sum windows)
            Space::GrainShifter g;
            g.prepare (sr);
            const Vec in = noise (sr, 0.5, 0.3f, 3);
            const size_t lat = (size_t) g.unityLatency();
            double err = 0;
            for (size_t i = 0; i < in.size(); ++i)
            {
                const float y = g.process (in[i], 1.0f);
                if (i > lat) err = std::max (err, (double) std::abs (y - in[i - lat]));
            }
            check (err < 1e-5, "ratio 1 passes the signal unchanged (windows sum to 1)", "max err %.2e", err);
        }
    }
    {
        // shimmer inside the reverb: a 440 Hz tone grows an 880 Hz partial only when shimmer is on
        auto partials = [&] (float shimmer, float semis, double hz)
        {
            Space::Params p = defaults();
            p.shimmer = shimmer; p.shimmerInterval = semis; p.damping = 0.2f;
            Space s;
            setup (s, sr, p);
            const Vec in = sine (sr, 440.0, 3.0, 0.3f);
            const Stereo o = run (s, in, in);
            const size_t a = (size_t) (2.0 * sr), b = (size_t) (3.0 * sr);
            return db (toneAmplitude (o.l, sr, hz, a, b) / toneAmplitude (o.l, sr, 440.0, a, b));
        };
        const double off = partials (0.0f, 12.0f, 880.0), on = partials (1.0f, 12.0f, 880.0), fifth = partials (1.0f, 7.0f, 659.255);
        check (off < -60.0 && on > -12.0, "Space shimmer +12: 880 Hz partial appears (re 440 Hz)", "off %.1f dB  on %.1f dB", off, on);
        check (fifth > -12.0, "Space shimmer +7: 659 Hz partial appears (re 440 Hz)", "%.1f dB", fifth);
    }

    //================================================================================================
    std::printf ("\nSpace: stability and boundedness\n");
    {
        Space::Params p = defaults();
        p.shimmer = 1.0f; p.decay = 20.0f; p.damping = 0.0f;
        Space s;
        setup (s, sr, p);
        const Vec nl = noise (sr, 30.0, 0.3f, 21), nr = noise (sr, 30.0, 0.3f, 22);
        const Stereo o = run (s, nl, nr);
        const double r1 = rms (o.l, (size_t) (10 * sr), (size_t) (20 * sr)), r2 = rms (o.l, (size_t) (20 * sr), (size_t) (30 * sr));
        check (finiteStereo (o) && peakStereo (o) < 4.0, "shimmer 1 + decay 20 s + 30 s noise: finite and bounded", "peak %.2f", peakStereo (o));
        check (std::abs (db (r2 / r1)) < 3.0, "... and not growing (last 10 s vs previous 10 s)", "%+.2f dB (rms %.3f)", db (r2 / r1), r2);
        const Vec z (size_t (20 * sr), 0.0f);
        const Stereo t = run (s, z, z);
        check (finiteStereo (t) && peakStereo (t) < 4.0, "... and the self-sustaining tail after the input stops stays bounded", "peak %.2f", peakStereo (t));
    }
    {
        // worst cases: decay 20 s, damping 0, modulation 0, hot mono noise. Unison (0 st) is direct
        // feedback around the tank; the loop guard must keep it bounded and stationary.
        auto render = [&] (float shimmer, float semis)
        {
            Space::Params p = defaults();
            p.shimmer = shimmer; p.decay = 20.0f; p.damping = 0.0f; p.diffusion = 1.0f; p.modulation = 0.0f; p.shimmerInterval = semis;
            Space s;
            setup (s, sr, p);
            const Vec n = noise (sr, 12.0, 0.25f, 31);
            return run (s, n, n);
        };
        const Stereo dry = render (0.0f, 0.0f);
        const double refPeak = peakStereo (dry);
        bool ok = finiteStereo (dry);
        double worstPeak = 0, worstGrowth = 0;
        for (float semis : { 0.0f, 0.3f, -12.0f, 24.0f, -24.0f, 7.0f, 12.0f })
        {
            const Stereo o = render (1.0f, semis);
            const double growth = std::abs (db (rms (o.l, (size_t) (9 * sr)) / rms (o.l, (size_t) (5 * sr), (size_t) (8 * sr))));
            ok = ok && finiteStereo (o) && peakStereo (o) < 2.5 * refPeak && growth < 2.0;
            worstPeak = std::max (worstPeak, peakStereo (o));
            worstGrowth = std::max (worstGrowth, growth);
        }
        check (ok, "worst-case intervals (0, 0.3, +-12, +-24, 7) at shimmer 1: bounded, stationary",
               "peak %.2f (no shimmer %.2f), drift %.2f dB", worstPeak, refPeak, worstGrowth);
    }
    {
        bool ok = true;
        char detail[256] = {};
        int pos = 0;
        std::mt19937 rng (1234);
        for (double rate : { 44100.0, 48000.0, 96000.0, 192000.0 })
        {
            Space s;
            setup (s, rate, defaults());
            const Vec nl = noise (rate, 6.0, 0.3f, 41), nr = noise (rate, 6.0, 0.3f, 42);
            Stereo o { Vec (nl.size()), Vec (nl.size()) };
            testkit::UniformInt<int> bs (1, 700);
            for (size_t i = 0; i < nl.size();)
            {
                const int n = (int) std::min<size_t> ((size_t) bs (rng), nl.size() - i);
                s.setParams (randomParams (rng));
                s.process (nl.data() + i, nr.data() + i, o.l.data() + i, o.r.data() + i, n);
                i += (size_t) n;
            }
            const double pk = peakStereo (o);
            ok = ok && finiteStereo (o) && pk < 6.0;
            pos += std::snprintf (detail + pos, sizeof (detail) - (size_t) pos, "%.0fk %.2f  ", rate / 1000, pk);
        }
        check (ok, "random parameter automation at 44.1/48/96/192 kHz: finite, bounded", "peaks %s", detail);
    }
    {
        Space s;
        Space::Params p = defaults();
        p.size = std::nanf (""); p.decay = INFINITY; p.lowCut = -5.0f; p.shimmerInterval = 99.0f; p.preDelay = 7.0f;
        setup (s, sr, p);
        const Space::Params& g = s.getParams();
        check (g.size == 0.5f && g.decay == 2.5f && g.lowCut == 20.0f && g.shimmerInterval == 24.0f && g.preDelay == 0.25f,
               "NaN/inf parameters fall back to defaults, the rest is clamped", "");
        Vec x = noise (sr, 1.0, 0.3f, 51);
        for (size_t i = 1000; i < 1100; ++i) x[i] = (i & 1) ? NAN : INFINITY;
        const Stereo o = run (s, x, x);
        check (finiteStereo (o) && rms (o.l, (size_t) (0.5 * sr)) > 1e-3, "NaN / inf input samples are absorbed (output finite, keeps working)", "");
    }
    {
        // denormals / tail flush: after a short decay the output becomes exactly zero
        Space::Params p = defaults();
        p.decay = 0.2f; p.shimmer = 0.5f;
        Space s;
        setup (s, sr, p);
        const Vec n = noise (sr, 0.5, 0.3f, 61);
        run (s, n, n);
        const Vec z (size_t (6.0 * sr), 0.0f);
        const Stereo o = run (s, z, z);
        bool zero = true;
        for (size_t i = (size_t) (5.0 * sr); i < o.l.size(); ++i) zero = zero && o.l[i] == 0.0f && o.r[i] == 0.0f;
        check (zero, "tail decays to exact zero (denormal-safe state flushing)", "");
    }
    {
        // No denormals while a tail fades. Counted, not timed: a result below FLT_MIN raises the FP underflow
        // flag, so the blocks of a fading tail in which any operation underflowed are counted directly. (A
        // CPU-time ratio was decided by machine load: the denormal penalty spread over a whole tail is only
        // ~1.1-2x.) Unflushed, the shimmer path underflows in 13-41 % of the tail's blocks at every rate.
        double worst = 0;
        char detail[160] = "";
        for (double rate : { 8000.0, 44100.0, 192000.0 })
            for (float shimmer : { 0.0f, 0.5f, 1.0f })
                for (float decay : { 0.2f, 1.0f })
                {
                    Space::Params p = defaults();
                    p.decay = decay; p.shimmer = shimmer;
                    Space s;
                    setup (s, rate, p);
                    const Vec n = noise (rate, 0.5, 0.3f, 61);
                    run (s, n, n);
                    const int blocks = (int) (8.0 * rate / 256.0);
                    Vec z (256, 0.0f), oL (256), oR (256);
                    int underflows = 0;
                    for (int b = 0; b < blocks; ++b)
                    {
                        std::feclearexcept (FE_ALL_EXCEPT);
                        s.process (z.data(), z.data(), oL.data(), oR.data(), 256);
                        underflows += std::fetestexcept (FE_UNDERFLOW) != 0 ? 1 : 0;
                    }
                    const double share = (double) underflows / (double) blocks;
                    if (share >= worst)
                    {
                        worst = share;
                        std::snprintf (detail, sizeof detail, "worst %.2f %% of tail blocks (%g kHz, shimmer %.1f, decay %.1f s)",
                                       100.0 * share, rate / 1000.0, (double) shimmer, (double) decay);
                    }
                }
        check (worst < 0.005, "no denormals while the tail fades (FP underflow in < 0.5 % of blocks)", "%s", detail);
    }

    //================================================================================================
    std::printf ("\nSpace: smoothing (no clicks / zipper)\n");
    {
        // A 150 Hz sine leaves (almost) nothing above 8 kHz; a click or zipper would. For each parameter jump
        // (setParams A -> B in one block) the 4th-order 8 kHz high-passed output in the 0.5 s after the jump
        // must not exceed 2x the steady-state level of A and of B (nor an absolute -80 dB re the output rms).
        struct Jump { const char* name; Space::Params a, b; };
        std::vector<Jump> jumps;
        auto add = [&] (const char* name, auto&& mutateA, auto&& mutateB)
        {
            Jump j { name, defaults(), defaults() };
            j.a.shimmerInterval = j.b.shimmerInterval = 0.0f;
            mutateA (j.a);
            mutateB (j.b);
            jumps.push_back (j);
        };
        add ("size 0.1 -> 0.9", [] (Space::Params& p) { p.size = 0.1f; }, [] (Space::Params& p) { p.size = 0.9f; });
        add ("decay 20 -> 0.2", [] (Space::Params& p) { p.decay = 20.0f; }, [] (Space::Params& p) { p.decay = 0.2f; });
        add ("damping 0 -> 1", [] (Space::Params& p) { p.damping = 0.0f; }, [] (Space::Params& p) { p.damping = 1.0f; });
        add ("preDelay 0 -> 0.25 s", [] (Space::Params& p) { p.preDelay = 0.0f; }, [] (Space::Params& p) { p.preDelay = 0.25f; });
        add ("diffusion 0 -> 1", [] (Space::Params& p) { p.diffusion = 0.0f; }, [] (Space::Params& p) { p.diffusion = 1.0f; });
        add ("modulation 0 -> 1", [] (Space::Params& p) { p.modulation = 0.0f; }, [] (Space::Params& p) { p.modulation = 1.0f; });
        add ("shimmer 0 -> 1 (unison)", [] (Space::Params& p) { p.shimmer = 0.0f; }, [] (Space::Params& p) { p.shimmer = 1.0f; });
        add ("lowCut 20 -> 1000 Hz", [] (Space::Params& p) { p.lowCut = 20.0f; }, [] (Space::Params& p) { p.lowCut = 1000.0f; });
        add ("width 0 -> 1", [] (Space::Params& p) { p.width = 0.0f; }, [] (Space::Params& p) { p.width = 1.0f; });
        add ("everything at once", [] (Space::Params& p) { p.size = 0.2f; p.decay = 8.0f; p.damping = 0.1f; p.preDelay = 0.01f; p.diffusion = 0.2f; p.width = 0.3f; },
                                   [] (Space::Params& p) { p.size = 0.8f; p.decay = 1.0f; p.damping = 0.9f; p.preDelay = 0.2f; p.diffusion = 1.0f; p.width = 1.0f; p.modulation = 1.0f; });

        const Vec tone = sine (sr, 150.0, 3.0, 0.5f);
        const size_t sw = (size_t) (1.5 * sr);
        for (const auto& j : jumps)
        {
            auto steady = [&] (const Space::Params& p)
            {
                Space s;
                setup (s, sr, p);
                const Stereo o = run (s, tone, tone);
                return std::max (hfPeak (o.l, sr, 8000.0f, (size_t) (1.0 * sr), o.l.size()), hfPeak (o.r, sr, 8000.0f, (size_t) (1.0 * sr), o.r.size()));
            };
            Space s;
            setup (s, sr, j.a);
            Stereo o { Vec (tone.size()), Vec (tone.size()) };
            for (size_t i = 0; i < tone.size(); i += 256)
            {
                if (i == sw) s.setParams (j.b);
                const int n = (int) std::min<size_t> (256, tone.size() - i);
                s.process (tone.data() + i, tone.data() + i, o.l.data() + i, o.r.data() + i, n);
            }
            const double trans = std::max (hfPeak (o.l, sr, 8000.0f, sw, sw + (size_t) (0.5 * sr)), hfPeak (o.r, sr, 8000.0f, sw, sw + (size_t) (0.5 * sr)));
            const double floorLevel = 1e-4 * std::max (rms (o.l, (size_t) sr), 1e-3);
            const double ref = std::max ({ steady (j.a), steady (j.b), floorLevel });
            char what[96];
            std::snprintf (what, sizeof (what), "no click: %s", j.name);
            check (trans < 2.0 * ref, what, "HF peak %.1f dB re steady/floor", db (trans / ref));
        }
        {
            // shimmer interval glide (0 -> +7 st) with shimmer on: transition HF <= 2x the steady HF of either end
            Space::Params a = defaults(), b = defaults();
            a.shimmer = b.shimmer = 0.4f; a.shimmerInterval = 0.0f; b.shimmerInterval = 7.0f;
            auto steady = [&] (const Space::Params& p)
            {
                Space st;
                setup (st, sr, p);
                const Stereo o = run (st, tone, tone);
                return hfPeak (o.l, sr, 8000.0f, (size_t) (1.0 * sr), o.l.size());
            };
            Space s;
            setup (s, sr, a);
            Stereo o { Vec (tone.size()), Vec (tone.size()) };
            for (size_t i = 0; i < tone.size(); i += 256)
            {
                if (i == sw) s.setParams (b);
                const int n = (int) std::min<size_t> (256, tone.size() - i);
                s.process (tone.data() + i, tone.data() + i, o.l.data() + i, o.r.data() + i, n);
            }
            const double trans = hfPeak (o.l, sr, 8000.0f, sw, sw + (size_t) (0.5 * sr));
            const double ref = std::max ({ steady (a), steady (b), 1e-4 * rms (o.l, (size_t) sr) });
            check (trans < 2.0 * ref, "no click: shimmer interval 0 -> +7 st (shimmer on)", "HF peak %.1f dB re steady", db (trans / ref));
        }
    }
    {
        // pre-delay is a delay: the onset moves by exactly the pre-delay
        auto onset = [&] (float pd)
        {
            Space::Params p = defaults();
            p.preDelay = pd;
            const Stereo ir = impulseResponse (sr, p, 0.6);
            for (size_t i = 0; i < ir.l.size(); ++i) if (std::abs (ir.l[i]) > 1e-6f || std::abs (ir.r[i]) > 1e-6f) return (long) i;
            return -1L;
        };
        const long o0 = onset (0.0f), o1 = onset (0.1f);
        check (o0 >= 0 && std::abs ((o1 - o0) - 4800L) <= 1, "pre-delay 0.1 s shifts the onset by 4800 samples", "%ld samples", o1 - o0);
    }
    {
        // low cut on the input
        auto level = [&] (float lowCut)
        {
            Space::Params p = defaults();
            p.lowCut = lowCut;
            Space s;
            setup (s, sr, p);
            const Vec t = sine (sr, 60.0, 3.0, 0.5f);
            return rms (run (s, t, t).l, (size_t) (1.5 * sr));
        };
        const double d = db (level (400.0f) / level (20.0f));
        check (d < -20.0, "lowCut 400 Hz removes a 60 Hz tone from the reverb", "%.1f dB", d);
    }

    //================================================================================================
    std::printf ("\nSpace: reset, determinism, levels\n");
    {
        Space s;
        setup (s, sr, defaults());
        const Vec n = noise (sr, 2.0, 0.3f, 71);
        run (s, n, n);
        s.reset();
        const Vec z (24000, 0.0f);
        const Stereo o = run (s, z, z);
        check (peakStereo (o) == 0.0, "reset() clears every state (silence in -> exact silence out)", "");

        Space::Params p = defaults();
        p.shimmer = 0.5f;
        s.setParams (p);
        run (s, n, n);
        s.reset();
        const Vec imp = impulse (sr, 1.0);
        const Stereo a = run (s, imp, imp);
        Space fresh;
        setup (fresh, sr, p);
        const Stereo b = run (fresh, imp, imp);
        double diff = 0;
        for (size_t i = 0; i < a.l.size(); ++i) diff = std::max ({ diff, (double) std::abs (a.l[i] - b.l[i]), (double) std::abs (a.r[i] - b.r[i]) });
        check (diff == 0.0, "after reset() the impulse response equals a fresh instance's", "max diff %.2e", diff);

        Space c1, c2;
        setup (c1, sr, p);
        setup (c2, sr, p);
        const Stereo x1 = run (c1, n, n, 1), x2 = run (c2, n, n, 509);
        double bd = 0;
        for (size_t i = 0; i < x1.l.size(); ++i) bd = std::max (bd, (double) std::abs (x1.l[i] - x2.l[i]));
        check (bd == 0.0, "block-size invariant (block 1 vs 509 bit-identical)", "max diff %.2e", bd);
    }
    {
        char detail[256] = {};
        int pos = 0;
        bool ok = true;
        for (float decay : { 0.5f, 2.5f, 20.0f })
        {
            Space::Params p = defaults();
            p.decay = decay;
            Space s;
            setup (s, sr, p);
            const Vec n = noise (sr, 8.0, 0.1f, 81);
            const Stereo o = run (s, n, n);
            const double g = db (rms (o.l, (size_t) (4 * sr)) / rms (n));
            ok = ok && g > -6.0 && g < 4.0;
            pos += std::snprintf (detail + pos, sizeof (detail) - (size_t) pos, "%.1fs %+.1f dB  ", decay, g);
        }
        check (ok, "wet level (noise gain) stays within -6..+4 dB from decay 0.5 to 20 s", "%s", detail);
    }

    //================================================================================================
    std::printf ("\nSpace: CPU (stereo, block 256, process CPU time, best of 5)\n");
    {
        Space::Params p = defaults();
        double wallOff = 0, wallOn = 0;
        const double off = cpuPercent (sr, p, 4.0, &wallOff);
        p.shimmer = 0.6f;
        const double on = cpuPercent (sr, p, 4.0, &wallOn);
        check (off < 1.5 * testkit::cpuGateScale(), "CPU at 48 kHz, shimmer off (< 1.5 % of one core)", "%.3f %% (wall %.3f %%)", off, wallOff);
        check (on < 1.5 * testkit::cpuGateScale(), "CPU at 48 kHz, shimmer on  (< 1.5 % of one core)", "%.3f %% (wall %.3f %%)", on, wallOn);
        std::printf ("  [info] shimmer on: 44.1 kHz %.3f %%   96 kHz %.3f %%   192 kHz %.3f %%\n",
                     cpuPercent (44100.0, p, 2.0), cpuPercent (96000.0, p, 2.0), cpuPercent (192000.0, p, 1.0));
    }

    return summary();
}
