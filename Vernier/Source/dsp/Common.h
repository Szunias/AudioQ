#pragma once

// VERNIER DSP: shared basics (pure C++17, no JUCE).

#include <algorithm>
#include <cmath>
#include <complex>
#include <cstdint>
#include <functional>

namespace vernier::dsp
{
constexpr double kPi = 3.14159265358979323846;
constexpr double kTwoPi = 2.0 * kPi;

inline double clampd (double x, double lo, double hi) noexcept { return std::isfinite (x) ? std::min (hi, std::max (lo, x)) : lo; }
inline double dbToGain (double db) noexcept { return std::pow (10.0, db / 20.0); }
inline double gainToDb (double g) noexcept  { return 20.0 * std::log10 (std::max (g, 1.0e-12)); }
/** Exact comparison, for change detection (no -Wfloat-equal noise). */
inline bool same (double a, double b) noexcept { return std::equal_to<double>() (a, b); }

/** One second-order section, H(z) = (b0 + b1 z^-1 + b2 z^-2) / (1 + a1 z^-1 + a2 z^-2).
    A first-order section has b2 = a2 = 0. The identity section is the default. */
struct Biquad
{
    double b0 = 1.0, b1 = 0.0, b2 = 0.0, a1 = 0.0, a2 = 0.0;

    /** Frequency response at the normalised angular frequency w = 2 pi f / fs. */
    std::complex<double> response (double w) const noexcept
    {
        const std::complex<double> z1 = std::polar (1.0, -w), z2 = z1 * z1;
        return (b0 + b1 * z1 + b2 * z2) / (1.0 + a1 * z1 + a2 * z2);
    }

    bool isIdentity() const noexcept { return same (b0, 1.0) && same (b1, 0.0) && same (b2, 0.0) && same (a1, 0.0) && same (a2, 0.0); }
};

/** Transposed direct form II state, in double (stable and quiet for low corners at high sample rates). */
struct Tdf2
{
    double s1 = 0.0, s2 = 0.0;

    inline double process (const Biquad& c, double x) noexcept
    {
        const double y = c.b0 * x + s1;
        s1 = c.b1 * x - c.a1 * y + s2;
        s2 = c.b2 * x - c.a2 * y;
        return y;
    }

    void reset() noexcept { s1 = s2 = 0.0; }

    /** Flushes denormals and repairs a non-finite state (a fault upstream must not poison the filter forever). */
    void sanitise() noexcept
    {
        if (! std::isfinite (s1) || std::abs (s1) < 1.0e-30) s1 = 0.0;
        if (! std::isfinite (s2) || std::abs (s2) < 1.0e-30) s2 = 0.0;
    }
};
/** A second-order section realised as a trapezoidal state-variable filter (Zavalishin's TPT SVF, in Simper's
    form). setFrom() gives it exactly the transfer function of any stable Biquad (first order included), but unlike
    the direct forms it keeps behaving when the coefficients move while it runs: its two states are integrator
    outputs whose meaning does not change with the coefficients, so a sweep or a jump does not pump energy into
    them. The EQ's bands run on it for that reason (glides, automation, dynamics).

    Derivation: a TPT SVF has H(z) = (m0 D + m1 g (1 - z^-2) + m2 g^2 (1 + z^-1)^2) / D with
    D = S + 2 (g^2 - 1) z^-1 + (1 - g k + g^2) z^-2 and S = 1 + g k + g^2. Normalising and comparing with
    1 + a1 z^-1 + a2 z^-2 at z = -1 and z = 1 gives 4 / S = 1 - a1 + a2 and 4 g^2 / S = 1 + a1 + a2, so the
    update coefficients are c1 = 1 / S = (1 - a1 + a2) / 4, c3 = g^2 / S = (1 + a1 + a2) / 4, c2 = g / S. The
    numerator gives m0 (at z = -1), m2 (at z = 1) and m1 (from the z^0 and z^-2 terms). */
struct SvfCoefs
{
    double c1 = 0.25, c2 = 0.25, c3 = 0.25, m0 = 1.0, m1 = 0.0, m2 = 0.0;   // (identity: g = 1, k = 2)

    static SvfCoefs fromBiquad (const Biquad& q) noexcept
    {
        SvfCoefs s;
        const double dm = std::max (1.0e-300, 1.0 - q.a1 + q.a2);   // > 0 for a stable section
        const double dp = std::max (1.0e-300, 1.0 + q.a1 + q.a2);
        const double g2 = dp / dm, g = std::sqrt (g2), S = 4.0 / dm;
        s.c1 = 0.25 * dm;
        s.c3 = 0.25 * dp;
        s.c2 = g * s.c1;
        s.m0 = (q.b0 - q.b1 + q.b2) / dm;
        s.m2 = (q.b0 + q.b1 + q.b2) / dp - s.m0;
        // z^0: b0 S = m0 S + m1 g + m2 g^2;  z^-2: b2 S = m0 (1 - g k + g^2) - m1 g + m2 g^2;  with g k = S - 1 - g^2
        s.m1 = ((q.b0 - q.b2) * S - 2.0 * s.m0 * (S - 1.0 - g2)) / (2.0 * g);
        return s;
    }
};

struct SvfState
{
    double ic1 = 0.0, ic2 = 0.0;

    inline double process (const SvfCoefs& c, double x) noexcept
    {
        const double v3 = x - ic2;
        const double v1 = c.c1 * ic1 + c.c2 * v3;
        const double v2 = ic2 + c.c2 * ic1 + c.c3 * v3;
        ic1 = 2.0 * v1 - ic1;
        ic2 = 2.0 * v2 - ic2;
        return c.m0 * x + c.m1 * v1 + c.m2 * v2;
    }

    void reset() noexcept { ic1 = ic2 = 0.0; }

    void sanitise() noexcept
    {
        if (! std::isfinite (ic1) || std::abs (ic1) < 1.0e-30) ic1 = 0.0;
        if (! std::isfinite (ic2) || std::abs (ic2) < 1.0e-30) ic2 = 0.0;
    }
};
} // namespace vernier::dsp
