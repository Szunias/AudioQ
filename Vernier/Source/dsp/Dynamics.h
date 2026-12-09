#pragma once

// VERNIER DSP: the dynamic part of a dynamic EQ band (pure C++17, no JUCE, header-only).
//
//   DynamicBand d; d.prepare (fs); d.setSettings (s);
//   per sample: d.process (bandFilteredDetectorSample);   // -> gain offset in dB, added to the band's gain
//
// Signal flow, per sample:
//
//   x --> x^2 --> short RMS window (two one-pole stages on the mean square) --> level (dB) --> gain computer --> target
//   target (dB) --> attack / release smoother --> offset (dB)
//   x^2 --> readout window (two one-pole stages, 30 ms each) --> levelDb()   (display only)
//
// Gain computer (staticOffset): above mode acts as the level rises past the threshold, below mode as it falls under
// it. Past the threshold the offset grows by (1 - 1/ratio) dB per dB through a quadratic knee of kneeDb (Giannoulis,
// Massberg & Reiss, "Digital Dynamic Range Compressor Design - A Tutorial and Analysis", JAES 60 (6), 2012, eq. 4),
// is limited to |range| and takes the sign of range. A ratio of 20 or more means infinity (1 dB per dB). Levels below
// kFloorDb count as kFloorDb, digital silence included, so process() and staticOffset() agree down to silence.
//
// Smoother: a branching one-pole on the offset in dB, i.e. the gain computer runs before the smoothing (the
// "smooth, decoupled" topology of the same paper, sec. 3.3), so attack and release are the time constants of the
// offset itself whatever the curve does: a step of the target is covered 63.2 % after one time constant. Attack is
// used when the offset moves the way a rising level moves it, release the way a falling level moves it (above
// mode: attack = towards the range, like a compressor; below mode: attack = back towards 0, like a gate opening,
// so quiet-detail boosts get out of the way of a transient quickly). The offset is always a convex combination of
// past targets: it never passes the target it is heading for and never exceeds |range|. One exception to the
// attack / release choice: an offset left outside a range that was just made smaller (or flipped in sign) returns
// inside at least as fast as a kRangeGlideSeconds glide, so the band never cuts or boosts more than the range knob
// says for longer than an ordinary parameter glide (a 3 s release would otherwise keep a -30 dB cut for seconds
// after the range was set to -6 dB).
//
// RMS window, folded into the time constants. The window is what lets a steady tone read as a steady level; its
// price is lag, and the lag that matters depends on where the curve changes:
//  - a rising level reaches its last fraction of a dB slowly (the mean square approaches the new value
//    exponentially), so a step that ends just inside the active region (knee, edge of the range limit, a below-mode
//    gate opening only partly) waits several window time constants, while a step that saturates the curve early
//    waits almost nothing;
//  - a falling mean square falls by a fixed number of dB per window time constant (about 4.3 dB), so a release
//    ramps through the curve's whole active span (|range| / slope dB of level: 180 dB for range 30 at ratio 1.2)
//    before the target arrives.
// The window is therefore short next to the time constants: each of its two stages has the time constant
// min (kWindowAttackShare * attack, kWindowReleaseShare * release, kWindowSpanShare * release / span), the last
// term shrinking it for long active spans (span: dB of level between the floor or the knee's bottom and the top of
// the active region). The window's mean lag (its DC group delay, 2 stages = 2 tau) is then folded into the
// smoother: the attack time constant is shortened by kAttackFold window delays and the release by kReleaseFold (the
// release lag is larger on average: the capped window first falls back to the active region, then ramps through
// it). Two stages instead of one: the same lag spread with a third of the 2f ripple from 1 kHz up (12 dB / octave).
// Measured over seeded sweeps of the spec's ranges (6000 DC level steps, 44.1 .. 384 kHz, both modes, ratio
// 1 .. inf, knee 0 .. 24, offset moving >= 0.5 dB): attack 63 % times -6.0 .. +6.9 %, release -2.6 .. +4.3 % of
// the settings. A step that moves the offset by a few hundredths of a dB at the knee's bottom waits for the
// window's very last 0.1 dB: +8 %.
// The window state that drives the gain computer is capped kCapDb above the top of the curve's active region
// (where the offset reaches |range| in above mode, the knee's top in below mode): a level that far up already gives
// the same target, and without the cap a very loud signal would have to decay through tens of dB of irrelevant
// level before the release could start.
//
// The price of time constants this exact (spec: within 10 %) is the window's ripple on steady low tones: a window
// a few percent of the attack cannot remove the twice-the-frequency ripple of x^2, and the smoother rides its
// peaks (attack catches them, release lets go slowly). The band therefore acts on a steady tone as if it were
// louder than its RMS, by at most the tone's crest factor (3.01 dB for a sine): with the defaults (10 / 150 ms)
// measured +1.8 dB at 20 .. 100 Hz, +1.1 dB at 300 Hz, +0.2 dB at 1 kHz, 0 dB at 5 kHz; attacks of 1 ms and less
// make the detector peak-sensitive below 5 kHz (+2.5 .. +2.95 dB), which is what a sub-millisecond attack means
// on any compressor. The same ripple makes a low tone burst reach 63 % of its settled change later than a level
// step: by at most one period of the tone (measured: at most 0.92 periods, 20 Hz .. 5 kHz, attack 0.3 .. 100 ms);
// tones whose period is short next to the attack keep the 10 %. Releases are not affected. Flooring the window
// instead (2 ms or more) would remove the bias only by giving up the spec's attack accuracy for attacks under
// ~20 ms, so the bias is kept and exposed: levelDb() is the RMS readout (a steady number for the meter), and
// levelForOffset() gives the level on the static curve where the band is acting right now, for the display's live
// point (on a steady tone it sits that bias above levelDb()).
//
// Real-time safe after prepare (no allocation, locks, exceptions or I/O), deterministic, NaN-safe (non-finite input
// is treated as silence and never reaches the state; settings are sanitised), denormal-free.

#include "Common.h"

#include <algorithm>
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
    static constexpr double kFloorDb = -150.0;            // level reported for silence; lower levels count as this
    static constexpr double kInfiniteRatio = 20.0;        // ratio >= this means infinity
    static constexpr double kWindowAttackShare = 0.03;    // RMS window stage <= this * attack
    static constexpr double kWindowReleaseShare = 0.01;   // RMS window stage <= this * release
    static constexpr double kWindowSpanShare = 0.25;      // RMS window stage <= this * release / active span (dB)
    static constexpr double kAttackFold = 1.0;            // window delays (2 stages * tau) taken off the attack
    static constexpr double kReleaseFold = 1.5;           // window delays taken off the release
    static constexpr double kCapDb = 6.0;                 // gain-computer window cap above the active region
    static constexpr double kMeterSeconds = 0.03;         // each of the level readout's two averaging stages
    static constexpr double kRangeGlideSeconds = 0.02;    // slowest return of an offset left outside a reduced range

    void prepare (double sampleRate) noexcept
    {
        fs = std::isfinite (sampleRate) && sampleRate >= 1000.0 ? sampleRate : 48000.0;
        applySettings (cfg, true);
        reset();
    }

    /** Cheap when nothing changed (the engine calls it once per block). Never makes the offset jump: a changed
        target is reached through the attack / release smoother (or the range glide, see the header). */
    void setSettings (const DynSettings& s) noexcept { applySettings (sanitised (s), false); }

    void reset() noexcept
    {
        meter1 = meter2 = win1 = win2 = kTiny;
        offset = 0.0;
    }

    /** One band-filtered detector sample in; returns the current gain offset in dB. */
    double process (double detectorSample) noexcept
    {
        const double x = std::isfinite (detectorSample) ? clampd (detectorSample, -kMaxInput, kMaxInput) : 0.0;
        const double e = x * x + kTiny;                     // kTiny keeps the averages out of the denormal range
        meter1 += meterCoef * (e - meter1);
        meter2 += meterCoef * (meter1 - meter2);
        win1 = std::min (gcCap, win1 + windowCoef * (e - win1));
        win2 = std::min (gcCap, win2 + windowCoef * (win1 - win2));

        const double target = targetFor (win2);
        const double d = target - offset;
        const bool towardsRange = d * rangeSign > 0.0;
        const bool useAttack = ! rangeIsZero && (cfg.below ? ! towardsRange : towardsRange);
        double c = useAttack ? attackCoef : releaseCoef;
        if (offset * rangeSign < 0.0 || std::abs (offset) > absRange)   // outside a range made smaller: glide back
            c = std::max (c, glideCoef);
        offset += c * d;
        if (std::abs (target - offset) < 1.0e-9) offset = target;   // settle exactly (and never go denormal)
        return offset;
    }

    double offsetDb() const noexcept { return offset; }

    /** RMS level of the detector signal, dB re full-scale amplitude 1 (a sine of peak A reads 20 log10 (A / sqrt 2)),
        averaged by two kMeterSeconds stages so it holds still on 20 Hz tones; kFloorDb for silence. For the meter.
        This is the signal's RMS, not the level the band acts on (see levelForOffset and the header). */
    double levelDb() const noexcept { return std::max (kFloorDb, 10.0 * std::log10 (std::max (meter2, kTiny))); }

    /** The gain computer: offset in dB for a steady detector level, no smoothing. */
    static double staticOffset (const DynSettings& settings, double levelDb) noexcept
    {
        return curve (sanitised (settings), levelDb);
    }

    /** Inverse of the gain computer: the level at which staticOffset gives `offsetDb`, i.e. where on the static
        curve the band is acting (for the display's live point: draw it at (levelForOffset (s, offsetDb()),
        offsetDb())). Exact for offsets strictly between 0 and the range; an offset of 0 (or of the wrong sign) maps
        to where the curve starts to move, an offset at or beyond the range to where it reaches the range (never
        below kFloorDb, where the curve stops: a low-ratio below-mode curve may not reach its range before it). A curve
        that never moves (range 0 or ratio 1) maps everything to its knee's start. */
    static double levelForOffset (const DynSettings& settings, double offsetDb) noexcept
    {
        const DynSettings s = sanitised (settings);
        const double slope = slopeOf (s.ratio), absR = std::abs (s.rangeDb), w = s.kneeDb;
        const double dir = s.below ? -1.0 : 1.0;                 // level = threshold + dir * (dB past the threshold)
        if (absR <= 0.0 || slope <= 0.0) return s.thresholdDb - dir * 0.5 * w;
        double m = s.rangeDb < 0.0 ? -offsetDb : offsetDb;      // offset magnitude in the range's direction
        m = std::isnan (m) ? 0.0 : std::min (absR, std::max (0.0, m));
        const double g = m / slope;                              // = kneeCurve (e, w); invert it
        const double e = 2.0 * g >= w ? g : std::sqrt (2.0 * w * g) - 0.5 * w;
        return std::max (kFloorDb, s.thresholdDb + dir * e);
    }

    /** Time constant in seconds of each of the RMS window's two stages (for tests and the UI). */
    double windowSeconds() const noexcept { return windowTau; }

private:
    static constexpr double kMaxInput = 1.0e6;      // +120 dBFS: squares stay finite
    static constexpr double kTiny = 1.0e-30;        // -300 dB
    static constexpr double kDbPerOctave = 3.0102999566398120;   // 10 log10 (2): mean square doubling in dB

    /** Clamps every field into a meaningful range. The threshold floor of -120 dB keeps the knee's bottom
        (threshold - knee / 2 >= -144 dB) above kFloorDb, so silence gives exactly 0 in above mode. */
    static DynSettings sanitised (DynSettings s) noexcept
    {
        const DynSettings d;
        auto fin = [] (double v, double def) { return std::isfinite (v) ? v : def; };
        s.thresholdDb = clampd (fin (s.thresholdDb, d.thresholdDb), -120.0, 40.0);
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
        if (curveChanged)
            prepareCurve();
        if (timesChanged || curveChanged)   // the window depends on the curve's active span
            prepareTimes();
    }

    /** y += c (x - y) covers 63.2 % of a step after tau seconds: c = 1 - exp (-1 / (tau fs)). */
    double onePole (double tauSeconds) const noexcept { return -std::expm1 (-1.0 / (std::max (tauSeconds, 1.0e-9) * fs)); }

    void prepareTimes() noexcept
    {
        const double a = 1.0e-3 * cfg.attackMs, r = 1.0e-3 * cfg.releaseMs;
        windowTau = std::min ({ kWindowAttackShare * a, kWindowReleaseShare * r, kWindowSpanShare * r / std::max (span, 1.0) });
        const double delay = 2.0 * windowTau;               // DC group delay of the two window stages
        windowCoef = onePole (windowTau);
        attackCoef = onePole (a - kAttackFold * delay);    // >= 0.94 a
        releaseCoef = onePole (r - kReleaseFold * delay);  // >= 0.97 r
        glideCoef = onePole (kRangeGlideSeconds);
        meterCoef = onePole (kMeterSeconds);
    }

    /** Mean-square breakpoints of the curve: outside the knee-and-slope region the target is exactly 0 or exactly
        +-|range|, which needs no logarithm (most samples of a typical band). Also sets the window cap and the active
        span. A breakpoint below kFloorDb is never used: the curve holds its value there, and the fast path must not
        claim a value the curve does not reach (below mode, low ratio: silence gives the curve's value at kFloorDb). */
    void prepareCurve() noexcept
    {
        rangeSign = cfg.rangeDb < 0.0 ? -1.0 : 1.0;
        const double slope = slopeOf (cfg.ratio), w = cfg.kneeDb;
        absRange = std::abs (cfg.rangeDb);
        rangeIsZero = absRange <= 0.0;
        zeroBelow = -1.0; zeroAbove = kHuge; fullBelow = -1.0; fullAbove = kHuge; gcCap = kHuge; span = 0.0;
        if (rangeIsZero || slope <= 0.0) { zeroBelow = kHuge; return; }   // the target is always 0

        // dB past the threshold where the offset starts (knee bottom) and where it reaches |range| (on the slope
        // when |range| >= slope * w / 2, else inside the knee: slope (e + w/2)^2 / (2 w) = |range|)
        const double start = -0.5 * w;
        const double full = absRange >= 0.5 * slope * w ? absRange / slope : std::sqrt (2.0 * w * absRange / slope) - 0.5 * w;
        if (! cfg.below)
        {
            zeroBelow = meanSquare (cfg.thresholdDb + start);    // mean square <= this -> 0 (threshold + start >= -144 dB)
            fullAbove = meanSquare (cfg.thresholdDb + full);     // >= this -> +-|range|
            gcCap = meanSquare (cfg.thresholdDb + full + kCapDb);
            span = full - start;
        }
        else
        {
            zeroAbove = meanSquare (cfg.thresholdDb - start);    // >= this -> 0
            const bool fullReached = cfg.thresholdDb - full >= kFloorDb;
            fullBelow = fullReached ? meanSquare (cfg.thresholdDb - full) : -1.0;   // <= this -> +-|range|
            gcCap = meanSquare (cfg.thresholdDb - start + kCapDb);
            span = cfg.thresholdDb - start - std::max (cfg.thresholdDb - full, kFloorDb);
        }
    }

    static double meanSquare (double db) noexcept { return std::pow (10.0, clampd (db, -3000.0, 3000.0) / 10.0); }

    inline double targetFor (double ms) const noexcept
    {
        if (ms <= zeroBelow || ms >= zeroAbove) return 0.0;
        if (ms >= fullAbove || ms <= fullBelow) return rangeSign * absRange;
        return curve (cfg, kDbPerOctave * std::log2 (ms));   // log2: several times cheaper than log10 in libm
    }

    static constexpr double kHuge = 1.0e300;

    double fs = 48000.0;
    DynSettings cfg {};

    double windowTau = 0.001, windowCoef = 1.0, meterCoef = 1.0, attackCoef = 1.0, releaseCoef = 1.0, glideCoef = 1.0;
    double rangeSign = -1.0, absRange = 6.0, span = 0.0;
    bool rangeIsZero = false;
    double zeroBelow = -1.0, zeroAbove = kHuge, fullBelow = -1.0, fullAbove = kHuge, gcCap = kHuge;

    double meter1 = kTiny, meter2 = kTiny;   // readout window stages (mean square)
    double win1 = kTiny, win2 = kTiny;       // gain-computer window stages (mean square, capped)
    double offset = 0.0;                     // dB
};
} // namespace vernier::dsp
