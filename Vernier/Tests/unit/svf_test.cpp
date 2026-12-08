// VERNIER: the SVF realisation of a biquad has exactly the biquad's response, and behaves under modulation.
#include "Common.h"
#include "TestKit.h"
#include <vector>

using namespace vernier::dsp;

namespace
{
/** Stable biquad from poles (r, theta) or two real poles, and arbitrary zeros. */
Biquad fromPoles (double p1re, double p1im, double p2re, double b0, double b1, double b2, bool complexPair)
{
    Biquad q;
    if (complexPair) { q.a1 = -2.0 * p1re; q.a2 = p1re * p1re + p1im * p1im; }
    else             { q.a1 = -(p1re + p2re); q.a2 = p1re * p2re; }
    q.b0 = b0; q.b1 = b1; q.b2 = b2;
    return q;
}

double worstImpulseError (const Biquad& q, int n)
{
    Tdf2 t; SvfState v;
    const auto c = SvfCoefs::fromBiquad (q);
    double worst = 0.0, scale = 1.0e-12;
    for (int i = 0; i < n; ++i)
    {
        const double x = i == 0 ? 1.0 : 0.0;
        const double a = t.process (q, x), b = v.process (c, x);
        worst = std::max (worst, std::abs (a - b));
        scale = std::max (scale, std::abs (a));
    }
    return worst / scale;
}
}

int main()
{
    std::mt19937 rng (7);
    auto u = [&rng] (double lo, double hi) { return testkit::UniformReal<double> (lo, hi) (rng); };
    double worst = 0.0;
    int cases = 0;
    // random stable sections: complex pairs from very close to DC / Nyquist to near the unit circle, real pairs,
    // first order (a2 = 0), pure gain
    for (int k = 0; k < 20000; ++k)
    {
        const int kind = k % 4;
        Biquad q;
        const double b0 = u (-4.0, 4.0), b1 = u (-4.0, 4.0), b2 = kind == 2 ? 0.0 : u (-4.0, 4.0);
        if (kind == 0)
        {
            const double r = 1.0 - std::pow (10.0, u (-5.0, -0.05)), th = std::pow (10.0, u (-4.5, std::log10 (kPi * 0.999)));
            q = fromPoles (r * std::cos (th), r * std::sin (th), 0.0, b0, b1, b2, true);
        }
        else if (kind == 1)
            q = fromPoles (u (-0.999, 0.9999), 0.0, u (-0.999, 0.9999), b0, b1, b2, false);
        else if (kind == 2)
        {
            q.a1 = -u (-0.999, 0.9999); q.a2 = 0.0; q.b0 = b0; q.b1 = b1; q.b2 = 0.0;
        }
        else { q = Biquad {}; q.b0 = b0; }
        worst = std::max (worst, worstImpulseError (q, 4000));
        ++cases;
    }
    testkit::check (worst < 1.0e-7, "SVF impulse response == TDF2 impulse response (relative)", "worst %.3g", worst);
    std::printf ("  %d sections, worst relative impulse error %.3g\n", cases, worst);

    // a 10 Hz section at 384 kHz (poles 0.99984 from z = 1) and a 30 kHz one at 44.1 kHz
    {
        const double fs = 384000.0, w = kTwoPi * 10.0 / fs, r = std::exp (-w * 0.5);
        const auto q = fromPoles (r * std::cos (w), r * std::sin (w), 0.0, 1.0, -2.0, 1.0, true);
        const double e = worstImpulseError (q, 200000);
        testkit::check (e < 1.0e-6, "10 Hz section at 384 kHz matches", "%.3g", e);
    }

    // modulation: a bell swept hard (2 octaves every 1000 samples) with white noise in. The output must stay
    // within the louder of the two static responses (+ a small margin); the direct form 2 transposed is shown for
    // comparison (not checked)
    {
        auto bell = [] (double f, double gainDb, double qv, double fs)
        {
            // RBJ peaking (just a test fixture)
            const double A = std::pow (10.0, gainDb / 40.0), w = kTwoPi * f / fs, al = std::sin (w) / (2.0 * qv);
            const double a0 = 1.0 + al / A;
            Biquad c;
            c.b0 = (1.0 + al * A) / a0; c.b1 = -2.0 * std::cos (w) / a0; c.b2 = (1.0 - al * A) / a0;
            c.a1 = -2.0 * std::cos (w) / a0; c.a2 = (1.0 - al / A) / a0;
            return c;
        };
        std::mt19937 nrng (3);
        testkit::Normal<double> nd (0.0, 1.0);
        auto nrm = [&] { return nd (nrng); };
        SvfState v; Tdf2 t;
        double peakSvf = 0.0, peakTdf = 0.0, peakIn = 0.0;
        for (int i = 0; i < 400000; ++i)
        {
            const double ph = (i / 1000) % 2 == 0 ? 0.0 : 1.0;
            const double f = 100.0 * std::pow (4.0, ph), gdb = ph > 0.5 ? 24.0 : -24.0;
            const auto c = bell (f, gdb, 8.0, 48000.0);
            const double x = 0.1 * nrm();
            peakIn = std::max (peakIn, std::abs (x));
            peakSvf = std::max (peakSvf, std::abs (v.process (SvfCoefs::fromBiquad (c), x)));
            peakTdf = std::max (peakTdf, std::abs (t.process (c, x)));
        }
        const double svfDb = 20.0 * std::log10 (peakSvf / peakIn), tdfDb = 20.0 * std::log10 (peakTdf / peakIn);
        std::printf ("  hard-switched bell (+-24 dB, Q 8, 100 <-> 400 Hz): peak gain SVF %.1f dB, TDF2 %.1f dB\n", svfDb, tdfDb);
        testkit::check (svfDb < 24.0 + 6.0, "SVF under hard switching stays within the static gain + 6 dB", "%.1f dB", svfDb);
    }
    return testkit::summary();
}
