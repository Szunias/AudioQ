// DynamicBand (Dynamics.h): static curve (above / below, knee, ratio, range sign and limit, exactness of the
// per-sample fast path), attack / release time constants (63 % within 10 %, DC level steps and tone bursts, all
// curve regions, both modes), no overshoot, silence, sample-rate independence, settings changes without jumps,
// level readout calibration, NaN safety, determinism, no allocation, CPU. Every check prints the measured value.
#include "TestKit.h"
#include "../../Source/dsp/Dynamics.h"

#include <array>
#include <atomic>
#include <cstdlib>
#include <limits>
#include <new>
#include <string>

using namespace vernier::dsp;

//======================================================================================================================
// allocation counter (real-time safety: nothing may allocate)
static std::atomic<long long> gAllocs { 0 };
static std::atomic<bool> gCounting { false };

// malloc / free through opaque pointers so the compiler does not pair the inlined free() with this operator new
static void* (*volatile gMalloc) (std::size_t) = std::malloc;
static void (*volatile gFree) (void*) = std::free;

void* operator new (std::size_t n)
{
    if (gCounting.load (std::memory_order_relaxed)) gAllocs.fetch_add (1, std::memory_order_relaxed);
    if (void* p = gMalloc (n != 0 ? n : 1)) return p;
    throw std::bad_alloc();
}
void operator delete (void* p) noexcept { gFree (p); }
void operator delete (void* p, std::size_t) noexcept { gFree (p); }

//======================================================================================================================
static const double kE63 = 1.0 - std::exp (-1.0);   // 63.2 %

static DynSettings make (double thr, double range, double ratio, double knee, bool below, double atk = 10, double rel = 150)
{
    DynSettings s;
    s.thresholdDb = thr; s.rangeDb = range; s.ratio = ratio; s.kneeDb = knee; s.below = below; s.attackMs = atk; s.releaseMs = rel;
    return s;
}

/** The gain computer written out again from the spec's words, as an independent reference. */
static double reference (const DynSettings& s, double level)
{
    const double over = s.below ? s.thresholdDb - level : level - s.thresholdDb;
    const double w = s.kneeDb;
    double g;
    if (over < -w / 2) g = 0.0;
    else if (over > w / 2) g = over;
    else g = (over + w / 2) * (over + w / 2) / (2 * w);
    g *= s.ratio >= 20.0 ? 1.0 : 1.0 - 1.0 / s.ratio;
    g = std::min (g, std::abs (s.rangeDb));
    return s.rangeDb < 0 ? -g : g;
}

static double dbToAmp (double db) { return std::pow (10.0, db / 20.0); }

/** Detector signal with RMS level `db`: DC (f == 0) or a sine of frequency f. */
struct Source
{
    double fs, f;
    long n = 0;
    double next (double db) { const double a = dbToAmp (db); const double v = f > 0 ? a * std::sqrt (2.0) * std::sin (kTwoPi * f * (double) n / fs) : a; ++n; return v; }
};

struct StepResult { double t63Ms = -1, passDb = 0, startDb = 0, finalDb = 0, targetDb = 0; };

/** Settles at `fromDb`, steps to `toDb`, measures the 63 % time of the offset (linear interpolation between samples;
    t = number of samples processed since the step / fs). The 63 % point is relative to the static target (DC) or to
    the settled final value (tones: a tone's steady offset carries the ripple bias measured in testToneBias).
    passDb: how far the offset went beyond the value it was heading for (> 0 = overshoot). */
static StepResult stepResponse (double fs, const DynSettings& s, double fromDb, double toDb, double f = 0.0, double settleS = -1, double runS = -1)
{
    DynamicBand d; d.prepare (fs); d.setSettings (s);
    const double longest = 1.0e-3 * std::max (s.attackMs, s.releaseMs);
    if (settleS < 0) settleS = 12.0 * longest + 0.2;
    if (runS < 0) runS = 12.0 * longest + 0.2;
    Source src { fs, f };
    StepResult r;
    for (long i = 0; i < (long) (settleS * fs); ++i) r.startDb = d.process (src.next (fromDb));
    std::vector<double> out ((size_t) (runS * fs));
    for (auto& o : out) o = d.process (src.next (toDb));
    r.finalDb = out.back();
    r.targetDb = f > 0 ? r.finalDb : DynamicBand::staticOffset (s, toDb);
    const double span = r.targetDb - r.startDb;
    if (std::abs (span) < 1e-9) return r;
    double prev = 0.0;
    for (size_t k = 0; k < out.size(); ++k)
    {
        const double frac = (out[k] - r.startDb) / span;
        if (r.t63Ms < 0 && frac >= kE63)
            r.t63Ms = 1000.0 * ((double) k + (kE63 - prev) / (frac - prev)) / fs;
        r.passDb = std::max (r.passDb, (frac - 1.0) * std::abs (span));
        prev = frac;
    }
    return r;
}

//======================================================================================================================
static void testStaticCurve()
{
    std::printf ("\nStatic curve (staticOffset)\n");

    // hand-computed points: threshold -24, knee 6, ratio 4 (0.75 dB per dB), range -6
    {
        const auto s = make (-24, -6, 4, 6, false);
        const double lv[] = { -40, -27, -25.5, -24, -22.5, -21, -18, -16, -10, 0, 20 };
        const double ex[] = { 0, 0, -0.75 * 2.25 / 12, -0.75 * 9.0 / 12, -0.75 * 20.25 / 12, -2.25, -4.5, -6, -6, -6, -6 };
        double err = 0;
        for (int i = 0; i < 11; ++i) err = std::max (err, std::abs (DynamicBand::staticOffset (s, lv[i]) - ex[i]));
        testkit::check (err < 1e-12, "above: knee bottom 0, knee (e+w/2)^2/2w, slope 1-1/R, range limit", "11 hand-computed points, max error %.2e dB", err);
    }
    // below mode: threshold -40, knee 6, ratio 2 (0.5 dB per dB), range -10
    {
        const auto s = make (-40, -10, 2, 6, true);
        const double lv[] = { 0, -37, -40, -43, -50, -60, -70, -150 };
        const double ex[] = { 0, 0, -0.5 * 9.0 / 12, -1.5, -5, -10, -10, -10 };
        double err = 0;
        for (int i = 0; i < 8; ++i) err = std::max (err, std::abs (DynamicBand::staticOffset (s, lv[i]) - ex[i]));
        testkit::check (err < 1e-12, "below: offset grows as the level falls under the threshold", "8 hand-computed points, max error %.2e dB", err);
    }

    // full grid against the reference: modes, ratios (1 .. inf, incl. the processor's 1e6 for "inf"), knees, ranges
    double maxErr = 0; long points = 0;
    for (bool below : { false, true })
        for (double ratio : { 1.0, 1.2, 2.0, 4.0, 10.0, 19.99, 20.0, 1.0e6, std::numeric_limits<double>::infinity() })
            for (double knee : { 0.0, 3.0, 6.0, 24.0 })
                for (double range : { -30.0, -6.0, -0.5, 0.0, 0.5, 6.0, 30.0 })
                    for (double thr : { -80.0, -24.0, 0.0 })
                    {
                        const auto s = make (thr, range, ratio, knee, below);
                        for (double lv = -150.0; lv <= 30.0; lv += 0.05, ++points)
                            maxErr = std::max (maxErr, std::abs (DynamicBand::staticOffset (s, lv) - reference (s, lv)));
                    }
    testkit::check (maxErr < 1e-12, "grid vs reference (both modes, 9 ratios, 4 knees, 7 ranges)", "%ld points, max error %.2e dB", points, maxErr);

    // ratio: measured slope above the knee (dB of offset per dB), infinity from 20 on
    {
        std::string txt; double worst = 0;
        for (double ratio : { 1.0, 1.5, 2.0, 4.0, 8.0, 19.0, 20.0, 1.0e6 })
        {
            const auto s = make (-40, -60, ratio, 6, false);
            const double slope = -(DynamicBand::staticOffset (s, -20.0) - DynamicBand::staticOffset (s, -30.0)) / 10.0;
            const double want = ratio >= 20 ? 1.0 : 1.0 - 1.0 / ratio;
            worst = std::max (worst, std::abs (slope - want));
            char b[48]; std::snprintf (b, sizeof b, "%s%g:%.4f", txt.empty() ? "" : " ", ratio, slope); txt += b;
        }
        testkit::check (worst < 1e-12, "slope above the knee = 1 - 1/ratio, ratio >= 20 -> 1", "%s", txt.c_str());
    }

    // range: limit |range| exactly, sign of range (cut / boost), 0 -> nothing
    {
        double maxAbs = 0, wrongSign = 0, zeroMax = 0;
        for (double range : { -30.0, -12.0, -1.0, 1.0, 12.0, 30.0 })
            for (bool below : { false, true })
            {
                const auto s = make (-30, range, 1.0e6, 6, below);
                for (double lv = -150; lv <= 30; lv += 0.1)
                {
                    const double o = DynamicBand::staticOffset (s, lv);
                    maxAbs = std::max (maxAbs, std::abs (o) - std::abs (range));
                    if (o * range < 0) wrongSign = std::max (wrongSign, std::abs (o));
                }
            }
        for (double lv = -150; lv <= 30; lv += 0.1)
            zeroMax = std::max (zeroMax, std::abs (DynamicBand::staticOffset (make (-30, 0.0, 1e6, 6, false), lv)));
        const double cut = DynamicBand::staticOffset (make (-30, -12, 1e6, 0, false), 0.0);
        const double boost = DynamicBand::staticOffset (make (-30, 12, 1e6, 0, false), 0.0);
        testkit::check (maxAbs <= 0.0 && wrongSign <= 0.0 && zeroMax <= 0.0 && cut == -12.0 && boost == 12.0,
                        "|offset| <= |range|, sign of range, range 0 -> 0",
                        "max |o|-|range| %.1e, wrong-sign %.1e, range-0 max %.1e; 30 dB over: cut %.3f, boost %+.3f", maxAbs, wrongSign, zeroMax, cut, boost);
    }

    // continuity (value and slope) across the knee edges and monotonicity
    {
        double maxJump = 0, slopeJump = 0; bool monotonic = true;
        for (bool below : { false, true })
            for (double knee : { 0.0, 6.0, 12.0 })
            {
                const auto s = make (-24, -40, 3, knee, below);
                const double h = 1e-3, slope = 1 - 1.0 / 3;
                double prev = DynamicBand::staticOffset (s, -100);
                for (double lv = -100 + h; lv <= 20; lv += h)
                {
                    const double o = DynamicBand::staticOffset (s, lv);
                    maxJump = std::max (maxJump, std::abs (o - prev) / (slope * h));
                    if (below ? o < prev - 1e-15 : o > prev + 1e-15) monotonic = false;
                    prev = o;
                }
                if (knee > 0)
                    for (double edge : { -24 - knee / 2, -24 + knee / 2 })
                    {
                        auto d = [&] (double a, double b) { return (DynamicBand::staticOffset (s, b) - DynamicBand::staticOffset (s, a)) / (b - a); };
                        slopeJump = std::max (slopeJump, std::abs (d (edge - 2e-4, edge - 1e-4) - d (edge + 1e-4, edge + 2e-4)));
                    }
            }
        testkit::check (maxJump < 1.0 + 1e-6 && slopeJump < 1e-3 && monotonic, "continuous, continuous slope at the knee edges, monotonic",
                        "max step / (slope * dL) %.6f, slope change at knee edges %.1e dB/dB", maxJump, slopeJump);
    }

    // the per-sample path (mean-square breakpoints + log only inside the active region) lands exactly on the curve
    {
        std::mt19937 rng (11);
        testkit::UniformReal<double> u (0.0, 1.0);
        double worst = 0; int cases = 0;
        for (; cases < 300; ++cases)
        {
            auto s = make (-80 + 80 * u (rng), (u (rng) < 0.5 ? -1 : 1) * 30 * u (rng), 1 + 25 * u (rng) * u (rng), 18 * u (rng), u (rng) < 0.5, 0.1 + 5 * u (rng), 5 + 20 * u (rng));
            if (cases % 7 == 0) s.kneeDb = 0;
            if (cases % 11 == 0) s.rangeDb = 0.2;   // clamp inside the knee
            const double lv = s.thresholdDb + (u (rng) - 0.5) * 2.2 * (std::abs (s.rangeDb) + s.kneeDb + 2);
            DynamicBand d; d.prepare (48000); d.setSettings (s);
            const double amp = dbToAmp (lv);
            double o = 0;
            for (int i = 0; i < 48000; ++i) o = d.process (amp);
            worst = std::max (worst, std::abs (o - DynamicBand::staticOffset (s, lv)));
        }
        testkit::check (worst < 1e-6, "settled offset == staticOffset (random settings, DC levels)", "%d cases, max error %.2e dB", cases, worst);
    }
}

//======================================================================================================================
static void testTimeConstants()
{
    std::printf ("\nAttack / release: 63 %% time of the offset (DC level steps, 48 kHz)\n");
    const double fs = 48000;
    struct Case { const char* name; DynSettings s; double from, to; };
    const double inf = 1e6;
    const Case attackCases[] = {
        { "above, into the range limit (-80 -> -10 dB, range -12)", make (-40, -12, inf, 0, false), -80, -10 },
        { "above, on the slope (-80 -> -28 dB, ratio 4, knee 6)", make (-40, -30, 4, 6, false), -80, -28 },
        { "above, small step on the slope (-34 -> -24 dB)", make (-40, -30, 4, 6, false), -34, -24 },
        { "above, boost (upward expansion, range +12)", make (-40, 12, 2, 6, false), -80, -10 },
        { "below, gate opening (-120 -> -20 dB, range -18)", make (-40, -18, 3, 6, true), -120, -20 },
        { "below, upward comp. letting go (range +12)", make (-40, 12, 2, 6, true), -120, -20 },
    };
    const Case releaseCases[] = {
        { "above, out of the range limit (-10 -> -80 dB)", make (-40, -12, inf, 0, false), -10, -80 },
        { "above, off the slope (-28 -> -80 dB)", make (-40, -30, 4, 6, false), -28, -80 },
        { "above, small step on the slope (-24 -> -34 dB)", make (-40, -30, 4, 6, false), -24, -34 },
        { "above, 130 dB drop (+10 -> -120 dB)", make (-40, -30, 4, 6, false), 10, -120 },
        { "below, gate closing (-20 -> -120 dB)", make (-40, -18, 3, 6, true), -20, -120 },
        { "below, upward comp. engaging (range +12)", make (-40, 12, 2, 6, true), -20, -120 },
    };
    {
        DynamicBand d; d.prepare (fs); d.setSettings (DynSettings {});
        std::printf ("  [info] RMS window with the defaults (attack 10 ms, release 150 ms): %.3f ms; with attack 0.1 ms: ", 1e3 * d.windowSeconds());
        d.setSettings (make (-24, -6, 4, 6, false, 0.1, 150));
        std::printf ("%.4f ms; with release 5 ms: ", 1e3 * d.windowSeconds());
        d.setSettings (make (-24, -6, 4, 6, false, 10, 5));
        std::printf ("%.4f ms\n", 1e3 * d.windowSeconds());
    }
    const double attacks[] = { 0.1, 0.3, 1, 3, 10, 30, 100, 300 };
    const double releases[] = { 5, 15, 50, 150, 500, 1500, 3000 };

    for (const auto& c : attackCases)
    {
        std::string txt; double worst = 0; double pass = 0;
        for (double a : attacks)
        {
            auto s = c.s; s.attackMs = a; s.releaseMs = std::max (150.0, a);
            const auto r = stepResponse (fs, s, c.from, c.to, 0.0, 12e-3 * s.releaseMs + 0.2, 12e-3 * a + 0.05);
            const double e = r.t63Ms / a - 1;
            worst = std::max (worst, std::abs (e)); pass = std::max (pass, r.passDb);
            char b[32]; std::snprintf (b, sizeof b, " %g:%+.1f%%", a, 100 * e); txt += b;
        }
        testkit::check (worst < 0.10, c.name, "attack ms:error%s", txt.c_str());
        testkit::check (pass <= 1e-9, "  ... no overshoot past the target", "max %.2e dB", pass);
    }
    for (const auto& c : releaseCases)
    {
        std::string txt; double worst = 0; double pass = 0;
        for (double rl : releases)
        {
            auto s = c.s; s.releaseMs = rl; s.attackMs = std::min (10.0, rl);
            const auto r = stepResponse (fs, s, c.from, c.to, 0.0, 12e-3 * (c.s.below ? rl : s.attackMs) + 0.2, 12e-3 * rl + 0.05);
            const double e = r.t63Ms / rl - 1;
            worst = std::max (worst, std::abs (e)); pass = std::max (pass, r.passDb);
            char b[32]; std::snprintf (b, sizeof b, " %g:%+.1f%%", rl, 100 * e); txt += b;
        }
        testkit::check (worst < 0.10, c.name, "release ms:error%s", txt.c_str());
        testkit::check (pass <= 1e-9, "  ... no overshoot past the target", "max %.2e dB", pass);
    }
    // branch selection: attack 1 ms and release 1000 ms, both directions, both modes, both range signs
    {
        std::string txt; double worst = 0;
        for (bool below : { false, true })
            for (double range : { -12.0, 12.0 })
            {
                const auto s = make (-40, range, 3, 6, below, 1, 1000);
                const double up = stepResponse (fs, s, -80, -10, 0.0, 15, 0.05).t63Ms;     // level rises
                const double down = stepResponse (fs, s, -10, -80, 0.0, 15, 12).t63Ms;    // level falls
                worst = std::max ({ worst, std::abs (up / 1 - 1), std::abs (down / 1000 - 1) });
                char b[64]; std::snprintf (b, sizeof b, " %s%+g: up %.3f / down %.1f;", below ? "below" : "above", range, up, down); txt += b;
            }
        testkit::check (worst < 0.10, "rising level uses attack, falling level release (all modes)", "ms%s", txt.c_str());
    }
    // attack == release (the RMS window is then limited by the release share)
    {
        std::string txt; double worst = 0;
        for (double t : { 5.0, 20.0, 100.0 })
        {
            const auto s = make (-40, -30, 4, 6, false, t, t);
            const double ea = stepResponse (fs, s, -80, -28).t63Ms / t - 1, er = stepResponse (fs, s, -28, -80).t63Ms / t - 1;
            worst = std::max ({ worst, std::abs (ea), std::abs (er) });
            char b[48]; std::snprintf (b, sizeof b, " %g:%+.1f%%/%+.1f%%", t, 100 * ea, 100 * er); txt += b;
        }
        testkit::check (worst < 0.10, "attack == release (5, 20, 100 ms)", "ms:attack/release error%s", txt.c_str());
    }

    std::printf ("\nAttack / release with tone bursts (1 kHz, 48 kHz; 63 %% of the settled change)\n");
    {
        std::string txt; double worst = 0;
        for (double a : { 10.0, 30.0, 100.0, 300.0 })
        {
            const auto r = stepResponse (fs, make (-40, -30, 4, 6, false, a, 150), -80, -28, 1000.0, 0.3, 12e-3 * a + 0.1);
            const double e = r.t63Ms / a - 1; worst = std::max (worst, std::abs (e));
            char b[32]; std::snprintf (b, sizeof b, " %g:%+.1f%%", a, 100 * e); txt += b;
        }
        testkit::check (worst < 0.10, "attack, tone burst onto the slope (10 .. 300 ms)", "attack ms:error%s", txt.c_str());
        // a tone's level only exists after part of a period (the burst starts at a zero crossing) and the short RMS
        // window then still ripples at 2 kHz; both add a fixed fraction of a millisecond, visible on short attacks
        txt.clear();
        for (double a : { 0.3, 1.0, 3.0 })
        {
            const auto r = stepResponse (fs, make (-40, -30, 4, 6, false, a, 150), -80, -28, 1000.0, 0.3, 12e-3 * a + 0.1);
            char b[48]; std::snprintf (b, sizeof b, " %g ms -> %.3f ms (+%.3f ms);", a, r.t63Ms, r.t63Ms - a); txt += b;
        }
        std::printf ("  [info] shorter attacks on the 1 kHz burst include the tone's own detection time:%s\n", txt.c_str());
        txt.clear(); worst = 0;
        for (double rl : { 15.0, 50.0, 150.0, 500.0 })
        {
            const auto r = stepResponse (fs, make (-40, -30, 4, 6, false, 10, rl), -28, -80, 1000.0, 0.3, 12e-3 * rl + 0.1);
            const double e = r.t63Ms / rl - 1; worst = std::max (worst, std::abs (e));
            char b[32]; std::snprintf (b, sizeof b, " %g:%+.1f%%", rl, 100 * e); txt += b;
        }
        testkit::check (worst < 0.10, "release, tone stopping (15 .. 500 ms)", "release ms:error%s", txt.c_str());
    }
}

//======================================================================================================================
static void testSampleRates()
{
    std::printf ("\nSample-rate independence (DC steps on the slope)\n");
    const double rates[] = { 44100, 48000, 88200, 96000, 176400, 192000, 384000 };
    for (double a : { 1.0, 10.0 })
    {
        std::string txt; double lo = 1e9, hi = -1e9;
        for (double fs : rates)
        {
            const double t = stepResponse (fs, make (-40, -30, 4, 6, false, a, 150), -80, -28, 0.0, 0.2, 12e-3 * a + 0.05).t63Ms;
            lo = std::min (lo, t); hi = std::max (hi, t);
            char b[32]; std::snprintf (b, sizeof b, " %gk:%.4f", fs / 1000, t); txt += b;
        }
        char what[96]; std::snprintf (what, sizeof what, "attack %g ms at 44.1 .. 384 kHz (within 10 %%, spread < 2 %%)", a);
        testkit::check (std::abs (lo / a - 1) < 0.1 && std::abs (hi / a - 1) < 0.1 && (hi - lo) / a < 0.02, what, "ms%s", txt.c_str());
    }
    {
        std::string txt; double lo = 1e9, hi = -1e9; const double rl = 150;
        for (double fs : rates)
        {
            const double t = stepResponse (fs, make (-40, -30, 4, 6, false, 10, rl), -28, -80, 0.0, 0.3, 12e-3 * rl + 0.05).t63Ms;
            lo = std::min (lo, t); hi = std::max (hi, t);
            char b[32]; std::snprintf (b, sizeof b, " %gk:%.3f", fs / 1000, t); txt += b;
        }
        testkit::check (std::abs (lo / rl - 1) < 0.1 && std::abs (hi / rl - 1) < 0.1 && (hi - lo) / rl < 0.02,
                        "release 150 ms at 44.1 .. 384 kHz (within 10 %, spread < 2 %)", "ms%s", txt.c_str());
    }
    {
        // the same 1 kHz tone gives the same steady offset at every rate
        double lo = 1e9, hi = -1e9;
        for (double fs : rates)
        {
            DynamicBand d; d.prepare (fs); d.setSettings (make (-40, -30, 4, 6, false));
            Source src { fs, 1000.0 };
            double o = 0;
            for (long i = 0; i < (long) fs; ++i) o = d.process (src.next (-28));
            lo = std::min (lo, o); hi = std::max (hi, o);
        }
        testkit::check (hi - lo < 0.05, "steady offset of a 1 kHz tone at 44.1 .. 384 kHz", "%.3f .. %.3f dB (spread %.4f dB)", lo, hi, hi - lo);
    }
}

//======================================================================================================================
static void testOvershootAndBias()
{
    std::printf ("\nNo overshoot beyond |range|; tone ripple bias bounded by the peak / RMS difference\n");
    // stress: noise bursts, tones, +40 dBFS peaks, level jumps, random settings changes every 64 samples
    {
        std::mt19937 rng (5);
        testkit::UniformReal<double> u (0.0, 1.0);
        testkit::Normal<double> g (0.0, 1.0);
        double worst = -1e9, wrongSign = 0; long samples = 0;
        for (int run = 0; run < 40; ++run)
        {
            const double range = (run % 2 ? 1 : -1) * (0.5 + 29.5 * u (rng));
            DynamicBand d; d.prepare (run % 3 == 0 ? 96000 : 48000);
            double level = -60, f = 20 + 8000 * u (rng) * u (rng);
            for (int blk = 0; blk < 1500; ++blk)
            {
                if (blk % 16 == 0) level = -100 + 140 * u (rng);
                d.setSettings (make (-80 + 80 * u (rng), range, 1 + 30 * u (rng), 24 * u (rng), u (rng) < 0.3, 0.1 + 50 * u (rng), 5 + 500 * u (rng)));
                const bool tone = (blk / 16) % 2 == 0;
                for (int i = 0; i < 64; ++i, ++samples)
                {
                    const double x = dbToAmp (level) * (tone ? std::sqrt (2.0) * std::sin (kTwoPi * f * (double) samples / 48000) : g (rng));
                    const double o = d.process (x);
                    worst = std::max (worst, std::abs (o) - std::abs (range));
                    if (o * range < 0) wrongSign = std::max (wrongSign, std::abs (o));
                }
            }
        }
        testkit::check (worst <= 0.0 && wrongSign <= 0.0, "stress: |offset| never exceeds |range|, never the wrong sign",
                        "%ld samples, max |offset| - |range| %.2e dB, wrong-sign max %.1e dB", samples, worst, wrongSign);
    }
    // steady tones: the attack / release smoother rides the RMS window's 2f ripple, which biases the offset towards
    // the peaks of the ripple; the bias can never exceed what a peak detector would give (slope * 3.01 dB)
    {
        const auto s = make (-40, -30, 4, 6, false);
        std::string txt; double worst1k = 0, worstAll = 0;
        for (double f : { 50.0, 100.0, 300.0, 1000.0, 5000.0 })
        {
            DynamicBand d; d.prepare (48000); d.setSettings (s);
            Source src { 48000, f };
            double sum = 0, lo = 1e9, hi = -1e9; long cnt = 0;
            for (long i = 0; i < 4 * 48000; ++i)
            {
                const double o = d.process (src.next (-28));
                if (i >= 3 * 48000) { sum += o; ++cnt; lo = std::min (lo, o); hi = std::max (hi, o); }
            }
            const double bias = sum / (double) cnt - DynamicBand::staticOffset (s, -28);
            if (f >= 1000) worst1k = std::max (worst1k, std::abs (bias));
            worstAll = std::max (worstAll, std::abs (bias));
            char b[64]; std::snprintf (b, sizeof b, " %gHz:%+.2f(pp %.3f)", f, bias, hi - lo); txt += b;
        }
        testkit::check (worst1k < 0.25 && worstAll < 0.75 * 3.0103, "tone bias (default 10/150 ms, ratio 4): <= 0.25 dB from 1 kHz up", "dB%s", txt.c_str());
    }
}

//======================================================================================================================
static void testSilence()
{
    std::printf ("\nSilence\n");
    {
        DynamicBand d; d.prepare (48000); d.setSettings (make (-80, -12, 4, 6, false, 0.1, 5));
        double worst = 0;
        for (int i = 0; i < 10 * 48000; ++i) worst = std::max (worst, std::abs (d.process (0.0)));
        testkit::check (worst == 0.0 && d.levelDb() == DynamicBand::kFloorDb, "above: silence from reset -> offset exactly 0",
                        "max |offset| %.1e dB over 10 s, level %.1f dB", worst, d.levelDb());
    }
    {
        DynamicBand d; d.prepare (48000); d.setSettings (make (-40, -12, 1e6, 6, false, 10, 150));
        for (int i = 0; i < 48000; ++i) d.process (0.5);
        const double loud = d.offsetDb();
        int zeroAt = -1;
        for (int i = 0; i < 60 * 48000; ++i)
            if (d.process (0.0) == 0.0 && zeroAt < 0) zeroAt = i;
        testkit::check (loud == -12.0 && zeroAt >= 0 && d.offsetDb() == 0.0 && std::fpclassify (d.offsetDb()) == FP_ZERO && d.levelDb() == DynamicBand::kFloorDb,
                        "above: after a loud signal, silence returns the offset to exactly 0",
                        "loud %.3f dB; exactly 0 after %.2f s (%.1f release times), level %.1f dB", loud, zeroAt / 48000.0, zeroAt / 48000.0 / 0.15, d.levelDb());
    }
    {
        // below mode acts on quiet signals by definition: silence is the quietest signal
        DynamicBand cut, boost; cut.prepare (48000); boost.prepare (48000);
        cut.setSettings (make (-60, -18, 2, 6, true, 10, 150)); boost.setSettings (make (-60, 9, 2, 6, true, 10, 150));
        for (int i = 0; i < 5 * 48000; ++i) { cut.process (0.0); boost.process (0.0); }
        testkit::check (cut.offsetDb() == -18.0 && boost.offsetDb() == 9.0, "below: silence -> the full range (gate closed / quiet boost)",
                        "range -18: %.3f dB, range +9: %+.3f dB", cut.offsetDb(), boost.offsetDb());
    }
    {
        DynamicBand d; d.prepare (48000); d.setSettings (make (-40, 0.0, 4, 6, false));
        double worst = 0;
        Source src { 48000, 300 };
        for (int i = 0; i < 48000; ++i) worst = std::max (worst, std::abs (d.process (src.next (i < 24000 ? 0.0 : -100.0))));
        testkit::check (worst == 0.0, "range 0: any signal -> offset exactly 0", "max |offset| %.1e dB", worst);
    }
}

//======================================================================================================================
static void testSettingsChanges()
{
    std::printf ("\nSettings changes without jumps\n");
    const double fs = 48000;
    // abrupt changes while a steady signal is above the threshold: the largest per-sample move of the offset is the
    // smoother's first step (coef * change of target), never the change of target itself
    struct Change { const char* name; DynSettings a, b; };
    const Change changes[] = {
        { "threshold -40 -> -10 dB", make (-40, -12, 4, 6, false), make (-10, -12, 4, 6, false) },
        { "range -12 -> +12 dB (sign flip)", make (-40, -12, 4, 6, false), make (-40, 12, 4, 6, false) },
        { "range -12 -> 0 dB", make (-40, -12, 4, 6, false), make (-40, 0, 4, 6, false) },
        { "ratio 1.5 -> inf", make (-30, -24, 1.5, 6, false), make (-30, -24, 1e6, 6, false) },
        { "knee 0 -> 24 dB", make (-22, -24, 4, 0, false), make (-22, -24, 4, 24, false) },
        { "above -> below", make (-40, -12, 4, 6, false), make (-40, -12, 4, 6, true) },
        { "attack 300 -> 0.1 ms, release 3000 -> 5 ms", make (-40, -12, 4, 6, false, 300, 3000), make (-40, -12, 4, 6, false, 0.1, 5) },
    };
    for (const auto& c : changes)
    {
        DynamicBand d; d.prepare (fs); d.setSettings (c.a);
        const double lv = -20;
        Source src { fs, 0.0 };   // DC: a steady level, so every move of the offset comes from the change itself
        double before = 0;
        for (int i = 0; i < 10 * 48000; ++i) before = d.process (src.next (lv));
        d.setSettings (c.b);
        double maxStep = 0, prev = before, after = before;
        for (int i = 0; i < 2 * 48000; ++i) { after = d.process (src.next (lv)); maxStep = std::max (maxStep, std::abs (after - prev)); prev = after; }
        const double jump = std::abs (DynamicBand::staticOffset (c.b, lv) - DynamicBand::staticOffset (c.a, lv));
        // the bound: the smoother's first step, i.e. the faster of the new time constants applied to the change of
        // target (the folded time constants are at least 0.96 of the settings; 0.95 leaves rounding room)
        const double tau = 1e-3 * std::min (c.b.attackMs, c.b.releaseMs);
        const double bound = jump * (1 - std::exp (-1 / (0.95 * tau * fs))) + 1e-12;
        char what[96]; std::snprintf (what, sizeof what, "%s", c.name);
        testkit::check (maxStep <= bound, what, "target moves %.2f dB; largest per-sample step %.4f dB (bound %.4f); %.2f -> %.2f dB",
                        jump, maxStep, bound, before, after);
    }
    // re-sending the same settings every block changes nothing (bit-exact)
    {
        const auto s = make (-30, -9, 3, 6, false, 5, 80);
        DynamicBand a, b; a.prepare (fs); b.prepare (fs); a.setSettings (s); b.setSettings (s);
        std::mt19937 rng (3); testkit::Normal<double> g (0.0, 0.2);
        long diff = 0;
        for (int i = 0; i < 4 * 48000; ++i)
        {
            if (i % 128 == 0) b.setSettings (s);
            const double x = g (rng) * (i % 20000 < 10000 ? 1.0 : 0.01);
            if (a.process (x) != b.process (x)) ++diff;
        }
        testkit::check (diff == 0, "same settings re-sent every block: bit-identical output", "%ld differing samples", diff);
    }
}

//======================================================================================================================
static void testLevelReadout()
{
    std::printf ("\nLevel readout (levelDb)\n");
    double worstDc = 0;
    for (double db : { -120.0, -60.0, -24.0, -6.0, 0.0, 12.0 })
    {
        DynamicBand d; d.prepare (48000);
        for (int i = 0; i < 48000; ++i) d.process (-dbToAmp (db));
        worstDc = std::max (worstDc, std::abs (d.levelDb() - db));
    }
    testkit::check (worstDc < 1e-6, "DC of level L reads L (-120 .. +12 dB)", "max error %.2e dB", worstDc);
    std::string txt; double worst = 0;
    for (double f : { 100.0, 1000.0, 10000.0 })
    {
        DynamicBand d; d.prepare (48000);
        double lo = 1e9, hi = -1e9;
        for (int i = 0; i < 48000; ++i)
        {
            d.process (0.5 * std::sin (kTwoPi * f * i / 48000.0));
            if (i > 24000) { lo = std::min (lo, d.levelDb()); hi = std::max (hi, d.levelDb()); }
        }
        const double want = 20 * std::log10 (0.5 / std::sqrt (2.0));
        worst = std::max ({ worst, std::abs (lo - want), std::abs (hi - want) });
        char b[64]; std::snprintf (b, sizeof b, " %gHz:%.3f..%.3f", f, lo, hi); txt += b;
    }
    testkit::check (worst < 0.2, "sine of peak 0.5 reads its RMS (-9.03 dB) within 0.2 dB, steadily", "dB%s", txt.c_str());
}

//======================================================================================================================
static void testEngineScenario()
{
    std::printf ("\nProcessor scenario (V6): 2 kHz tone, threshold -30 dB, ratio inf (1e6), range -9 dB, attack 2 ms\n");
    const auto s = make (-30, -9, 1e6, 6, false, 2, 150);
    DynamicBand loud, quiet; loud.prepare (48000); quiet.prepare (48000); loud.setSettings (s); quiet.setSettings (s);
    for (int i = 0; i < 19200; ++i)
    {
        const double v = std::sin (kTwoPi * 2000 * i / 48000.0);
        loud.process (0.5 * v); quiet.process (0.005 * v);
    }
    testkit::check (std::abs (loud.offsetDb() + 9) < 0.01 && quiet.offsetDb() == 0.0, "loud tone -> full range, quiet tone -> 0",
                    "loud %.3f dB (level %.1f dB), quiet %.3f dB (level %.1f dB)", loud.offsetDb(), loud.levelDb(), quiet.offsetDb(), quiet.levelDb());
}

//======================================================================================================================
static void testSafety()
{
    std::printf ("\nNaN safety, determinism, real-time safety, CPU\n");
    {
        // non-finite samples act exactly like silence and leave no trace
        const auto s = make (-40, -12, 4, 6, false, 1, 50);
        DynamicBand a, b; a.prepare (48000); b.prepare (48000); a.setSettings (s); b.setSettings (s);
        const double bad[] = { std::numeric_limits<double>::quiet_NaN(), std::numeric_limits<double>::infinity(), -std::numeric_limits<double>::infinity() };
        long diff = 0; bool finite = true;
        for (int i = 0; i < 2 * 48000; ++i)
        {
            const double x = 0.3 * std::sin (kTwoPi * 440 * i / 48000.0);
            const bool corrupt = (i / 1000) % 7 == 3;
            const double oa = a.process (corrupt ? bad[i % 3] : x), ob = b.process (corrupt ? 0.0 : x);
            if (oa != ob) ++diff;
            finite = finite && std::isfinite (oa) && std::isfinite (a.levelDb());
        }
        testkit::check (finite && diff == 0, "NaN / +-Inf input behaves exactly as silence", "finite %s, %ld samples differ from the zero-fed twin", finite ? "yes" : "NO", diff);
    }
    {
        DynSettings s;
        s.thresholdDb = std::numeric_limits<double>::quiet_NaN(); s.rangeDb = std::numeric_limits<double>::infinity();
        s.ratio = std::numeric_limits<double>::quiet_NaN(); s.attackMs = -1; s.releaseMs = std::numeric_limits<double>::quiet_NaN(); s.kneeDb = -5;
        DynamicBand d; d.prepare (std::numeric_limits<double>::quiet_NaN()); d.setSettings (s);
        bool finite = true;
        for (int i = 0; i < 48000; ++i) finite = finite && std::isfinite (d.process (i % 2 ? 1e30 : -1e300));
        const double st = DynamicBand::staticOffset (s, std::numeric_limits<double>::quiet_NaN());
        const double inf = std::numeric_limits<double>::infinity();
        const double upInf = DynamicBand::staticOffset (make (-30, -9, 4, 6, false), inf), downInf = DynamicBand::staticOffset (make (-30, -9, 4, 6, true), inf);
        const double upNeg = DynamicBand::staticOffset (make (-30, -9, 4, 6, false), -inf), downNeg = DynamicBand::staticOffset (make (-30, -9, 4, 6, true), -inf);
        testkit::check (finite && std::isfinite (st) && std::isfinite (d.levelDb()) && upInf == -9 && downInf == 0 && upNeg == 0 && downNeg == -9,
                        "non-finite settings / sample rate / levels and 1e300 input stay finite",
                        "offset %.3f dB, level %.1f dB; staticOffset: NaN level %.1f, +inf %.1f / %.1f, -inf %.1f / %.1f dB (above / below)",
                        d.offsetDb(), d.levelDb(), st, upInf, downInf, upNeg, downNeg);
    }
    {
        // deterministic: two instances and a reset instance agree bit for bit
        const auto s = make (-35, 8, 2.5, 9, true, 3, 70);
        DynamicBand a, b; a.prepare (44100); b.prepare (44100); a.setSettings (s); b.setSettings (s);
        std::mt19937 rng (9); testkit::Normal<double> g (0.0, 0.1);
        std::vector<double> xs (44100 * 2), first (xs.size());
        for (auto& x : xs) x = g (rng) * (rng() % 4 == 0 ? 0.01 : 1.0);
        long diff = 0;
        for (size_t i = 0; i < xs.size(); ++i) { first[i] = a.process (xs[i]); if (first[i] != b.process (xs[i])) ++diff; }
        a.reset();
        for (size_t i = 0; i < xs.size(); ++i) if (a.process (xs[i]) != first[i]) ++diff;
        testkit::check (diff == 0, "deterministic (twin instance, and after reset)", "%ld differing samples", diff);
    }
    {
        gAllocs = 0; gCounting = true;
        DynamicBand d; d.prepare (96000);
        double acc = 0;
        for (int i = 0; i < 96000; ++i)
        {
            if (i % 256 == 0) d.setSettings (make (-40 + (i % 7), -12, 4, 6, (i / 256) % 2 == 0, 1 + i % 13, 50));
            acc += d.process (0.1 * std::sin (i * 0.01)) + d.levelDb() + d.offsetDb();
        }
        d.reset();
        acc += DynamicBand::staticOffset (make (-20, -6, 4, 6, false), -10);
        gCounting = false;
        testkit::check (gAllocs.load() == 0 && std::isfinite (acc), "no allocation (prepare, setSettings, process, reset, readouts)", "%lld allocations", gAllocs.load());
    }
    {
        // CPU: 24 dynamic bands at 48 kHz, worst case = every sample inside the knee / slope region (needs a log)
        const double scale = testkit::cpuGateScale();
        auto cpu = [] (double levelDb, double seconds) {
            std::array<DynamicBand, 24> bands;
            for (auto& b : bands) { b.prepare (48000); b.setSettings (make (-40, -30, 4, 6, false)); }
            std::vector<double> x (48000);
            for (size_t i = 0; i < x.size(); ++i) x[i] = dbToAmp (levelDb) * std::sqrt (2.0) * std::sin (kTwoPi * 1000 * (double) i / 48000) + 1e-3 * std::sin ((double) i);
            double acc = 0;
            const double t = testkit::timeIt ([&] {
                for (int rep = 0; rep < (int) seconds; ++rep)
                    for (auto& b : bands) for (double v : x) acc += b.process (v);
            });
            return std::isfinite (acc) ? 100.0 * t / seconds : 1e9;
        };
        const double worst = cpu (-28, 10), idle = cpu (-90, 10);
        testkit::check (worst < 3.0 * scale, "CPU, 24 bands at 48 kHz on the slope (log every sample): < 3 % of a core",
                        "%.3f %% (below threshold: %.3f %%; gate %.1f %%)", worst, idle, 3.0 * scale);
    }
}

int main()
{
    std::printf ("DynamicBand\n");
    testStaticCurve();
    testTimeConstants();
    testSampleRates();
    testOvershootAndBias();
    testSilence();
    testSettingsChanges();
    testLevelReadout();
    testEngineScenario();
    testSafety();
    return testkit::summary();
}
