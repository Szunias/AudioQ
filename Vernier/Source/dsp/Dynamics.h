#pragma once

// VERNIER DSP: the dynamic part of a dynamic EQ band (pure C++17, no JUCE, header-only).
//
//   DynamicBand d; d.prepare (fs); d.setSettings (s);
//   per sample: d.process (bandFilteredDetectorSample);   // -> gain offset in dB, added to the band's gain
//
// Signal flow, per sample:
//
//   x --> x^2 --> short RMS window (one-pole mean square) --> level (dB) --> gain computer --> target (dB)
//   target --> attack / release smoother --> offset (dB)
//
// Gain computer (staticOffset): above mode acts as the level rises past the threshold, below mode as it falls under
// it. Past the threshold the offset grows by (1 - 1/ratio) dB per dB through a quadratic knee of kneeDb (Giannoulis,
// Massberg & Reiss, "Digital Dynamic Range Compressor Design - A Tutorial and Analysis", JAES 60 (6), 2012, eq. 4),
// is limited to |range| and takes the sign of range. A ratio of 20 or more means infinity (1 dB per dB).
//
// Smoother: a branching one-pole on the offset in dB, i.e. the gain computer runs before the smoothing (the
// "smooth, decoupled" topology of the same paper, sec. 3.3), so attack and release are the time constants of the
// offset itself whatever the curve does: a step of the target is covered 63.2 % after one time constant. Attack is
// used when the offset moves the way a rising level moves it, release the way a falling level moves it (above
// mode: attack = towards the range, like a compressor; below mode: attack = back towards 0, like a gate opening,
// so quiet-detail boosts get out of the way of a transient quickly). The offset is always a convex combination of
// past targets: it never passes the target it is heading for and never exceeds |range|.
//
// RMS window, folded into the time constants: the mean square is averaged by a one-pole whose time constant is
// short next to the attack and the release (kWindowAttackShare * attack, kWindowReleaseShare * release, whichever
// is shorter; the release share is smaller because a decaying mean square falls only 4.3 dB per window time
// constant). The window's own lag is then folded into the smoother: its attack and release time constants are
// shortened by kWindowFold windows, so the 63 % times measured on the offset match the settings. The window state
// that drives the gain computer is capped kCapDb above the top of the curve's active region (where the offset
// reaches |range| in above mode, the knee's top in below mode): a level that far up already gives the same target,
// and without the cap a very loud signal would have to decay through tens of dB of irrelevant level before the
// release could start (6 dB keeps the cap clear of the window's ripple on loud low notes). The level readout
// (levelDb) averages the same mean square over a steadier window of at least kMeterSeconds, so the number the UI
// shows does not flicker with the waveform.
//
// The price of time constants this exact: a window that short cannot remove the twice-the-frequency ripple of x^2
// on low notes, and the smoother rides the ripple's peaks (attack catches them, release lets go slowly). A steady
// low tone is therefore treated as somewhat louder than its RMS, never by more than its crest factor over RMS
// (3 dB for a sine). Measured with the defaults (10 / 150 ms, ratio 4): 1.4 dB at 100 Hz, 0.24 dB at 1 kHz,
// 0.05 dB at 5 kHz of level; longer attacks shrink it. Every compressor with a short attack shares this.
//
// Real-time safe after prepare (no allocation, locks, exceptions or I/O), deterministic, NaN-safe (non-finite input
// is treated as silence and never reaches the state; settings are sanitised), denormal-free.

#include "Common.h"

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
    static constexpr double kFloorDb = -150.0;            // level reported for silence
    static constexpr double kInfiniteRatio = 20.0;        // ratio >= this means infinity
    static constexpr double kWindowAttackShare = 0.1;     // RMS window <= this * attack
    static constexpr double kWindowReleaseShare = 0.01;   // RMS window <= this * release
    static constexpr double kWindowFold = 0.4;            // windows of lag taken off the smoother's time constants
    static constexpr double kCapDb = 6.0;                 // gain-computer window cap above the active region
    static constexpr double kMeterSeconds = 0.02;         // minimum averaging time of the level readout

    void prepare (double sampleRate) noexcept
    {
        fs = std::isfinite (sampleRate) && sampleRate >= 1000.0 ? sampleRate : 48000.0;
        applySettings (cfg, true);
        reset();
    }

    /** Cheap when nothing changed (the engine calls it once per block). Never makes the offset jump: a changed
        target is reached through the attack / release smoother. */
    void setSettings (const DynSettings& s) noexcept { applySettings (sanitised (s), false); }

    void reset() noexcept
    {
        meterPower = gcPower = kTiny;
        offset = 0.0;
    }

    /** One band-filtered detector sample in; returns the current gain offset in dB. */
    double process (double detectorSample) noexcept
    {
        const double x = std::isfinite (detectorSample) ? clampd (detectorSample, -kMaxInput, kMaxInput) : 0.0;
        const double e = x * x + kTiny;                     // kTiny keeps the averages out of the denormal range
        meterPower += meterCoef * (e - meterPower);
        gcPower = std::min (gcCap, gcPower + windowCoef * (e - gcPower));

        const double target = targetFor (gcPower);
        const double d = target - offset;
        const bool towardsRange = d * rangeSign > 0.0;
        const bool useAttack = ! rangeIsZero && (cfg.below ? ! towardsRange : towardsRange);
        offset += (useAttack ? attackCoef : releaseCoef) * d;
        if (std::abs (target - offset) < 1.0e-9) offset = target;   // settle exactly (and never go denormal)
        return offset;
    }

    double offsetDb() const noexcept { return offset; }

    /** RMS level of the detector signal, dB re full-scale amplitude 1 (a sine of peak A reads 20 log10 (A / sqrt 2)),
        averaged over max (RMS window, kMeterSeconds); kFloorDb for silence. For display. */
    double levelDb() const noexcept { return std::max (kFloorDb, 10.0 * std::log10 (std::max (meterPower, kTiny))); }

    /** The gain computer: offset in dB for a steady detector level, no smoothing. */
    static double staticOffset (const DynSettings& settings, double levelDb) noexcept
    {
        return curve (sanitised (settings), levelDb);
    }

    /** RMS window time constant in seconds (for tests and the UI). */
    double windowSeconds() const noexcept { return windowTau; }

private:
    static constexpr double kMaxInput = 1.0e6;      // +120 dBFS: squares stay finite
    static constexpr double kTiny = 1.0e-30;        // -300 dB
    static constexpr double kDbPerOctave = 3.0102999566398120;   // 10 log10 (2): mean square doubling in dB

    static DynSettings sanitised (DynSettings s) noexcept
    {
        const DynSettings d;
        auto fin = [] (double v, double def) { return std::isfinite (v) ? v : def; };
        s.thresholdDb = clampd (fin (s.thresholdDb, d.thresholdDb), -140.0, 40.0);
        s.rangeDb = clampd (fin (s.rangeDb, d.rangeDb), -100.0, 100.0);
        s.ratio = std::isnan (s.ratio) ? d.ratio : std::max (1.0, s.ratio);          // +inf is a valid ratio
        s.attackMs = clampd (fin (s.attackMs, d.attackMs), 0.01, 10000.0);
        s.releaseMs = clampd (fin (s.releaseMs, d.releaseMs), 0.01, 60000.0);
        s.kneeDb = clampd (fin (s.kneeDb, d.kneeDb), 0.0, 48.0);
        return s;
    }

    /** dB of offset per dB past the threshold. */
    static double slopeOf (double ratio) noexcept { return ratio >= kInfiniteRatio ? 1.0 : 1.0 - 1.0 / ratio; }

    /** Distance past the threshold through a quadratic knee of width w (Giannoulis et al. 2012, eq. 4): 0 up to
        -w/2, (e + w/2)^2 / (2 w) inside the knee, e from +w/2 on. Continuous, with a continuous slope. */
    static double kneeCurve (double e, double w) noexcept
    {
        if (2.0 * e <= -w) return 0.0;
        if (2.0 * e >= w) return e;
        const double t = e + 0.5 * w;
        return t * t / (2.0 * w);
    }

    /** The curve for already sanitised settings. */
    static double curve (const DynSettings& s, double levelDb) noexcept
    {
        const double level = std::isnan (levelDb) ? kFloorDb : std::min (std::max (levelDb, kFloorDb), 1000.0);   // +inf: very loud
        const double over = s.below ? s.thresholdDb - level : level - s.thresholdDb;   // dB past the threshold
        const double m = std::min (std::abs (s.rangeDb), slopeOf (s.ratio) * kneeCurve (over, s.kneeDb));
        return s.rangeDb < 0.0 ? -m : m;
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
            windowTau = std::min (kWindowAttackShare * a, kWindowReleaseShare * r);
            windowCoef = onePole (windowTau);
            meterCoef = onePole (std::max (windowTau, kMeterSeconds));
            attackCoef = onePole (a - kWindowFold * windowTau);
            releaseCoef = onePole (r - kWindowFold * windowTau);
        }
        if (curveChanged)
            prepareCurve();
    }

    /** y += c (x - y) covers 63.2 % of a step after tau seconds: c = 1 - exp (-1 / (tau fs)). */
    double onePole (double tauSeconds) const noexcept { return -std::expm1 (-1.0 / (std::max (tauSeconds, 1.0e-9) * fs)); }

    /** Mean-square breakpoints of the curve: outside the knee-and-slope region the target is exactly 0 or exactly
        +-|range|, which needs no logarithm (most samples of a typical band). Also sets the window cap. */
    void prepareCurve() noexcept
    {
        rangeSign = cfg.rangeDb < 0.0 ? -1.0 : 1.0;
        const double slope = slopeOf (cfg.ratio), absRange = std::abs (cfg.rangeDb), w = cfg.kneeDb;
        rangeIsZero = absRange <= 0.0;
        zeroBelow = -1.0; zeroAbove = kHuge; fullBelow = -1.0; fullAbove = kHuge; gcCap = kHuge;
        if (rangeIsZero || slope <= 0.0) { zeroBelow = kHuge; return; }   // the target is always 0

        // dB past the threshold where the offset starts (knee bottom) and where it reaches |range| (on the slope
        // when |range| >= slope * w / 2, else inside the knee: slope (e + w/2)^2 / (2 w) = |range|)
        const double start = -0.5 * w;
        const double full = absRange >= 0.5 * slope * w ? absRange / slope : std::sqrt (2.0 * w * absRange / slope) - 0.5 * w;
        if (! cfg.below)
        {
            zeroBelow = meanSquare (cfg.thresholdDb + start);    // mean square <= this -> 0
            fullAbove = meanSquare (cfg.thresholdDb + full);     // >= this -> +-|range|
            gcCap = meanSquare (cfg.thresholdDb + full + kCapDb);
        }
        else
        {
            zeroAbove = meanSquare (cfg.thresholdDb - start);    // >= this -> 0
            fullBelow = meanSquare (cfg.thresholdDb - full);     // <= this -> +-|range|
            gcCap = meanSquare (cfg.thresholdDb - start + kCapDb);
        }
    }

    static double meanSquare (double db) noexcept { return std::pow (10.0, clampd (db, -3000.0, 3000.0) / 10.0); }

    inline double targetFor (double ms) const noexcept
    {
        if (ms <= zeroBelow || ms >= zeroAbove) return 0.0;
        if (ms >= fullAbove || ms <= fullBelow) return rangeSign * std::abs (cfg.rangeDb);
        return curve (cfg, kDbPerOctave * std::log2 (ms));   // log2: several times cheaper than log10 in libm
    }

    static constexpr double kHuge = 1.0e300;

    double fs = 48000.0;
    DynSettings cfg {};

    double windowTau = 0.001, windowCoef = 1.0, meterCoef = 1.0, attackCoef = 1.0, releaseCoef = 1.0;
    double rangeSign = -1.0;
    bool rangeIsZero = false;
    double zeroBelow = -1.0, zeroAbove = kHuge, fullBelow = -1.0, fullAbove = kHuge, gcCap = kHuge;

    double meterPower = kTiny, gcPower = kTiny;   // windowed mean squares (readout, gain computer)
    double offset = 0.0;                          // dB
};
} // namespace vernier::dsp
