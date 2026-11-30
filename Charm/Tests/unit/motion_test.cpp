// CHARM - Motion unit tests (pure C++17).
// Build: g++ -std=c++17 -O2 -Wall -Wextra -Wshadow -I Source/dsp -I Tests/unit Tests/unit/motion_test.cpp -o motion_test

#include "Motion.h"
#include "RealFFT.h"
#include "TestKit.h"

#include <cstdio>
#include <random>

using namespace testkit;
using charm::Motion;

#define CHECK(...) testkit::check (__VA_ARGS__)

namespace
{
struct Stereo { Vec L, R; };

Motion::Params depths (float pan, float trem, float filt, float chor, float shape = 0, float rate = 1, float bpm = 120, float phase = 0)
{
    Motion::Params p;
    p.bpm = bpm; p.rateBeats = rate; p.pan = pan; p.tremolo = trem; p.filter = filt; p.chorus = chor; p.shape = shape; p.phase = phase;
    return p;
}

/** Runs `m` over a copy of the input in blocks; if `sync`, sends the song position before every block. */
Stereo run (Motion& m, const Vec& inL, const Vec& inR, double sr, int block, bool sync = false, double bpm = 120)
{
    Stereo s { inL, inR };
    const size_t n = s.L.size();
    for (size_t i = 0; i < n; i += (size_t) block)
    {
        const int len = (int) std::min ((size_t) block, n - i);
        if (sync) m.setTransportBeats ((double) i * bpm / 60.0 / sr);
        m.process (s.L.data() + i, s.R.data() + i, len);
    }
    return s;
}

double correlation (const Vec& a, const Vec& b, size_t from = 0, size_t to = (size_t) -1)
{
    to = std::min ({ to, a.size(), b.size() });
    double ma = 0, mb = 0;
    for (size_t i = from; i < to; ++i) { ma += a[i]; mb += b[i]; }
    const double cnt = (double) (to - from);
    ma /= cnt; mb /= cnt;
    double sab = 0, saa = 0, sbb = 0;
    for (size_t i = from; i < to; ++i)
    {
        const double x = a[i] - ma, y = b[i] - mb;
        sab += x * y; saa += x * x; sbb += y * y;
    }
    return sab / std::sqrt (saa * sbb + 1e-30);
}

/** Sample positions (with linear sub-sample interpolation) where v crosses `level` upwards / downwards. */
std::vector<double> crossings (const Vec& v, double level, bool upward, size_t from = 1)
{
    std::vector<double> out;
    for (size_t i = std::max<size_t> (from, 1); i < v.size(); ++i)
    {
        const double a = v[i - 1] - level, b = v[i] - level;
        if (upward ? (a < 0 && b >= 0) : (a > 0 && b <= 0))
            out.push_back ((double) (i - 1) + a / (a - b));
    }
    return out;
}

/** Peak of a 4th-order high-pass (2x Butterworth @ fc) of v[from..): energy where a clean low tone has none. */
double hfPeak (const Vec& v, double sr, double fc, size_t from)
{
    charm::Biquad h1, h2;
    h1.set (charm::Biquad::Type::highpass, (float) fc, 0.70710678f, 0, (float) sr);
    h2.set (charm::Biquad::Type::highpass, (float) fc, 0.70710678f, 0, (float) sr);
    double p = 0;
    for (size_t i = 0; i < v.size(); ++i)
    {
        const float y = h2.process (h1.process (v[i]));
        if (i >= from) p = std::max (p, (double) std::abs (y));
    }
    return p;
}

/** Spectral centroid (Hz) of v[a, a + N) with a Hann window. */
double centroid (const RealFFT& fft, const Vec& v, size_t a, double sr)
{
    const int N = fft.getSize();
    std::vector<float> buf ((size_t) N + 2, 0.0f);
    for (int i = 0; i < N; ++i)
        buf[(size_t) i] = v[a + (size_t) i] * (float) (0.5 - 0.5 * std::cos (2.0 * kPi * i / N));
    fft.forward (buf.data());
    double num = 0, den = 0;
    for (int k = 1; k <= N / 2; ++k)
    {
        const double re = buf[(size_t) (2 * k)], im = buf[(size_t) (2 * k + 1)];
        const double pw = re * re + im * im;
        num += pw * k * sr / N; den += pw;
    }
    return num / (den + 1e-30);
}

/** Welch power spectrum (Hann, 50 % overlap), N/2+1 bins. */
std::vector<double> welch (const RealFFT& fft, const Vec& v, size_t from)
{
    const int N = fft.getSize();
    std::vector<double> acc ((size_t) N / 2 + 1, 0.0);
    std::vector<float> buf ((size_t) N + 2);
    for (size_t a = from; a + (size_t) N <= v.size(); a += (size_t) N / 2)
    {
        for (int i = 0; i < N; ++i) buf[(size_t) i] = v[a + (size_t) i] * (float) (0.5 - 0.5 * std::cos (2.0 * kPi * i / N));
        buf[(size_t) N] = buf[(size_t) N + 1] = 0;
        fft.forward (buf.data());
        for (int k = 0; k <= N / 2; ++k)
            acc[(size_t) k] += (double) buf[(size_t) (2 * k)] * buf[(size_t) (2 * k)] + (double) buf[(size_t) (2 * k + 1)] * buf[(size_t) (2 * k + 1)];
    }
    return acc;
}

/** Phase (radians) of the `hz` component of v[a, b) (single-bin DFT). */
double tonePhase (const Vec& v, double sr, double hz, size_t a, size_t b)
{
    double re = 0, im = 0;
    for (size_t i = a; i < b; ++i)
    {
        const double ph = 2.0 * kPi * hz * (double) i / sr;
        re += v[i] * std::cos (ph); im -= v[i] * std::sin (ph);
    }
    return std::atan2 (im, re);
}

bool bitExact (const Vec& a, const Vec& b)
{
    if (a.size() != b.size()) return false;
    for (size_t i = 0; i < a.size(); ++i) if (a[i] != b[i]) return false;
    return true;
}
} // namespace

int main()
{
    const double sr = 48000.0;
    std::printf ("Motion tests\n");

    // ------------------------------------------------------------------ 1. exact passthrough at depth 0
    {
        Motion m; m.prepare (sr, 512);
        const Vec nL = noise (sr, 2.0, 0.3f, 11), nR = noise (sr, 2.0, 0.3f, 12);
        Stereo out { nL, nR };
        std::mt19937 rng (3);
        for (size_t i = 0; i < nL.size();)
        {
            const int len = (int) std::min<size_t> (1 + rng() % 700, nL.size() - i);
            if (rng() % 2) m.setTransportBeats ((double) i / sr * 2.0);
            m.process (out.L.data() + i, out.R.data() + i, len);
            i += (size_t) len;
        }
        CHECK (bitExact (out.L, nL) && bitExact (out.R, nR), "all depths 0 -> bit-exact passthrough (random blocks)", "");

        // turn every stage on, then back off: once the 40 ms smoothing settles it must be exact again
        Motion m2; m2.prepare (sr, 512);
        m2.setParams (depths (1, 1, 1, 1, 0.5f));
        Stereo a { noise (sr, 1.0, 0.3f, 4), noise (sr, 1.0, 0.3f, 5) };
        m2.process (a.L.data(), a.R.data(), (int) a.L.size());
        m2.setParams (depths (0, 0, 0, 0, 0.5f));
        Stereo b { noise (sr, 2.0, 0.3f, 6), noise (sr, 2.0, 0.3f, 7) };
        const Stereo ref = b;
        m2.process (b.L.data(), b.R.data(), (int) b.L.size());
        bool exactTail = true;
        for (size_t i = (size_t) (1.0 * sr); i < b.L.size(); ++i)
            exactTail = exactTail && b.L[i] == ref.L[i] && b.R[i] == ref.R[i];
        CHECK (exactTail, "depths back to 0 -> bit-exact again after smoothing", "");

        // each stage individually at depth 0 while the others run must not change that stage's contract
        Motion m3; m3.prepare (sr, 512);
        m3.setParams (depths (0, 0, 0, 0));
        Stereo dc { Vec ((size_t) sr, 0.25f), Vec ((size_t) sr, -0.25f) };
        const Stereo dcRef = dc;
        m3.process (dc.L.data(), dc.R.data(), (int) dc.L.size());
        CHECK (bitExact (dc.L, dcRef.L) && bitExact (dc.R, dcRef.R), "DC input untouched at depth 0", "");
    }

    // ------------------------------------------------------------------ 2. auto-pan: period, opposite phase, equal power
    {
        Motion m; m.prepare (sr, 512);
        m.setParams (depths (1, 0, 0, 0, 0, 1, 120));
        m.reset();
        const size_t n = (size_t) (4.5 * sr);
        Stereo o = run (m, Vec (n, 0.5f), Vec (n, 0.5f), sr, 256);
        Vec gL (n), gR (n), diff (n);
        double maxPowErr = 0, maxL = 0, minL = 10;
        for (size_t i = 0; i < n; ++i)
        {
            gL[i] = o.L[i] / 0.5f; gR[i] = o.R[i] / 0.5f; diff[i] = gR[i] - gL[i];
            if (i > (size_t) (0.1 * sr))
            {
                maxPowErr = std::max (maxPowErr, std::abs (10.0 * std::log10 ((gL[i] * gL[i] + gR[i] * gR[i]) / 2.0)));
                maxL = std::max (maxL, (double) gL[i]); minL = std::min (minL, (double) gL[i]);
            }
        }
        const auto up = crossings (diff, 0.0, true, (size_t) (0.1 * sr));
        double worst = 0, mean = 0;
        for (size_t k = 1; k < up.size(); ++k) { const double p = (up[k] - up[k - 1]) / sr; mean += p; worst = std::max (worst, std::abs (p - 0.5)); }
        mean /= (double) std::max<size_t> (1, up.size() - 1);
        const double corr = correlation (gL, gR, (size_t) (0.1 * sr));
        // whole number of LFO cycles (0.5 s .. 4.5 s) -> exact single-bin phase at 2 Hz
        double dph = tonePhase (gL, sr, 2.0, (size_t) (0.5 * sr), n) - tonePhase (gR, sr, 2.0, (size_t) (0.5 * sr), n);
        dph = std::abs (std::remainder (dph, 2.0 * kPi)) * 180.0 / kPi;
        CHECK (up.size() >= 7 && worst < 0.0005, "pan period = 1 beat at 120 BPM (0.5 s)", "mean %.5f s, worst dev %.3f ms, %zu cycles", mean, worst * 1e3, up.size() - 1);
        CHECK (std::abs (dph - 180.0) < 0.5 && corr < -0.9, "pan L/R gain modulation in opposite phase", "phase diff %.2f deg, corr %.3f", dph, corr);
        CHECK (maxPowErr < 0.05, "equal-power law: gL^2 + gR^2 = 2 (+-0.05 dB)", "max err %.4f dB", maxPowErr);
        CHECK (maxL > 1.40 && minL < 0.02, "full depth swings hard L .. hard R", "gL %.3f .. %.3f", minL, maxL);

        // half depth stays inside the field
        Motion h; h.prepare (sr, 512); h.setParams (depths (0.5f, 0, 0, 0)); h.reset();
        Stereo oh = run (h, Vec (n, 0.5f), Vec (n, 0.5f), sr, 256);
        double mn = 10, mx = 0;
        for (size_t i = (size_t) (0.1 * sr); i < n; ++i) { mn = std::min (mn, (double) oh.L[i] / 0.5); mx = std::max (mx, (double) oh.L[i] / 0.5); }
        // theta = (1 -+ 0.5) pi/4 -> gL in [sqrt2 cos(3pi/8), sqrt2 cos(pi/8)] = [0.541, 1.307]
        CHECK (std::abs (mn - 0.5412) < 0.01 && std::abs (mx - 1.3066) < 0.01, "half depth pan range matches the law", "gL %.4f .. %.4f", mn, mx);
    }

    // ------------------------------------------------------------------ 3. transport phase lock + phase offset
    {
        const size_t n = (size_t) (4.0 * sr);
        for (float phaseParam : { 0.0f, 0.25f })
        {
            Motion m; m.prepare (sr, 512);
            m.setParams (depths (1, 0, 0, 0, 0, 1, 120, phaseParam));
            m.reset();
            // start the song mid-way (beat 7.3) so free-run phase 0 and the transport phase differ
            Stereo o { Vec (n, 0.5f), Vec (n, 0.5f) };
            const double beat0 = 7.3;
            for (size_t i = 0; i < n; i += 300)
            {
                const int len = (int) std::min<size_t> (300, n - i);
                m.setTransportBeats (beat0 + (double) i * 2.0 / sr);
                m.process (o.L.data() + i, o.R.data() + i, len);
            }
            Vec diff (n);
            for (size_t i = 0; i < n; ++i) diff[i] = o.R[i] - o.L[i];
            const auto up = crossings (diff, 0.0, true, (size_t) (0.2 * sr));
            // pan = sin: upward centre crossing where frac (beat / rate + phase) == 0
            double worst = 0;
            for (double c : up)
            {
                const double beat = beat0 + c * 2.0 / sr;
                double e = beat + phaseParam; e -= std::round (e);
                worst = std::max (worst, std::abs (e) * 0.5);   // beats -> seconds at 120 BPM
            }
            CHECK (up.size() >= 6 && worst < 0.0005, phaseParam == 0 ? "transport lock: pan centre on the beat" : "phase offset 0.25 shifts by a quarter cycle",
                   "worst %.3f ms over %zu crossings", worst * 1e3, up.size());
        }

        // host loop: beats 0..2.6 then jump back to 0.4; the PLL must re-lock smoothly within ~100 ms
        {
            Motion m; m.prepare (sr, 512);
            m.setParams (depths (1, 0, 0, 0, 0, 1, 120));
            m.reset();
            Stereo o { Vec (n, 0.5f), Vec (n, 0.5f) };
            const size_t jumpAt = (size_t) (1.3 * sr);
            auto beatAt = [&] (size_t i) { return i < jumpAt ? (double) i * 2.0 / sr : 0.4 + (double) (i - jumpAt) * 2.0 / sr; };
            for (size_t i = 0; i < n; i += 256)
            {
                m.setTransportBeats (beatAt (i));
                m.process (o.L.data() + i, o.R.data() + i, (int) std::min<size_t> (256, n - i));
            }
            Vec diff (n);
            for (size_t i = 0; i < n; ++i) diff[i] = o.R[i] - o.L[i];
            const auto up = crossings (diff, 0.0, true, jumpAt + (size_t) (0.1 * sr));
            double worst = 0;
            for (double c : up)
            {
                double e = beatAt ((size_t) c) + ((c - std::floor (c)) * 2.0 / sr);
                e -= std::round (e);
                worst = std::max (worst, std::abs (e) * 0.5);
            }
            const double hf = hfPeak (o.L, sr, 6000, (size_t) (0.05 * sr));
            CHECK (up.size() >= 4 && worst < 0.0005 && hf < 1e-4, "loop jump: PLL re-locks within 100 ms, click free",
                   "worst %.3f ms, HF peak %.1e", worst * 1e3, hf);
        }

        // first transport message after reset() snaps: on the grid from the first beat of a bounce
        {
            Motion m; m.prepare (sr, 512);
            m.setParams (depths (1, 0, 0, 0, 0, 1, 120));
            m.reset();
            const double b0 = 13.37;
            Stereo o { Vec (n / 4, 0.5f), Vec (n / 4, 0.5f) };
            for (size_t i = 0; i < o.L.size(); i += 512)
            {
                m.setTransportBeats (b0 + (double) i * 2.0 / sr);
                m.process (o.L.data() + i, o.R.data() + i, (int) std::min<size_t> (512, o.L.size() - i));
            }
            Vec diff (o.L.size());
            for (size_t i = 0; i < diff.size(); ++i) diff[i] = o.R[i] - o.L[i];
            const auto up = crossings (diff, 0.0, true, 1);
            double e = up.empty() ? 1.0 : b0 + up[0] * 2.0 / sr;
            e -= std::round (e);
            CHECK (! up.empty() && std::abs (e) * 0.5 < 0.0005, "bounce after reset(): first beat already on the grid", "first crossing err %.3f ms", std::abs (e) * 500.0);
        }

        // tremolo peaks (loudest) on the beat under transport lock
        Motion m; m.prepare (sr, 512);
        m.setParams (depths (0, 1, 0, 0, 0, 1, 120));
        m.reset();
        Stereo o = run (m, Vec (n, 0.5f), Vec (n, 0.5f), sr, 128, true, 120);
        Vec g (n);
        for (size_t i = 0; i < n; ++i) g[i] = o.L[i] / 0.5f;
        const auto upC = crossings (g, 0.5, true, (size_t) (0.2 * sr));
        const auto dnC = crossings (g, 0.5, false, (size_t) (0.2 * sr));
        double worst = 0; int cnt = 0;
        for (double u : upC)
            for (double d : dnC)
                if (d > u && d - u < 0.5 * sr)
                {
                    const double peakT = 0.5 * (u + d) / sr;   // seconds; beats at multiples of 0.5 s
                    double e = peakT / 0.5; e -= std::round (e);
                    worst = std::max (worst, std::abs (e) * 0.5); ++cnt;
                    break;
                }
        double gmin = 10, gmax = 0;
        for (size_t i = (size_t) (0.2 * sr); i < n; ++i) { gmin = std::min (gmin, (double) g[i]); gmax = std::max (gmax, (double) g[i]); }
        CHECK (cnt >= 6 && worst < 0.0005, "tremolo loudest on the beat (transport lock)", "worst %.3f ms over %d peaks", worst * 1e3, cnt);
        CHECK (gmin < 0.005 && gmax > 0.995, "tremolo depth 1 -> gain 0 .. 1", "%.4f .. %.4f", gmin, gmax);

        Motion h; h.prepare (sr, 512); h.setParams (depths (0, 0.5f, 0, 0)); h.reset();
        Stereo oh = run (h, Vec (n, 0.5f), Vec (n, 0.5f), sr, 128);
        double hmin = 10, hmax = 0;
        for (size_t i = (size_t) (0.2 * sr); i < n; ++i) { hmin = std::min (hmin, (double) oh.L[i] / 0.5); hmax = std::max (hmax, (double) oh.L[i] / 0.5); }
        CHECK (std::abs (hmin - 0.5) < 0.005 && hmax > 0.995, "tremolo depth 0.5 -> gain 0.5 .. 1", "%.4f .. %.4f", hmin, hmax);

        // rate: 1/4 beat at 120 BPM = 125 ms period; 8 bars at 120 BPM = 16 s (check via phase)
        Motion q; q.prepare (sr, 512); q.setParams (depths (0, 1, 0, 0, 0, 0.25f, 120)); q.reset();
        Stereo oq = run (q, Vec (n, 0.5f), Vec (n, 0.5f), sr, 512);
        const auto uq = crossings (oq.L, 0.25, true, (size_t) (0.2 * sr));
        double mq = 0;
        for (size_t k = 1; k < uq.size(); ++k) mq += (uq[k] - uq[k - 1]) / sr;
        mq /= (double) std::max<size_t> (1, uq.size() - 1);
        CHECK (std::abs (mq - 0.125) < 0.0002, "rateBeats 1/4 at 120 BPM -> 125 ms period", "%.5f s", mq);
    }

    // ------------------------------------------------------------------ 4. shape: sine -> rounded square
    {
        const size_t n = (size_t) (3.0 * sr);
        auto dwell = [&] (float shape, double& maxStep)
        {
            Motion m; m.prepare (sr, 512); m.setParams (depths (0, 1, 0, 0, shape, 1, 120)); m.reset();
            Stereo o = run (m, Vec (n, 0.5f), Vec (n, 0.5f), sr, 512);
            size_t extreme = 0, total = 0; maxStep = 0;
            for (size_t i = (size_t) (0.2 * sr); i < n; ++i)
            {
                const double g = o.L[i] / 0.5;
                extreme += (g > 0.95 || g < 0.05) ? 1 : 0; ++total;
                maxStep = std::max (maxStep, std::abs ((double) o.L[i] - o.L[i - 1]) / 0.5);
            }
            return (double) extreme / (double) total;
        };
        double stepSine = 0, stepSq = 0;
        const double fSine = dwell (0.0f, stepSine), fSq = dwell (1.0f, stepSq);
        CHECK (fSine < 0.35 && fSq > 0.75, "shape morphs sine -> square (time at the extremes)", "sine %.2f, square %.2f", fSine, fSq);

        // fastest rate (1/16 beat @ 190 BPM, ~79 ms period) at full square: edges are still slewed
        Motion f; f.prepare (sr, 512); f.setParams (depths (0, 1, 0, 0, 1, 1.0f / 16.0f, 190)); f.reset();
        Stereo o = run (f, Vec (n, 0.5f), Vec (n, 0.5f), sr, 512);
        double ms = 0;
        for (size_t i = (size_t) (0.1 * sr); i < n; ++i) ms = std::max (ms, std::abs ((double) o.L[i] - o.L[i - 1]) / 0.5);
        CHECK (ms < 0.02, "square edges slewed even at 1/16 @ 190 BPM", "max gain step/sample %.4f (>= %.1f ms per full swing)", ms, 1e3 / (ms * sr));
    }

    // ------------------------------------------------------------------ 5. filter sweep
    {
        RealFFT fft (11);   // 2048
        const size_t n = (size_t) (6.0 * sr);
        const Vec wn = noise (sr, 6.0, 0.25f, 21);
        Motion m; m.prepare (sr, 512); m.setParams (depths (0, 0, 1, 0, 0, 4, 120)); m.reset();   // 2 s period
        Stereo o = run (m, wn, wn, sr, 512);
        std::vector<double> lc, lfo;
        double cOpen = 0, cClosed = 1e9;
        for (size_t a = (size_t) (0.25 * sr); a + 2048 < n; a += 1024)
        {
            const double c = centroid (fft, o.L, a, sr);
            const double t = ((double) a + 1024.0) / sr;
            const double ph = std::fmod (t / 2.0, 1.0);
            lc.push_back (std::log (c)); lfo.push_back (std::cos (2.0 * kPi * ph));
            if (std::abs (ph) < 0.03 || std::abs (ph - 1.0) < 0.03) cOpen = std::max (cOpen, c);
            if (std::abs (ph - 0.5) < 0.03) cClosed = std::min (cClosed, c);
        }
        Vec lcf (lc.begin(), lc.end()), lfof (lfo.begin(), lfo.end());
        const double r = correlation (lcf, lfof);
        CHECK (cOpen > 4.0 * cClosed, "filter sweep: centroid open >> closed", "open %.0f Hz, closed %.0f Hz (x%.1f)", cOpen, cClosed, cOpen / cClosed);
        CHECK (r > 0.95, "centroid follows the tempo LFO (bright on the beat)", "corr(log centroid, cos) %.3f", r);

        // quasi-static extremes (8 bars at 20 BPM = 96 s period): verify the +-3 octave mapping and tame Q
        auto staticGain = [&] (float phase, double hz)
        {
            Motion s; s.prepare (sr, 512); s.setParams (depths (0, 0, 1, 0, 0, 32, 20, phase)); s.reset();
            const Vec x = sine (sr, hz, 0.6, 0.25f);
            Stereo os = run (s, x, x, sr, 512);
            return db (toneAmplitude (os.L, sr, hz, (size_t) (0.3 * sr), os.L.size()) / 0.25);
        };
        const double g150 = staticGain (0.5f, 150), g1200 = staticGain (0.5f, 1200), g80 = staticGain (0.5f, 80);
        const double o1k = staticGain (0.0f, 1000), o9k6 = staticGain (0.0f, 9600), o19k = staticGain (0.0f, 19000);
        double peak = -100;
        for (double hz = 60; hz < 400; hz *= 1.06) peak = std::max (peak, staticGain (0.5f, hz));
        // analog prototype at depth 1: Q = 0.707 + 0.6; |H(f)| = 1 / sqrt ((1 - r^2)^2 + (r / Q)^2), r = f / fc
        const double Q = 0.70710678 + 0.6;
        auto lpDb = [&] (double fr) { return -10.0 * std::log10 ((1 - fr * fr) * (1 - fr * fr) + (fr / Q) * (fr / Q)); };
        CHECK (std::abs (g150 - lpDb (1.0)) < 0.3 && std::abs (g80 - lpDb (80.0 / 150.0)) < 0.3 && g1200 < -30.0,
               "closed: fc = 150 Hz (-3 oct), Q 1.3", "80 Hz %.2f (exp %.2f), 150 Hz %.2f (exp %.2f), 1.2 kHz %.1f dB",
               g80, lpDb (80.0 / 150.0), g150, lpDb (1.0), g1200);
        CHECK (peak < 4.0, "resonant peak < +4 dB (never self-oscillating)", "peak %.2f dB", peak);
        CHECK (std::abs (o1k) < 0.3 && o9k6 > 0.0 && o9k6 < 4.0 && o19k < -9.0, "open: fc = 9.6 kHz (+3 oct)", "1 kHz %.2f, 9.6 kHz %.2f, 19 kHz %.1f dB", o1k, o9k6, o19k);

        // impulse ring-out with the filter parked at its most resonant point
        Motion s; s.prepare (sr, 512); s.setParams (depths (0, 0, 1, 0, 1, 32, 20, 0.5f)); s.reset();
        const Vec imp = impulse (sr, 1.0, 100, 1.0f);
        Stereo oi = run (s, imp, imp, sr, 512);
        const double tail = rms (oi.L, (size_t) (0.25 * sr), oi.L.size());
        CHECK (tail < 1e-7, "filter impulse response dies out (no self-oscillation)", "rms after 250 ms %.2e", tail);

        // small depth = gentle, high "air" sweep (no static dull low-pass)
        Motion lo; lo.prepare (sr, 512); lo.setParams (depths (0, 0, 0.1f, 0, 0, 1, 120)); lo.reset();
        const Vec t1 = sine (sr, 1000, 2.0, 0.25f);
        Stereo ol = run (lo, t1, t1, sr, 512);
        double worst = 0;
        for (size_t a = (size_t) (0.3 * sr); a + 4800 < ol.L.size(); a += 4800)
            worst = std::max (worst, std::abs (db (toneAmplitude (ol.L, sr, 1000, a, a + 4800) / 0.25)));
        CHECK (worst < 0.3, "filter depth 0.1 leaves the mids alone (< 0.3 dB at 1 kHz)", "max dev %.3f dB", worst);
    }

    // ------------------------------------------------------------------ 6. chorus width and colour
    {
        RealFFT fft (12);
        const Vec wn = noise (sr, 8.0, 0.25f, 31);
        Motion m; m.prepare (sr, 512); m.setParams (depths (0, 0, 0, 1)); m.reset();
        Stereo o = run (m, wn, wn, sr, 512);
        const size_t from = (size_t) (0.5 * sr);
        const double corr = correlation (o.L, o.R, from);
        const double lvL = db (rms (o.L, from) / rms (wn, from)), lvR = db (rms (o.R, from) / rms (wn, from));
        CHECK (corr < 0.9, "chorus widens mono noise (L/R correlation < 0.9)", "corr %.3f", corr);
        CHECK (std::abs (lvL) < 1.5 && std::abs (lvR) < 1.5, "chorus keeps the level (equal-power mix)", "L %.2f dB, R %.2f dB", lvL, lvR);

        // time-averaged spectrum ~flat: the comb moves, it never parks (no metallic colouration)
        const auto pin = welch (fft, wn, from), pout = welch (fft, o.L, from);
        double worst = 0;
        for (double fc = 100; fc <= 5000; fc *= std::pow (2.0, 1.0 / 3.0))
        {
            double ei = 0, eo = 0;
            for (int k = (int) (fc / std::pow (2.0, 1.0 / 6.0) * 4096 / sr); k <= (int) (fc * std::pow (2.0, 1.0 / 6.0) * 4096 / sr); ++k)
            { ei += pin[(size_t) k]; eo += pout[(size_t) k]; }
            worst = std::max (worst, std::abs (10.0 * std::log10 (eo / ei)));
        }
        CHECK (worst < 1.5, "chorus long-term spectrum flat within 1.5 dB (1/3 oct, 100 Hz-5 kHz)", "worst band %.2f dB", worst);

        const Vec ton = sine (sr, 440, 3.0, 0.3f);
        Stereo ot = run (m, ton, ton, sr, 512);
        const double f0 = dominantFrequency (ot.L, sr, (size_t) (1.0 * sr), (size_t) (2.0 * sr), 300, 600);
        CHECK (std::abs (f0 / 440.0 - 1.0) < 0.01, "chorus keeps the pitch centre (440 Hz)", "%.2f Hz", f0);

        // all stages combined on mono noise: still wide and not hotter than +3 dB
        Motion all; all.prepare (sr, 512); all.setParams (depths (0.6f, 0.4f, 0.5f, 1, 0.3f)); all.reset();
        Stereo oa = run (all, wn, wn, sr, 512);
        const double ca = correlation (oa.L, oa.R, from);
        const double la = db (std::sqrt (0.5 * (rms (oa.L, from) * rms (oa.L, from) + rms (oa.R, from) * rms (oa.R, from))) / rms (wn, from));
        CHECK (ca < 0.9 && la < 3.0, "all stages: wide and level-safe", "corr %.3f, level %.2f dB", ca, la);
    }

    // ------------------------------------------------------------------ 7. smoothing: abrupt automation never clicks
    {
        const size_t n = (size_t) (12.0 * sr);
        const Vec x = sine (sr, 110, 12.0, 0.5f);
        auto clickRun = [&] (bool abrupt, unsigned seed)
        {
            Motion m; m.prepare (sr, 512); m.setParams (depths (0.5f, 0.5f, 0.5f, 0.5f)); m.reset();
            Stereo o { x, x };
            std::mt19937 rng (seed);
            std::uniform_real_distribution<float> u01 (0, 1);
            const float rates[] = { 0.25f, 0.5f, 1.0f, 2.0f, 4.0f };   // 1/16 note .. 1 bar
            size_t nextChange = (size_t) (0.1 * sr);
            double beat = 0;
            for (size_t i = 0; i < n; i += 256)
            {
                if (abrupt && i >= nextChange)
                {
                    auto pick = [&] { const float r = u01 (rng); return r < 0.35f ? 0.0f : (r < 0.7f ? 1.0f : u01 (rng)); };
                    m.setParams (depths (pick(), pick(), pick(), pick(), u01 (rng) < 0.5f ? 0.0f : 1.0f,
                                         rates[rng() % 5], 60.0f + 130.0f * u01 (rng), u01 (rng)));
                    if (u01 (rng) < 0.3f) beat = 64.0 * u01 (rng);      // loop / locate jump
                    nextChange = i + (size_t) ((0.05 + 0.1 * u01 (rng)) * sr);
                }
                m.setTransportBeats (beat);
                beat += 256.0 * 2.0 / sr;
                m.process (o.L.data() + i, o.R.data() + i, (int) std::min<size_t> (256, n - i));
            }
            return std::max (hfPeak (o.L, sr, 6000, (size_t) (0.05 * sr)), hfPeak (o.R, sr, 6000, (size_t) (0.05 * sr)));
        };
        const double hfAbrupt = std::max (clickRun (true, 1), clickRun (true, 2));
        // reference: what a real click looks like - a 1 % gain step on the same tone
        Vec stepRef = x;
        const size_t atPeak = (size_t) ((6.0 + 0.25 / 110.0) * sr);   // step where the tone is at its crest
        for (size_t i = atPeak; i < n; ++i) stepRef[i] *= 0.99f;
        const double hfStep = hfPeak (stepRef, sr, 6000, (size_t) (0.05 * sr));
        CHECK (hfAbrupt < 0.25 * hfStep, "abrupt automation + transport jumps: no clicks", "HF peak %.2e (a 1%% gain step gives %.2e)", hfAbrupt, hfStep);
    }

    // ------------------------------------------------------------------ 8. random automation, all sample rates
    for (double rate : { 44100.0, 48000.0, 96000.0, 192000.0 })
    {
        Motion m; m.prepare (rate, 1024);
        std::mt19937 rng ((unsigned) rate);
        std::uniform_real_distribution<float> u01 (0, 1);
        const size_t n = (size_t) (6.0 * rate);
        Vec L = noise (rate, 6.0, 0.35f, 41), R = noise (rate, 6.0, 0.35f, 42);
        for (size_t i = 0; i < n; ++i)
        {
            L[i] = charm::clampf (L[i], -1, 1); R[i] = charm::clampf (R[i], -1, 1);
            if ((i / (size_t) (0.3 * rate)) % 4 == 3) { L[i] = (i % 97) < 48 ? 1.0f : -1.0f; R[i] = -L[i]; }   // full-scale bursts
        }
        double beat = 0;
        bool ok = true;
        double pk = 0;
        for (size_t i = 0; i < n;)
        {
            const int len = (int) std::min<size_t> (1 + rng() % 1024, n - i);
            Motion::Params p;
            p.bpm = 20 + 380 * u01 (rng); p.rateBeats = 1.0f / 16.0f + 32 * u01 (rng) * u01 (rng);
            p.pan = u01 (rng); p.tremolo = u01 (rng); p.filter = u01 (rng); p.chorus = u01 (rng);
            p.shape = u01 (rng); p.phase = 2 * u01 (rng) - 0.5f;
            m.setParams (p);
            if (rng() % 3) m.setTransportBeats (beat);
            beat += (rng() % 10 == 0) ? -8.0 * u01 (rng) : len * 2.0 / rate;
            m.process (L.data() + i, R.data() + i, len);
            for (int k = 0; k < len; ++k)
            {
                ok = ok && std::isfinite (L[i + (size_t) k]) && std::isfinite (R[i + (size_t) k]);
                pk = std::max ({ pk, (double) std::abs (L[i + (size_t) k]), (double) std::abs (R[i + (size_t) k]) });
            }
            i += (size_t) len;
        }
        // NaN / inf parameters must be ignored
        Motion::Params bad; bad.bpm = NAN; bad.rateBeats = INFINITY; bad.pan = NAN; bad.filter = -INFINITY; bad.phase = NAN;
        m.setParams (bad);
        Vec z1 = noise (rate, 0.2, 0.3f, 5), z2 = z1;
        m.process (z1.data(), z2.data(), (int) z1.size());
        ok = ok && finite (z1) && finite (z2);
        char what[96];
        std::snprintf (what, sizeof (what), "random automation @ %.1f kHz: finite, bounded", rate / 1000.0);
        CHECK (ok && pk < 4.0, what, "peak %.3f (input peak 1.0)", pk);
    }

    // ------------------------------------------------------------------ 9. reset()
    {
        Motion m; m.prepare (sr, 512);
        m.setParams (depths (1, 1, 1, 1, 0.5f));
        Stereo a { noise (sr, 1.0, 0.5f, 8), noise (sr, 1.0, 0.5f, 9) };
        m.process (a.L.data(), a.R.data(), (int) a.L.size());
        m.reset();
        Stereo z { Vec ((size_t) sr, 0.0f), Vec ((size_t) sr, 0.0f) };
        m.process (z.L.data(), z.R.data(), (int) z.L.size());
        CHECK (peak (z.L) == 0.0 && peak (z.R) == 0.0, "reset() clears delay/filter state (silence in -> silence out)", "");

        Motion fresh; fresh.prepare (sr, 512); fresh.setParams (depths (1, 1, 1, 1, 0.5f)); fresh.reset();
        m.reset();
        const Vec in1 = noise (sr, 1.0, 0.3f, 10), in2 = noise (sr, 1.0, 0.3f, 13);
        Stereo r1 = run (m, in1, in2, sr, 333), r2 = run (fresh, in1, in2, sr, 333);
        CHECK (bitExact (r1.L, r2.L) && bitExact (r1.R, r2.R), "reset() -> identical to a freshly prepared instance", "");
    }

    // ------------------------------------------------------------------ 9b. denormals: a silent tail costs no more than audio
    {
        Motion m; m.prepare (sr, 512); m.setParams (depths (1, 1, 1, 1, 0.5f)); m.reset();
        const Vec nL = noise (sr, 1.0, 0.3f, 3), nR = noise (sr, 1.0, 0.3f, 4);
        const double tSig = timeIt ([&] { run (m, nL, nR, sr, 512); });
        const Vec z ((size_t) (10.0 * sr), 0.0f);
        const double tSil = timeIt ([&] { run (m, z, z, sr, 512); }) / 10.0;
        CHECK (tSil < 3.0 * tSig, "silent tail after audio: no denormal slowdown", "%.2f ms/s silence vs %.2f ms/s audio", 1e3 * tSil, 1e3 * tSig);
    }

    // ------------------------------------------------------------------ 10. CPU
    {
        Motion m; m.prepare (sr, 512); m.setParams (depths (1, 1, 1, 1, 0.5f, 0.5f)); m.reset();
        const double seconds = 20.0;
        Vec L = noise (sr, seconds, 0.3f, 1), R = noise (sr, seconds, 0.3f, 2);
        const double t = timeIt ([&] {
            for (size_t i = 0; i + 512 <= L.size(); i += 512) { m.setParams (depths (1, 1, 1, 1, 0.5f, 0.5f)); m.process (L.data() + i, R.data() + i, 512); }
        });
        const double pct = 100.0 * t / seconds;
        CHECK (pct < 0.5 * testkit::cpuGateScale() && finite (L), "CPU, all stages on, stereo 48 kHz", "%.3f %% of one core", pct);

        Motion idle; idle.prepare (sr, 512);
        Vec L2 = noise (sr, seconds, 0.3f, 1), R2 = noise (sr, seconds, 0.3f, 2);
        const double t2 = timeIt ([&] { for (size_t i = 0; i + 512 <= L2.size(); i += 512) idle.process (L2.data() + i, R2.data() + i, 512); });
        std::printf ("  [info] idle (all depths 0): %.3f %% of one core\n", 100.0 * t2 / seconds);
    }

    return summary();
}
