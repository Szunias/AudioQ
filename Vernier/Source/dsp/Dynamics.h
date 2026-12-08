#pragma once

// VERNIER DSP: the dynamic part of a dynamic EQ band (pure C++17, no JUCE, header-only).
//
//   DynamicBand d; d.prepare (fs); d.setSettings (s);
//   for each sample: d.process (bandFilteredDetectorSample);   // -> gain offset in dB, added to the band's gain
//
// Signal flow, per sample:
//
//   detector sample --> analytic-signal power --> short RMS window --> level (dB) --> gain computer --> target
//   target --> attack / release smoother --> offset (dB)
//
// 1. Analytic-signal power. A real signal's square x^2 ripples at twice its frequency, so a plain RMS detector
//    either lags (long window) or lets that ripple through to the gain (short window), which amplitude-modulates
//    the band and distorts low notes. The detector instead runs a pair of all-pass chains whose outputs are 90
//    degrees apart from 10 Hz to fs/2 - 10 Hz (a Hilbert transformer: the polyphase half-band all-pass pair of
//    Valenzuela & Constantinides, "Digital signal processing schemes for efficient interpolation and decimation",
//    IEE Proc. G 130 (1983), shifted by fs/4; elliptic closed-form coefficients as in L. de Soras' HIIR). For a
//    band-limited signal, 0.5 * (i^2 + q^2) is the instantaneous mean square (a sine of amplitude A gives A^2 / 2
//    with no ripple), so the level is exact after a fraction of one period instead of many periods. The pair's
//    coefficient count is chosen per sample rate so the phase error stays below 0.25 degree (level ripple below
//    0.02 dB).
// 2. Short RMS window: a one-pole average of that power with a time constant of kWindowFraction * min (attack,
//    release); it smooths broadband (noise-like) envelope fluctuations and rounds the start of gain moves. Its lag
//    is folded into the attack / release smoother (that smoother's time constants are shortened by half the
//    window), so the attack and release the user sets stay the time constants of the offset.
// 3. Gain computer (staticOffset): above mode acts as the level rises past the threshold, below mode as it falls
//    under it; (1 - 1/ratio) dB of offset per dB past the threshold through a quadratic knee (Giannoulis, Massberg
//    & Reiss, "Digital Dynamic Range Compressor Design - A Tutorial and Analysis", JAES 60 (6), 2012, eq. 4),
//    limited to |range|, with the sign of range. Ratio >= 20 means infinity.
// 4. Smoother: a branching one-pole on the offset in dB (the "smooth decoupled" detector of the same paper, run on
//    the gain computer's output). Attack is used when the offset moves the way a rising level moves it, release
//    when it moves the way a falling level moves it (above mode: attack = towards the range; below mode: attack =
//    back towards 0, like a gate opening). The offset is always a convex combination of past targets, so it never
//    overshoots the target it is heading for and never exceeds |range|.
//
// Real-time safe after prepare (no allocation, locks, exceptions or I/O), deterministic, NaN-safe (non-finite
// input is treated as silence and never reaches the state; settings are sanitised), denormal-free (a -300 dB DC
// bias keeps the all-pass states normal).

#include "Common.h"

#include <array>
#include <cmath>

namespace vernier::dsp
{
struct DynSettings
{
    double thresholdDb = -24, rangeDb = -6, ratio = 4, attackMs = 10, releaseMs = 150, kneeDb = 6;
    bool below = false;
};

class DynamicBand
{
public:
    static constexpr double kFloorDb = -150.0;          // level reported for silence
    static constexpr double kWindowFraction = 0.1;      // RMS window = this * min (attack, release)
    static constexpr double kWindowFold = 0.5;          // share of the window's lag taken off attack / release
    static constexpr double kInfiniteRatio = 20.0;      // ratio >= this means infinity

    void prepare (double sampleRate) noexcept
    {
        fs = std::isfinite (sampleRate) && sampleRate >= 1000.0 ? sampleRate : 48000.0;
        quad.prepare (fs);
        applySettings (cfg, true);
        reset();
    }

    /** Cheap when nothing changed (called once per block by the engine). Never makes the offset jump: a new
        target is reached through the attack / release smoother. */
    void setSettings (const DynSettings& s) noexcept { applySettings (sanitised (s), false); }

    void reset() noexcept
    {
        quad.reset();
        power = kPowerFloor;
        offset = 0.0;
    }

    /** One band-filtered detector sample in; returns the current gain offset in dB. */
    double process (double detectorSample) noexcept
    {
        double x = std::isfinite (detectorSample) ? clampd (detectorSample, -kMaxInput, kMaxInput) : 0.0;
        x += kDcBias;                                     // keeps the all-pass states out of the denormal range
        power += windowCoef * (quad.process (x) - power);

        const double target = targetFor (power);
        const double d = target - offset;
        const bool towardsRange = d * rangeSign > 0.0;
        const bool attack = cfg.below ? (! towardsRange && ! rangeIsZero) : (towardsRange && ! rangeIsZero);
        offset += (attack ? attackCoef : releaseCoef) * d;
        if (std::abs (target - offset) < 1.0e-9) offset = target;   // settle exactly (and never go denormal)
        return offset;
    }

    double offsetDb() const noexcept { return offset; }
    double levelDb() const noexcept  { return std::max (kFloorDb, 10.0 * std::log10 (std::max (power, kPowerFloor))); }

    /** The gain computer: offset in dB for a steady detector level, no smoothing. */
    static double staticOffset (const DynSettings& settings, double levelDb) noexcept
    {
        const auto s = sanitised (settings);
        const double level = std::isfinite (levelDb) ? std::max (levelDb, kFloorDb) : kFloorDb;
        const double over = s.below ? s.thresholdDb - level : level - s.thresholdDb;   // dB past the threshold
        const double m = std::min (std::abs (s.rangeDb), slopeOf (s.ratio) * kneeCurve (over, s.kneeDb));
        return s.rangeDb < 0.0 ? -m : m;
    }

    /** Time constants actually used by the smoother after folding in the RMS window (seconds; for tests). */
    double windowSeconds() const noexcept { return windowTau; }

private:
    static constexpr double kMaxInput = 1.0e6;
    static constexpr double kDcBias = 1.0e-15;                       // -300 dB
    static constexpr double kPowerFloor = 1.0e-15;                   // kFloorDb as a mean square

    static DynSettings sanitised (DynSettings s) noexcept
    {
        const DynSettings d;
        auto fin = [] (double v, double def) { return std::isfinite (v) ? v : def; };
        s.thresholdDb = clampd (fin (s.thresholdDb, d.thresholdDb), -140.0, 40.0);
        s.rangeDb = clampd (fin (s.rangeDb, d.rangeDb), -100.0, 100.0);
        s.ratio = std::isnan (s.ratio) ? d.ratio : std::max (1.0, s.ratio);           // +inf is a valid ratio
        s.attackMs = clampd (fin (s.attackMs, d.attackMs), 0.01, 10000.0);
        s.releaseMs = clampd (fin (s.releaseMs, d.releaseMs), 0.01, 60000.0);
        s.kneeDb = clampd (fin (s.kneeDb, d.kneeDb), 0.0, 48.0);
        return s;
    }

    /** dB of offset per dB past the threshold. */
    static double slopeOf (double ratio) noexcept { return ratio >= kInfiniteRatio ? 1.0 : 1.0 - 1.0 / ratio; }

    /** Distance past the threshold through a quadratic knee of width w (Giannoulis et al. 2012, eq. 4): 0 below
        -w/2, (e + w/2)^2 / (2 w) inside the knee, e above +w/2. Continuous with a continuous slope. */
    static double kneeCurve (double e, double w) noexcept
    {
        if (2.0 * e <= -w) return 0.0;
        if (2.0 * e >= w) return e;
        const double t = e + 0.5 * w;
        return t * t / (2.0 * w);
    }

    void applySettings (const DynSettings& s, bool force) noexcept
    {
        const bool timesChanged = force || ! same (s.attackMs, cfg.attackMs) || ! same (s.releaseMs, cfg.releaseMs);
        const bool curveChanged = force || ! same (s.thresholdDb, cfg.thresholdDb) || ! same (s.rangeDb, cfg.rangeDb)
                               || ! same (s.ratio, cfg.ratio) || ! same (s.kneeDb, cfg.kneeDb) || s.below != cfg.below;
        cfg = s;
        if (timesChanged)
        {
            const double a = 1.0e-3 * cfg.attackMs, r = 1.0e-3 * cfg.releaseMs;
            windowTau = kWindowFraction * std::min (a, r);
            windowCoef = onePole (windowTau);
            attackCoef = onePole (a - kWindowFold * windowTau);
            releaseCoef = onePole (r - kWindowFold * windowTau);
        }
        if (curveChanged)
            prepareCurve();
    }

    /** y += c (x - y) reaches 63.2 % of a step after tau seconds: c = 1 - exp (-1 / (tau fs)). */
    double onePole (double tauSeconds) const noexcept { return -std::expm1 (-1.0 / (std::max (tauSeconds, 1.0e-9) * fs)); }

    /** Precomputes the mean-square breakpoints of the curve so that most samples need no logarithm: outside the
        knee-and-slope region the target is exactly 0 or exactly +-|range|. */
    void prepareCurve() noexcept
    {
        rangeSign = cfg.rangeDb < 0.0 ? -1.0 : 1.0;
        rangeIsZero = same (cfg.rangeDb, 0.0);
        const double slope = slopeOf (cfg.ratio), absRange = std::abs (cfg.rangeDb), w = cfg.kneeDb;
        // distance past the threshold where the offset starts (knee bottom) and where it reaches |range|
        const double start = -0.5 * w;
        double full = 1.0e300;
        if (slope > 0.0)
            full = absRange >= slope * 0.5 * w ? absRange / slope : std::sqrt (2.0 * w * absRange / slope) - 0.5 * w;
        if (rangeIsZero || slope <= 0.0) { zeroBelowPower = 1.0e300; zeroAbovePower = -1.0; fullBelowPower = fullAbovePower = -1.0; return; }
        auto msOf = [] (double db) { return db > 3000.0 ? 1.0e300 : (db < -3000.0 ? 0.0 : std::pow (10.0, db / 10.0)); };
        if (! cfg.below)
        {
            zeroBelowPower = msOf (cfg.thresholdDb + start);   // power <= this -> target 0
            fullAbovePower = msOf (cfg.thresholdDb + full);    // power >= this -> target +-|range|
            zeroAbovePower = 1.0e300; fullBelowPower = -1.0;
        }
        else
        {
            zeroAbovePower = msOf (cfg.thresholdDb - start);   // power >= this -> target 0
            fullBelowPower = msOf (cfg.thresholdDb - full);    // power <= this -> target +-|range|
            zeroBelowPower = -1.0; fullAbovePower = 1.0e300;
        }
    }

    inline double targetFor (double ms) const noexcept
    {
        if (ms <= zeroBelowPower || ms >= zeroAbovePower) return 0.0;
        if (ms >= fullAbovePower || ms <= fullBelowPower) return rangeSign * std::abs (cfg.rangeDb);
        return staticOffset (cfg, 10.0 * std::log10 (std::max (ms, kPowerFloor)));
    }

    double fs = 48000.0;
    DynSettings cfg {};
    AnalyticPower quad;

    double windowTau = 0.001, windowCoef = 1.0, attackCoef = 1.0, releaseCoef = 1.0;
    double rangeSign = -1.0;
    bool rangeIsZero = false;
    double zeroBelowPower = 0.0, zeroAbovePower = 1.0e300, fullAbovePower = 1.0e300, fullBelowPower = -1.0;

    double power = kPowerFloor;   // windowed mean square
    double offset = 0.0;          // dB
};
} // namespace vernier::dsp
