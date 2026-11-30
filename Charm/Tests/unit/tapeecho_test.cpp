// Unit tests for charm::TapeEcho (DESIGN.md section 2).
// Build: g++ -std=c++17 -O2 -Wall -Wextra -Wshadow -I Source/dsp -I Tests/unit Tests/unit/tapeecho_test.cpp

#include "TapeEcho.h"
#include "TestKit.h"

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <limits>
#include <new>
#include <random>

// ------------------------------------------------------------------ allocation counter (real-time check)
static std::atomic<long> gAllocs { 0 };
static std::atomic<bool> gCountAllocs { false };
#if defined(__GNUC__)
 #define CHARM_TEST_NOINLINE __attribute__ ((noinline))
#else
 #define CHARM_TEST_NOINLINE
#endif
CHARM_TEST_NOINLINE void* operator new (std::size_t n)
{
    if (gCountAllocs.load (std::memory_order_relaxed)) gAllocs.fetch_add (1, std::memory_order_relaxed);
    if (void* p = std::malloc (n ? n : 1)) return p;
    throw std::bad_alloc();
}
CHARM_TEST_NOINLINE void* operator new[] (std::size_t n) { return operator new (n); }
CHARM_TEST_NOINLINE void operator delete (void* p) noexcept { std::free (p); }
CHARM_TEST_NOINLINE void operator delete[] (void* p) noexcept { std::free (p); }
CHARM_TEST_NOINLINE void operator delete (void* p, std::size_t) noexcept { std::free (p); }
CHARM_TEST_NOINLINE void operator delete[] (void* p, std::size_t) noexcept { std::free (p); }

using namespace testkit;
using charm::TapeEcho;
using P = TapeEcho::Params;

namespace
{
struct Out { Vec L, R; };

Out run (TapeEcho& fx, const Vec& inL, const Vec& inR, int block = 256)
{
    Out o { Vec (inL.size(), 0.0f), Vec (inR.size(), 0.0f) };
    for (size_t i = 0; i < inL.size(); i += (size_t) block)
    {
        const int n = (int) std::min ((size_t) block, inL.size() - i);
        fx.process (inL.data() + i, inR.data() + i, o.L.data() + i, o.R.data() + i, n);
    }
    return o;
}

/** Transparent loop: filters wide open, no age, no wow, no diffusion. */
P clean()
{
    P p;
    p.wow = 0; p.age = 0; p.lowCut = 20; p.highCut = 20000; p.diffusion = 0; p.pingPong = 0; p.width = 1;
    return p;
}

Vec hannBurst (double sr, double hz, double dur, float amp, size_t total, size_t at = 0)
{
    Vec v (total, 0.0f);
    const size_t n = (size_t) (dur * sr);
    for (size_t i = 0; i < n && at + i < total; ++i)
    {
        const double w = 0.5 - 0.5 * std::cos (2.0 * kPi * (double) i / (double) n);
        v[at + i] = (float) (amp * w * std::sin (2.0 * kPi * hz * (double) i / sr));
    }
    return v;
}

size_t argmaxAbs (const Vec& v, size_t a, size_t b)
{
    b = std::min (b, v.size());
    size_t best = a;
    float bv = -1.0f;
    for (size_t i = a; i < b; ++i)
        if (std::abs (v[i]) > bv) { bv = std::abs (v[i]); best = i; }
    return best;
}

double maxAbs (const Vec& v, size_t a, size_t b)
{
    b = std::min (b, v.size());
    double m = 0;
    for (size_t i = a; i < b; ++i) m = std::max (m, (double) std::abs (v[i]));
    return m;
}

double maxStep (const Vec& v, size_t a, size_t b)
{
    b = std::min (b, v.size());
    double m = 0;
    for (size_t i = std::max<size_t> (a, 1); i < b; ++i) m = std::max (m, (double) std::abs (v[i] - v[i - 1]));
    return m;
}

double maxDiff (const Vec& a, const Vec& b)
{
    double m = 0;
    for (size_t i = 0; i < std::min (a.size(), b.size()); ++i) m = std::max (m, (double) std::abs (a[i] - b[i]));
    return m;
}

/** Upward zero-crossing instants (fractional samples) in [a, b). */
std::vector<double> upCrossings (const Vec& v, size_t a, size_t b)
{
    std::vector<double> t;
    b = std::min (b, v.size());
    for (size_t i = std::max<size_t> (a, 1); i < b; ++i)
        if (v[i - 1] < 0.0f && v[i] >= 0.0f)
            t.push_back ((double) (i - 1) + (double) v[i - 1] / ((double) v[i - 1] - (double) v[i]));
    return t;
}

/** 4th-order Butterworth high-pass: what remains above `hz` (clicks, zipper, hiss). */
Vec hpResidual (const Vec& v, float sr, float hz)
{
    charm::Biquad a, b;
    a.set (charm::Biquad::Type::highpass, hz, 0.5412f, 0.0f, sr);
    b.set (charm::Biquad::Type::highpass, hz, 1.3066f, 0.0f, sr);
    Vec o (v.size());
    for (size_t i = 0; i < v.size(); ++i) o[i] = b.process (a.process (v[i]));
    return o;
}

double energy (const Vec& v, size_t a, size_t b)
{
    b = std::min (b, v.size());
    double e = 0;
    for (size_t i = a; i < b; ++i) e += (double) v[i] * v[i];
    return e;
}

/** Energy centroid and RMS duration (samples) of v[a, b). */
void centroid (const Vec& v, size_t a, size_t b, double& c, double& spread)
{
    double e = 0, m1 = 0, m2 = 0;
    for (size_t i = a; i < std::min (b, v.size()); ++i)
    {
        const double w = (double) v[i] * v[i];
        e += w; m1 += w * (double) i; m2 += w * (double) i * (double) i;
    }
    c = e > 0 ? m1 / e : 0;
    spread = e > 0 ? std::sqrt (std::max (0.0, m2 / e - c * c)) : 0;
}

const double kRates[] = { 44100.0, 48000.0, 96000.0, 192000.0 };

// ------------------------------------------------------------------------------------------------ tests

void testFirstEchoTiming()
{
    std::printf ("\nFirst echo arrives at exactly `time` (impulse, wow 0)\n");
    struct Case { float tL, tR; bool cleanLoop; };
    const Case cases[] = { { 0.375f, 0.5f, false }, { 0.01f, 2.0f, false }, { 0.3333f, 0.1234f, true },
                           { 0.25f, 0.75f, true }, { 0.0517f, 1.3711f, false } };
    for (double sr : kRates)
    {
        double worst = 0, leak = 0;
        for (const auto& c : cases)
        {
            TapeEcho fx;
            fx.prepare (sr, 512);
            P p = c.cleanLoop ? clean() : P();
            p.wow = 0; p.timeL = c.tL; p.timeR = c.tR;
            fx.setParams (p);
            const size_t len = (size_t) (std::max (c.tL, c.tR) * sr * 1.6) + 64;
            Vec in (len, 0.0f);
            in[0] = 1.0f;
            const Out o = run (fx, in, in, 512);
            const double T[2] = { c.tL * sr, c.tR * sr };
            const Vec* y[2] = { &o.L, &o.R };
            for (int ch = 0; ch < 2; ++ch)
            {
                const size_t idx = argmaxAbs (*y[ch], (size_t) (0.5 * T[ch]), (size_t) (1.5 * T[ch]));
                worst = std::max (worst, std::abs ((double) idx - T[ch]));
                leak = std::max (leak, maxAbs (*y[ch], 0, (size_t) T[ch] - 2));
            }
        }
        check (worst <= 1.0, "first echo peak within +-1 sample of time", "sr %6.0f: worst error %.2f samples", sr, worst);
        check (leak < 1.0e-6, "nothing before the first echo (wet only)", "sr %6.0f: max %.2e", sr, leak);
    }
}

void testRepeatDecay()
{
    std::printf ("\nDecay per repeat follows feedback (1 kHz burst, age 0, filters wide open)\n");
    for (double sr : { 48000.0, 192000.0 })
    {
        for (float fb : { 0.25f, 0.5f, 0.8f })
        {
            TapeEcho fx;
            fx.prepare (sr, 512);
            P p = clean();
            p.feedback = fb; p.timeL = p.timeR = 0.25f;
            fx.setParams (p);
            const size_t T = (size_t) (0.25 * sr), W = (size_t) (0.03 * sr);
            const Vec in = hannBurst (sr, 1000.0, 0.03, 0.25f, T * 8);
            const Out o = run (fx, in, in);
            const double a0 = toneAmplitude (in, sr, 1000.0, 0, W);
            double amp[7] = {};
            for (int k = 1; k <= 6; ++k) amp[k] = toneAmplitude (o.L, sr, 1000.0, (size_t) k * T, (size_t) k * T + W);
            const double expect = db (fb);
            double worst = 0;
            for (int k = 1; k < 6; ++k) worst = std::max (worst, std::abs (db (amp[k + 1] / amp[k]) - expect));
            check (worst <= 1.0, "repeat-to-repeat decay == 20 log10(feedback) +-1 dB",
                   "sr %6.0f fb %.2f: expect %.2f dB, worst dev %.3f dB (rep1->2 %.2f dB)", sr, fb, expect, worst, db (amp[2] / amp[1]));
            if (fb == 0.5f)
                check (std::abs (db (amp[1] / a0)) < 0.25, "first echo at unity gain", "sr %6.0f: %.3f dB", sr, db (amp[1] / a0));
        }
    }
    {
        // Musical defaults (lowCut 120, highCut 6000, age 0.3, wow 0.2): still ~ -8 dB/repeat at feedback 0.4
        const double sr = 48000.0;
        TapeEcho fx;
        fx.prepare (sr, 512);
        P p;
        p.timeL = p.timeR = 0.25f;
        fx.setParams (p);
        const size_t T = (size_t) (0.25 * sr), W = (size_t) (0.03 * sr);
        const Vec in = hannBurst (sr, 1000.0, 0.03, 0.25f, T * 6);
        const Out o = run (fx, in, in);
        double worst = 0;
        for (int k = 1; k < 4; ++k)
        {
            const double r = db (toneAmplitude (o.L, sr, 1000.0, (k + 1) * T, (k + 1) * T + W) / toneAmplitude (o.L, sr, 1000.0, k * T, k * T + W));
            worst = std::max (worst, std::abs (r - db (0.4)));
        }
        check (worst <= 1.0, "defaults: decay at 1 kHz == 20 log10(0.4) +-1 dB", "worst dev %.3f dB", worst);
    }
}

void testPingPong()
{
    std::printf ("\nPing-pong at 1 alternates channels\n");
    const double sr = 48000.0;
    const size_t W = (size_t) (0.03 * sr);
    {
        TapeEcho fx;
        fx.prepare (sr, 512);
        P p = clean();
        p.feedback = 0.5f; p.pingPong = 1; p.timeL = p.timeR = 0.25f;
        fx.setParams (p);
        const size_t T = (size_t) (0.25 * sr);
        const Vec in = hannBurst (sr, 1000.0, 0.03, 0.25f, T * 7);
        const Out o = run (fx, in, in);
        double worstIso = -1000, worstDecay = 0, prev = 0;
        for (int k = 1; k <= 6; ++k)
        {
            const double l = toneAmplitude (o.L, sr, 1000.0, k * T, k * T + W), r = toneAmplitude (o.R, sr, 1000.0, k * T, k * T + W);
            const double act = (k % 2) ? l : r, ina = (k % 2) ? r : l;
            worstIso = std::max (worstIso, db (ina / act));
            if (k > 1) worstDecay = std::max (worstDecay, std::abs (db (act / prev) - db (0.5)));
            prev = act;
        }
        check (worstIso < -60.0, "centred source bounces L, R, L, R ...", "worst inactive/active %.1f dB", worstIso);
        check (worstDecay < 1.0, "ping-pong keeps the per-repeat decay", "worst dev %.3f dB", worstDecay);
    }
    {
        // unequal times: L at tL, R at tL+tR, L at 2tL+tR, R at 2tL+2tR ...
        TapeEcho fx;
        fx.prepare (sr, 512);
        P p = clean();
        p.feedback = 0.6f; p.pingPong = 1; p.timeL = 0.2f; p.timeR = 0.3f;
        fx.setParams (p);
        const Vec in = hannBurst (sr, 1000.0, 0.03, 0.25f, (size_t) (2.0 * sr));
        const Out o = run (fx, in, in);
        const double at[] = { 0.2, 0.5, 0.7, 1.0, 1.2, 1.5 };
        double worstIso = -1000;
        for (int k = 0; k < 6; ++k)
        {
            const size_t s = (size_t) (at[k] * sr);
            const double l = toneAmplitude (o.L, sr, 1000.0, s, s + W), r = toneAmplitude (o.R, sr, 1000.0, s, s + W);
            worstIso = std::max (worstIso, (k % 2 == 0) ? db (r / l) : db (l / r));
        }
        check (worstIso < -60.0, "unequal times: L tL, R tL+tR, L 2tL+tR ...", "worst inactive/active %.1f dB", worstIso);
    }
    {
        TapeEcho fx;
        fx.prepare (sr, 512);
        P p = clean();
        p.feedback = 0.5f; p.pingPong = 0; p.timeL = p.timeR = 0.25f;
        fx.setParams (p);
        const size_t T = (size_t) (0.25 * sr);
        const Vec in = hannBurst (sr, 1000.0, 0.03, 0.25f, T * 5);
        const Out o = run (fx, in, in);
        double worst = 0;
        for (int k = 1; k <= 4; ++k)
            worst = std::max (worst, std::abs (db (toneAmplitude (o.L, sr, 1000.0, k * T, k * T + W) / toneAmplitude (o.R, sr, 1000.0, k * T, k * T + W))));
        check (worst < 0.01, "ping-pong 0: both channels repeat together", "worst L/R %.4f dB", worst);
    }
}

struct GlideResult { double maxStepRatio, minF, maxF, worstPeriodJump, settle, finalF; };

GlideResult glide (double sr, float from, float to)
{
    TapeEcho fx;
    fx.prepare (sr, 512);
    P p = clean();
    p.feedback = 0; p.timeL = p.timeR = from;
    fx.setParams (p);
    const double f0 = 440.0, A = 0.5;
    const Vec in = sine (sr, f0, 5.0, (float) A);
    Out o { Vec (in.size()), Vec (in.size()) };
    const size_t change = (size_t) (1.0 * sr);
    bool changed = false;
    for (size_t i = 0; i < in.size(); i += 256)
    {
        if (! changed && i >= change) { p.timeL = p.timeR = to; fx.setParams (p); changed = true; }
        const int n = (int) std::min ((size_t) 256, in.size() - i);
        fx.process (in.data() + i, in.data() + i, o.L.data() + i, o.R.data() + i, n);
    }
    GlideResult r {};
    const double ideal = A * 2.0 * kPi * f0 / sr;
    r.maxStepRatio = maxStep (o.L, (size_t) ((from + 0.02) * sr), o.L.size()) / ideal;
    const auto z = upCrossings (o.L, (size_t) ((from + 0.05) * sr), o.L.size());
    r.minF = 1e9; r.maxF = 0; r.worstPeriodJump = 0; r.settle = 0;
    double sumF = 0; int nF = 0;
    for (size_t k = 2; k < z.size(); ++k)
    {
        const double per = z[k] - z[k - 1], prevPer = z[k - 1] - z[k - 2];
        const double f = sr / per;
        r.minF = std::min (r.minF, f); r.maxF = std::max (r.maxF, f);
        r.worstPeriodJump = std::max (r.worstPeriodJump, std::abs (per / prevPer - 1.0));
        if (std::abs (f / f0 - 1.0) > 0.001 && z[k] > (double) change) r.settle = z[k] / sr - 1.0;
        if (z[k] > 4.0 * sr) { sumF += f; ++nF; }
    }
    r.finalF = nF ? sumF / nF : 0;
    return r;
}

void testGlide()
{
    std::printf ("\nTime changes glide like tape (440 Hz sine, no clicks, smooth pitch bend)\n");
    const double sr = 48000.0;
    {
        const auto r = glide (sr, 0.3f, 0.45f);
        check (r.maxStepRatio < 1.05, "longer time: max step <= sine slope (pitch bends down)", "max step %.3f x ideal", r.maxStepRatio);
        check (r.minF < 0.8 * 440 && r.minF > 0.55 * 440, "audible tape bend down, bounded", "min %.1f Hz", r.minF);
        check (r.maxF < 440.5, "no overshoot above the source pitch", "max %.2f Hz", r.maxF);
        check (r.worstPeriodJump < 0.04, "smooth glide: period changes < 4 % per cycle", "worst %.2f %%", 100 * r.worstPeriodJump);
        check (r.settle < 1.5 && std::abs (r.finalF / 440.0 - 1.0) < 2e-4, "settles to the source pitch within 1.5 s",
               "settled after %.2f s, final %.3f Hz", r.settle, r.finalF);
    }
    {
        const auto r = glide (sr, 0.45f, 0.3f);
        check (r.maxStepRatio < 1.5, "shorter time: max step <= 1.5 x sine slope (bend up <= 1.4x)", "max step %.3f x ideal", r.maxStepRatio);
        check (r.maxF > 1.2 * 440 && r.maxF < 1.42 * 440, "audible tape bend up, bounded", "max %.1f Hz", r.maxF);
        check (r.minF > 439.5, "no undershoot below the source pitch", "min %.2f Hz", r.minF);
        check (r.worstPeriodJump < 0.04, "smooth glide: period changes < 4 % per cycle", "worst %.2f %%", 100 * r.worstPeriodJump);
        check (r.settle < 1.5, "settles within 1.5 s", "settled after %.2f s", r.settle);
    }
    {
        // after a glide the echo lands exactly on the new time
        TapeEcho fx;
        fx.prepare (sr, 512);
        P p = clean();
        p.timeL = 0.3f; p.timeR = 0.7f;
        fx.setParams (p);
        Vec z ((size_t) sr, 0.0f);
        run (fx, z, z);
        p.timeL = 0.45f; p.timeR = 0.2f;
        fx.setParams (p);
        Vec z3 ((size_t) (3 * sr), 0.0f);
        run (fx, z3, z3);
        Vec in ((size_t) sr, 0.0f);
        in[0] = 1.0f;
        const Out o = run (fx, in, in);
        const long iL = (long) argmaxAbs (o.L, 0, o.L.size()), iR = (long) argmaxAbs (o.R, 0, (size_t) (0.3 * sr));
        check (std::labs (iL - (long) (0.45 * sr)) <= 1 && std::labs (iR - (long) (0.2 * sr)) <= 1,
               "after the glide the echo lands on the new time", "L %ld (exp %ld), R %ld (exp %ld)", iL, (long) (0.45 * sr), iR, (long) (0.2 * sr));
    }
}

void testRunaway()
{
    std::printf ("\nFeedback 1.05 for 20 s: bounded (< +6 dBFS), finite, still singing\n");
    struct Cfg { const char* name; P p; };
    std::vector<Cfg> cfgs;
    { P p = clean(); p.feedback = 1.05f; cfgs.push_back ({ "clean loop", p }); }
    { P p; p.feedback = 1.05f; cfgs.push_back ({ "defaults", p }); }
    { P p; p.feedback = 1.05f; p.age = 1; p.diffusion = 1; p.pingPong = 1; p.wow = 1; p.lowCut = 20; p.highCut = 20000; cfgs.push_back ({ "age/diff/pp/wow 1", p }); }
    { P p; p.feedback = 1.05f; p.pingPong = 0.5f; p.diffusion = 0.5f; p.timeL = 0.01f; p.timeR = 0.013f; cfgs.push_back ({ "10 ms, pp 0.5, diff 0.5", p }); }
    for (double sr : { 48000.0, 192000.0 })
    {
        for (const auto& c : cfgs)
        {
            TapeEcho fx;
            fx.prepare (sr, 512);
            fx.setParams (c.p);
            const size_t len = (size_t) (20.0 * sr);
            Vec inL = noise (sr, 20.0, 0.3f, 3), inR = noise (sr, 20.0, 0.3f, 4);
            for (size_t i = (size_t) (0.3 * sr); i < len; ++i) inL[i] = inR[i] = 0.0f;
            const Out o = run (fx, inL, inR, 512);
            const double pk = std::max (peak (o.L), peak (o.R));
            const double tail = rms (o.L, len - (size_t) (2 * sr), len);
            check (finite (o.L) && finite (o.R) && pk < 2.0, "bounded and finite", "sr %6.0f %-24s peak %+.2f dBFS", sr, c.name, db (pk));
            check (tail > 0.0316, "self-oscillation sustains (sings)", "sr %6.0f %-24s last 2 s %.1f dBFS RMS", sr, c.name, db (tail));
        }
        {
            // hot continuous input on top of runaway feedback
            TapeEcho fx;
            fx.prepare (sr, 512);
            P p; p.feedback = 1.05f; p.age = 0; p.lowCut = 20; p.highCut = 20000;
            fx.setParams (p);
            Vec inL = noise (sr, 20.0, 0.7f, 5), inR = noise (sr, 20.0, 0.7f, 6);
            for (auto* v : { &inL, &inR }) for (auto& x : *v) x = charm::clampf (x, -1.0f, 1.0f);
            const Out o = run (fx, inL, inR, 512);
            const double pk = std::max (peak (o.L), peak (o.R));
            check (finite (o.L) && finite (o.R) && pk < 2.0, "hot 0 dBFS input + feedback 1.05 bounded", "sr %6.0f peak %+.2f dBFS", sr, db (pk));
        }
    }
}

P randomParams (std::mt19937& rng, bool allowNonFinite)
{
    testkit::UniformReal<float> u (0.0f, 1.0f);
    const auto pickV = [&] (float lo, float hi) {
        const float r = u (rng);
        if (r < 0.12f) return lo;
        if (r < 0.24f) return hi;
        return lo + (hi - lo) * u (rng);
    };
    P p;
    p.timeL = pickV (0.01f, 2.0f); p.timeR = pickV (0.01f, 2.0f);
    p.feedback = pickV (0.0f, 1.05f); p.pingPong = pickV (0, 1);
    p.lowCut = 20.0f * std::pow (100.0f, pickV (0, 1)); p.highCut = 500.0f * std::pow (40.0f, pickV (0, 1));
    p.age = pickV (0, 1); p.wow = pickV (0, 1); p.diffusion = pickV (0, 1); p.width = pickV (0, 1);
    if (allowNonFinite && u (rng) < 0.05f)
    {
        p.feedback = std::numeric_limits<float>::quiet_NaN();
        p.timeL = std::numeric_limits<float>::infinity();
        p.highCut = -std::numeric_limits<float>::infinity();
    }
    return p;
}

void testRandomAutomation()
{
    std::printf ("\nRandom parameter automation, random block sizes (10 s)\n");
    for (double sr : kRates)
    {
        std::mt19937 rng ((unsigned) sr);
        TapeEcho fx;
        fx.prepare (sr, 512);
        const size_t len = (size_t) (10.0 * sr);
        Vec inL = noise (sr, 10.0, 0.2f, 11), inR = noise (sr, 10.0, 0.2f, 12);
        for (size_t i = 0; i < len; ++i)
        {
            const double t = (double) i / sr;
            const float burst = (std::fmod (t, 1.3) < 0.4) ? 0.7f * (float) std::sin (2.0 * kPi * 220.0 * t) : 0.0f;
            inL[i] += burst; inR[i] += 0.5f * burst;
            if (i % (size_t) (0.77 * sr) == 0) inL[i] = inR[i] = 1.0f;
        }
        inL[len / 3] = std::numeric_limits<float>::quiet_NaN();
        inR[len / 2] = std::numeric_limits<float>::infinity();
        Out o { Vec (len), Vec (len) };
        testkit::UniformInt<int> blk (1, 512), seg (1, 10);
        size_t i = 0, nextChange = 0;
        while (i < len)
        {
            if (i >= nextChange)
            {
                fx.setParams (randomParams (rng, true));
                nextChange = i + (size_t) (seg (rng) * 0.02 * sr);
            }
            const int n = (int) std::min ((size_t) blk (rng), len - i);
            fx.process (inL.data() + i, inR.data() + i, o.L.data() + i, o.R.data() + i, n);
            i += (size_t) n;
        }
        const double pk = std::max (peak (o.L), peak (o.R));
        check (finite (o.L) && finite (o.R), "finite under automation (incl. NaN/Inf input + params)", "sr %6.0f", sr);
        check (pk < 2.0, "bounded under automation", "sr %6.0f: peak %+.2f dBFS", sr, db (pk));
        check (rms (o.L, len - (size_t) sr, len) > 1e-4, "still producing echoes after NaN/Inf", "sr %6.0f: last 1 s %.1f dBFS", sr, db (rms (o.L, len - (size_t) sr, len)));
    }
}

void testSmoothing()
{
    std::printf ("\nParameter smoothing: automating everything on a sine causes no clicks or zipper noise\n");
    for (double sr : { 48000.0, 96000.0 })
    {
        std::mt19937 rng (77);
        testkit::UniformReal<float> u (0.0f, 1.0f);
        TapeEcho fx;
        fx.prepare (sr, 512);
        const double f0 = 220.0;
        const Vec in = sine (sr, f0, 12.0, 0.1f);
        Out o { Vec (in.size()), Vec (in.size()) };
        const size_t seg = (size_t) (0.1 * sr);
        for (size_t i = 0; i < in.size(); i += seg)
        {
            P p;
            p.timeL = 0.05f + 0.95f * u (rng); p.timeR = 0.05f + 0.95f * u (rng);
            p.feedback = 0.85f * u (rng); p.pingPong = u (rng);
            p.lowCut = 20.0f * std::pow (40.0f, u (rng)); p.highCut = 1000.0f * std::pow (20.0f, u (rng));
            p.age = u (rng); p.wow = u (rng); p.diffusion = u (rng); p.width = u (rng);
            fx.setParams (p);
            for (size_t j = i; j < std::min (i + seg, in.size()); j += 128)
            {
                const int n = (int) std::min ((size_t) 128, std::min (i + seg, in.size()) - j);
                fx.process (in.data() + j, in.data() + j, o.L.data() + j, o.R.data() + j, n);
            }
        }
        const size_t a = (size_t) (1.1 * sr);
        double pk = 0, step = 0, hf = 0;
        for (const Vec* y : { &o.L, &o.R })
        {
            pk = std::max (pk, maxAbs (*y, a, y->size()));
            step = std::max (step, maxStep (*y, a, y->size()));
            const Vec r = hpResidual (*y, (float) sr, 8000.0f);
            hf = std::max (hf, maxAbs (r, a, r.size()));
        }
        const double slope = pk * 2.0 * kPi * f0 * 1.4 / sr;   // steepest a 1.4x pitch-bent sine of this peak can be
        check (step < 2.0 * slope, "max sample step bounded by the bent-sine slope", "sr %6.0f: %.2f x (peak %.3f)", sr, step / slope, pk);
        check (hf < 0.003 * pk, "no HF clicks/zipper (> 8 kHz residual < -50 dB re peak)", "sr %6.0f: %.1f dB", sr, db (hf / pk));
    }
    {
        // Short echoes glide with the diffusion split shrunk to 45 % of the echo time (SumM follows the gliding
        // delay): it must move per sample, not in 16-sample steps that jump the feedback tap through the loop.
        // 20 <-> 55 ms every 0.3 s with feedback 0.8 (the random walk above rarely goes below 61 ms).
        const double sr = 48000.0, f0 = 220.0;
        double worst = -300.0;
        for (float diff : { 0.0f, 0.5f, 1.0f })
        {
            TapeEcho fx;
            fx.prepare (sr, 128);
            const Vec in = sine (sr, f0, 6.0, 0.1f);
            Out o { Vec (in.size()), Vec (in.size()) };
            for (size_t i = 0; i < in.size(); i += 128)
            {
                P p = clean();
                p.highCut = 16000.0f;
                p.feedback = 0.8f; p.diffusion = diff;
                p.timeL = p.timeR = ((i / (size_t) (0.3 * sr)) & 1) ? 0.055f : 0.020f;
                fx.setParams (p);
                const int n = (int) std::min ((size_t) 128, in.size() - i);
                fx.process (in.data() + i, in.data() + i, o.L.data() + i, o.R.data() + i, n);
            }
            const size_t a = (size_t) sr;
            const Vec r = hpResidual (o.L, (float) sr, 8000.0f);
            worst = std::max (worst, db (maxAbs (r, a, r.size()) / maxAbs (o.L, a, o.L.size())));
        }
        check (worst < -50.0, "short echoes (20 <-> 55 ms, feedback 0.8) glide without zipper", "> 8 kHz residual %.1f dB re peak (diffusion 0 / 0.5 / 1)", worst);
    }
    {
        // the detector works: a 1 % step in a clean sine is flagged
        const double sr = 48000.0;
        Vec s = sine (sr, 220.0, 1.0, 0.1f);
        for (size_t i = s.size() / 2; i < s.size(); ++i) s[i] += 0.001f;
        const Vec r = hpResidual (s, (float) sr, 8000.0f);
        check (maxAbs (r, 1000, r.size()) > 0.003 * 0.1, "(detector sanity: a 1 % step is caught)", "%.1f dB", db (maxAbs (r, 1000, r.size()) / 0.1));
    }
}

void testReset()
{
    std::printf ("\nreset()\n");
    const double sr = 48000.0;
    P p;
    p.feedback = 0.9f; p.diffusion = 0.5f; p.wow = 0.5f; p.age = 0.6f; p.pingPong = 0.3f;
    const Vec n1 = noise (sr, 2.0, 0.3f, 21), n2 = noise (sr, 2.0, 0.3f, 22), n3 = noise (sr, 2.0, 0.3f, 23);
    TapeEcho a, b;
    a.prepare (sr, 512); a.setParams (p);
    run (a, n1, n3);
    a.reset();
    Vec z ((size_t) (3 * sr), 0.0f);
    const Out silent = run (a, z, z);
    check (peak (silent.L) == 0.0 && peak (silent.R) == 0.0, "after reset, silence in -> exact silence out", "peak %.2e", std::max (peak (silent.L), peak (silent.R)));
    a.reset();
    const Out oa = run (a, n2, n3);
    b.prepare (sr, 512); b.setParams (p);
    const Out ob = run (b, n2, n3);
    check (maxDiff (oa.L, ob.L) == 0.0 && maxDiff (oa.R, ob.R) == 0.0, "reset() == freshly prepared instance (bit-exact)", "max diff %.2e", std::max (maxDiff (oa.L, ob.L), maxDiff (oa.R, ob.R)));

    TapeEcho c, d;
    c.prepare (sr, 512); c.setParams (p);
    d.prepare (sr, 512); d.setParams (p);
    const Out oc = run (c, n2, n3, 1);
    const Out od = run (d, n2, n3, 509);
    check (maxDiff (oc.L, od.L) == 0.0 && maxDiff (oc.R, od.R) == 0.0, "block size does not change the output", "max diff %.2e", maxDiff (oc.L, od.L));

    TapeEcho e;
    e.prepare (sr, 512); e.setParams (p);
    Vec ipL = n2, ipR = n3;
    for (size_t i = 0; i < ipL.size(); i += 256)
    {
        const int n = (int) std::min ((size_t) 256, ipL.size() - i);
        e.process (ipL.data() + i, ipR.data() + i, ipL.data() + i, ipR.data() + i, n);
    }
    const Out ref = run (b = TapeEcho(), n2, n3);   // unprepared instance outputs silence
    check (peak (ref.L) == 0.0, "unprepared instance outputs silence", "");
    TapeEcho f;
    f.prepare (sr, 512); f.setParams (p);
    const Out of = run (f, n2, n3);
    check (maxDiff (ipL, of.L) == 0.0 && maxDiff (ipR, of.R) == 0.0, "in-place processing == out-of-place", "max diff %.2e", maxDiff (ipL, of.L));
}

void testWow()
{
    std::printf ("\nWow & flutter (1 kHz sine, per-cycle frequency deviation)\n");
    const double sr = 48000.0;
    double dev[3] = {};
    const float wows[3] = { 0.0f, 0.2f, 1.0f };
    for (int w = 0; w < 3; ++w)
    {
        TapeEcho fx;
        fx.prepare (sr, 512);
        P p = clean();
        p.feedback = 0; p.timeL = p.timeR = 0.3f; p.wow = wows[w];
        fx.setParams (p);
        const Vec in = sine (sr, 1000.0, 12.0, 0.5f);
        const Out o = run (fx, in, in);
        const auto z = upCrossings (o.L, (size_t) (1.0 * sr), o.L.size());
        for (size_t k = 1; k < z.size(); ++k) dev[w] = std::max (dev[w], std::abs (sr / (z[k] - z[k - 1]) / 1000.0 - 1.0));
    }
    const auto cents = [] (double d) { return 1200.0 * std::log2 (1.0 + d); };
    check (dev[0] < 1e-4, "wow 0: steady pitch", "max dev %.4f %%", 100 * dev[0]);
    check (dev[1] > 2e-4 && dev[1] < 3e-3, "wow 0.2 (default): subtle, alive", "max dev %.3f %% (%.1f cents)", 100 * dev[1], cents (dev[1]));
    check (dev[2] > 3e-3 && dev[2] < 2.5e-2, "wow 1: obvious warble, not seasick", "max dev %.3f %% (%.1f cents)", 100 * dev[2], cents (dev[2]));
}

void testDiffusion()
{
    std::printf ("\nDiffusion: first echo crisp, later repeats smear around the same rhythm\n");
    const double sr = 48000.0;
    const size_t T = (size_t) (0.5 * sr);
    const size_t burstLen = (size_t) (0.004 * sr);
    const Vec nz = noise (sr, 0.004, 0.3f, 9);
    double worstC[2] = {}, spread3[2] = {}, firstDiff = 0, worstE = 0;
    Out o[2];
    for (int d = 0; d < 2; ++d)
    {
        // broadband (4 ms noise burst): a Schroeder allpass preserves timing in the broadband (energy-centroid)
        // sense; a single sine would instead see the comb-like group delay of the allpass at that frequency
        TapeEcho fx;
        fx.prepare (sr, 512);
        P p = clean();
        p.feedback = 0.7f; p.timeL = p.timeR = 0.5f; p.diffusion = (float) d; p.highCut = 8000;
        fx.setParams (p);
        Vec in (7 * T, 0.0f);
        std::copy (nz.begin(), nz.end(), in.begin());
        o[d] = run (fx, in, in);
        for (int k = 2; k <= 6; ++k)
        {
            double c, sp;
            centroid (o[d].L, k * T - (size_t) (0.3 * T), k * T + (size_t) (0.6 * T), c, sp);
            worstC[d] = std::max (worstC[d], std::abs (c - (double) (k * T) - 0.5 * (double) burstLen) / sr * 1000.0);
            if (k == 3) spread3[d] = sp / sr * 1000.0;
        }
    }
    for (size_t i = 0; i < 2 * T - (size_t) (0.04 * sr); ++i) firstDiff = std::max (firstDiff, (double) std::abs (o[0].L[i] - o[1].L[i]));
    check (firstDiff < 1e-6, "first echo identical with diffusion 1", "max diff %.2e", firstDiff);
    check (worstC[0] < 0.3, "diffusion 0: repeats on k*time", "worst centroid error %.3f ms", worstC[0]);
    check (worstC[1] < 4.0, "diffusion 1: repeat centroid stays on k*time (uncompensated: +27 ms/repeat)", "worst centroid error %.3f ms", worstC[1]);
    check (spread3[1] > 8.0 && spread3[0] < 3.0, "diffusion 1 smears repeats (3rd repeat RMS duration)", "%.2f ms vs %.2f ms", spread3[1], spread3[0]);
    {
        // energy neutrality: a 1 kHz burst decays exactly by the feedback per repeat through the allpasses
        TapeEcho fx;
        fx.prepare (sr, 512);
        P p = clean();
        p.feedback = 0.7f; p.timeL = p.timeR = 0.5f; p.diffusion = 1.0f;
        fx.setParams (p);
        const Vec in = hannBurst (sr, 1000.0, 0.02, 0.25f, 7 * T);
        const Out y = run (fx, in, in);
        for (int k = 2; k <= 6; ++k)
        {
            const double e1 = energy (y.L, k * T - (size_t) (0.3 * T), k * T + (size_t) (0.6 * T));
            const double e0 = energy (y.L, (k - 1) * T - (size_t) (0.3 * T), (k - 1) * T + (size_t) (0.6 * T));
            worstE = std::max (worstE, std::abs (10.0 * std::log10 (e1 / e0) - db (0.7)));
        }
        check (worstE < 0.1, "diffusion is energy-neutral (decay still follows feedback)", "worst dev %.3f dB", worstE);
    }
}

void testWidth()
{
    std::printf ("\nWidth (M/S on the outputs)\n");
    const double sr = 48000.0;
    const Vec nL = noise (sr, 3.0, 0.3f, 31), nR = noise (sr, 3.0, 0.3f, 32);
    double sideRms[3] = {}, corr1 = 0;
    const float widths[3] = { 0.0f, 0.5f, 1.0f };
    for (int w = 0; w < 3; ++w)
    {
        TapeEcho fx;
        fx.prepare (sr, 512);
        P p; p.wow = 0; p.width = widths[w];
        fx.setParams (p);
        const Out o = run (fx, nL, nR);
        Vec s (o.L.size());
        double lr = 0, ll = 0, rr = 0;
        for (size_t i = 0; i < s.size(); ++i)
        {
            s[i] = 0.5f * (o.L[i] - o.R[i]);
            lr += (double) o.L[i] * o.R[i]; ll += (double) o.L[i] * o.L[i]; rr += (double) o.R[i] * o.R[i];
        }
        sideRms[w] = rms (s, (size_t) sr, s.size());
        if (w == 2) corr1 = lr / std::sqrt (ll * rr);
    }
    check (sideRms[0] < 1e-7, "width 0 -> mono", "side %.2e", sideRms[0]);
    check (std::abs (sideRms[1] / sideRms[2] - 0.5) < 0.01, "width 0.5 -> half side", "ratio %.4f", sideRms[1] / sideRms[2]);
    check (std::abs (corr1) < 0.3, "width 1: decorrelated stereo echoes", "L/R correlation %.3f", corr1);
}

void testAge()
{
    std::printf ("\nAge: level-preserving saturation, progressive darkening, programme-gated hiss\n");
    const double sr = 48000.0;
    const auto firstEchoTone = [&] (float age, float hz, float amp, float hc, double& h3) {
        TapeEcho fx;
        fx.prepare (sr, 512);
        P p = clean();
        p.feedback = 0; p.age = age; p.highCut = hc; p.timeL = p.timeR = 0.1f;
        fx.setParams (p);
        const Vec in = sine (sr, hz, 1.0, amp);
        const Out o = run (fx, in, in);
        const size_t a = (size_t) (0.3 * sr), b = (size_t) (0.9 * sr);
        const double f1 = toneAmplitude (o.L, sr, hz, a, b);
        h3 = toneAmplitude (o.L, sr, 3 * hz, a, b) / f1;
        return f1 / amp;
    };
    double h3a, h3b, h3c;
    const double g0 = firstEchoTone (0.0f, 500.0f, 0.01f, 20000.0f, h3a), g1 = firstEchoTone (1.0f, 500.0f, 0.01f, 20000.0f, h3b);
    check (std::abs (db (g1 / g0)) < 0.5, "small signals keep their level at age 1 (-40 dBFS, 500 Hz)", "%.3f dB", db (g1 / g0));
    firstEchoTone (0.0f, 200.0f, 0.5f, 20000.0f, h3a);
    firstEchoTone (0.3f, 200.0f, 0.5f, 20000.0f, h3b);
    firstEchoTone (1.0f, 200.0f, 0.5f, 20000.0f, h3c);
    check (h3a < 1e-4, "age 0 is clean (H3 at -6 dBFS)", "%.1f dB", db (h3a));
    check (h3b > 100.0 * h3a && h3c > 4.0 * h3b && h3c > 0.03, "age adds tape saturation (grows with age)", "H3: age 0.3 %.1f dB, age 1 %.1f dB", db (h3b), db (h3c));

    // progressive HF loss: 5 kHz decays faster per repeat at age 1
    double lossPerRep[2] = {};
    for (int ai = 0; ai < 2; ++ai)
    {
        TapeEcho fx;
        fx.prepare (sr, 512);
        P p; p.wow = 0; p.feedback = 0.9f; p.age = ai ? 1.0f : 0.0f; p.timeL = p.timeR = 0.2f;
        fx.setParams (p);
        const size_t T = (size_t) (0.2 * sr), W = (size_t) (0.03 * sr);
        const Vec in = hannBurst (sr, 5000.0, 0.03, 0.05f, T * 5);
        const Out o = run (fx, in, in);
        lossPerRep[ai] = db (toneAmplitude (o.L, sr, 5000.0, 4 * T, 4 * T + W) / toneAmplitude (o.L, sr, 5000.0, T, T + W)) / 3.0 - db (0.9);
    }
    check (lossPerRep[1] < lossPerRep[0] - 3.0, "age darkens every repeat (5 kHz, highCut 6 kHz)", "HF loss/repeat: age 0 %.2f dB, age 1 %.2f dB", lossPerRep[0], lossPerRep[1]);

    {
        TapeEcho fx;
        fx.prepare (sr, 512);
        P p; p.age = 1; p.feedback = 0.7f;
        fx.setParams (p);
        Vec z ((size_t) (2 * sr), 0.0f);
        const Out o = run (fx, z, z);
        check (peak (o.L) == 0.0, "age 1 with silent input: no free-running hiss", "peak %.2e", peak (o.L));
    }
    {
        TapeEcho fx;
        fx.prepare (sr, 512);
        P p = clean(); p.age = 1; p.feedback = 0; p.timeL = p.timeR = 0.1f;
        fx.setParams (p);
        const Vec in = sine (sr, 100.0, 3.0, 0.3f);
        const Out o = run (fx, in, in);
        const Vec r = hpResidual (o.L, (float) sr, 12000.0f);
        const double hiss = rms (r, (size_t) (0.5 * sr), r.size()) * std::sqrt (2.0);   // white: half the power is above 12 kHz
        check (db (hiss) > -90.0 && db (hiss) < -78.0, "tape hiss at age 1 ~ -84 dBFS under programme", "%.1f dBFS", db (hiss));
    }
}

void testDenormals()
{
    std::printf ("\nDenormals: a tail decaying through the denormal range costs no more than active processing\n");
    // Short echoes and moderate feedback: the loop falls by 10.5 dB every 50 ms, i.e. below FLT_MIN
    // (1.2e-38, where an x86 core without FTZ/DAZ slows down 10-100x) about 4 s after the input stops.
    const double sr = 48000.0;
    TapeEcho fx;
    fx.prepare (sr, 512);
    P p; p.feedback = 0.3f; p.diffusion = 0.5f; p.timeL = 0.05f; p.timeR = 0.07f;
    fx.setParams (p);
    Vec z ((size_t) sr, 0.0f);
    Out o;
    std::vector<double> active, tail;
    for (int s = 0; s < 5; ++s)
    {
        const Vec n1 = noise (sr, 1.0, 0.3f, 41 + (unsigned) s);
        active.push_back (timeIt ([&] { o = run (fx, n1, n1, 512); }));
    }
    for (int s = 0; s < 25; ++s)
    {
        const double t = timeIt ([&] { o = run (fx, z, z, 512); });
        if (s >= 5) tail.push_back (t);
    }
    std::sort (active.begin(), active.end());
    std::sort (tail.begin(), tail.end());
    const double a = active[active.size() / 2], t = tail[tail.size() / 2];   // medians: robust to machine load
    check (t < 2.0 * a + 0.001, "no denormal slowdown in the tail", "median active %.2f ms/s, median tail %.2f ms/s", 1000 * a, 1000 * t);
    check (peak (o.L) == 0.0 && peak (o.R) == 0.0, "the tail is flushed to exact silence", "peak %.2e", std::max (peak (o.L), peak (o.R)));
}

void testRealtime()
{
    std::printf ("\nReal-time safety\n");
    const double sr = 48000.0;
    TapeEcho fx;
    fx.prepare (sr, 512);
    std::mt19937 rng (5);
    Vec inL = noise (sr, 2.0, 0.3f, 61), inR = noise (sr, 2.0, 0.3f, 62), oL (inL.size()), oR (inR.size());
    gAllocs = 0;
    gCountAllocs = true;
    for (size_t i = 0; i < inL.size(); i += 512)
    {
        fx.setParams (randomParams (rng, false));
        if (i == inL.size() / 2) fx.reset();
        const int n = (int) std::min ((size_t) 512, inL.size() - i);
        fx.process (inL.data() + i, inR.data() + i, oL.data() + i, oR.data() + i, n);
    }
    gCountAllocs = false;
    check (gAllocs.load() == 0, "setParams/process/reset allocate nothing", "%ld allocations", gAllocs.load());
}

void testCpu()
{
    std::printf ("\nCPU (stereo, 48 kHz, 512-sample blocks)\n");
    const double sr = 48000.0, secs = 5.0;   // best of 7 runs: robust against other load on the machine
    const Vec nL = noise (sr, secs, 0.3f, 51), nR = noise (sr, secs, 0.3f, 52);
    struct Cfg { const char* name; P p; };
    P heavy; heavy.feedback = 0.7f; heavy.diffusion = 0.6f; heavy.wow = 0.6f; heavy.age = 0.7f; heavy.pingPong = 0.4f;
    for (const Cfg& c : { Cfg { "defaults", P() }, Cfg { "all features on", heavy } })
    {
        TapeEcho fx;
        fx.prepare (sr, 512);
        fx.setParams (c.p);
        Out o;
        run (fx, nL, nR, 512);   // warm-up
        double best = 1e9;
        for (int r = 0; r < 7; ++r) best = std::min (best, timeIt ([&] { o = run (fx, nL, nR, 512); }));
        const double pct = 100.0 * best / secs;
        check (pct < 1.0 * cpuGateScale(), "CPU < 1 % of one core", "%-16s %.3f %%", c.name, pct);
    }
}
} // namespace

int main()
{
    std::printf ("TapeEcho tests\n");
    testFirstEchoTiming();
    testRepeatDecay();
    testPingPong();
    testGlide();
    testRunaway();
    testRandomAutomation();
    testSmoothing();
    testReset();
    testWow();
    testDiffusion();
    testWidth();
    testAge();
    testDenormals();
    testRealtime();
    testCpu();
    return summary();
}
