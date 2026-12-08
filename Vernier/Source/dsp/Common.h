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
} // namespace vernier::dsp
