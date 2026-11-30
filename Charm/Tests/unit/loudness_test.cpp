// CHARM - LoudnessMeter / AutoGain unit tests (pure C++17).
//   g++ -std=c++17 -O2 -Wall -Wextra -Wshadow -pthread -I Source/dsp -I Tests/unit Tests/unit/loudness_test.cpp

#include "Loudness.h"
#include "TestKit.h"

#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <new>
#include <random>

// ------------------------------------------------------------------ allocation counter (real-time checks)
// (noinline keeps GCC from pairing the inlined malloc/free with new/delete expressions in its warnings)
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

using testkit::Vec;

namespace
{
constexpr double kTestPi = 3.14159265358979323846;

Vec sineAt (double sr, double hz, double seconds, double dbfs)
{
    const double amp = std::pow (10.0, dbfs / 20.0);   // peak amplitude: a full-scale sine is 0 dBFS
    Vec v ((size_t) (sr * seconds));
    for (size_t i = 0; i < v.size(); ++i) v[i] = (float) (amp * std::sin (2.0 * kTestPi * hz * (double) i / sr));
    return v;
}

/** Feeds blocks of 512 and returns the final short-term reading. mode: 0 L only, 1 R only, 2 both, 3 mono API */
float measure (double sr, const Vec& x, int mode)
{
    charm::LoudnessMeter m;
    m.prepare (sr);
    Vec zero (x.size(), 0.0f);
    for (size_t off = 0; off < x.size(); off += 512)
    {
        const int n = (int) std::min<size_t> (512, x.size() - off);
        switch (mode)
        {
            case 0:  m.process (x.data() + off, zero.data() + off, n); break;
            case 1:  m.process (zero.data() + off, x.data() + off, n); break;
            case 2:  m.process (x.data() + off, x.data() + off, n); break;
            default: m.processMono (x.data() + off, n); break;
        }
    }
    return m.shortTermLufs();
}

/** Decorrelated stereo pink-ish noise (Voss-free: 3 one-pole sum approximation), RMS normalised. */
void pinkish (double sr, double seconds, unsigned seed, float rmsDb, Vec& l, Vec& r)
{
    std::mt19937 rng (seed);
    std::normal_distribution<float> nd (0.0f, 1.0f);
    const size_t n = (size_t) (sr * seconds);
    l.assign (n, 0.0f); r.assign (n, 0.0f);
    for (int ch = 0; ch < 2; ++ch)
    {
        Vec& v = ch == 0 ? l : r;
        double b0 = 0, b1 = 0, b2 = 0;
        for (size_t i = 0; i < n; ++i)
        {
            const double w = nd (rng);
            b0 = 0.99765 * b0 + w * 0.0990460;
            b1 = 0.96300 * b1 + w * 0.2965164;
            b2 = 0.57000 * b2 + w * 1.0526913;
            v[i] = (float) (b0 + b1 + b2 + w * 0.1848);
        }
        const double g = std::pow (10.0, rmsDb / 20.0) / testkit::rms (v);
        for (auto& s : v) s = (float) (s * g);
    }
}

/** A stand-in "effect": gain + a gentle low-pass tilt, stereo. */
struct FakeEffect
{
    float gain = 0.5f;
    charm::OnePole lp[2];
    void prepare (float sr) { lp[0].setCutoff (3000.0f, sr); lp[1].setCutoff (3000.0f, sr); }
    void process (const float* inL, const float* inR, float* outL, float* outR, int n)
    {
        for (int i = 0; i < n; ++i)
        {
            outL[i] = gain * (0.6f * inL[i] + 0.4f * lp[0].process (inL[i]));
            outR[i] = gain * (0.6f * inR[i] + 0.4f * lp[1].process (inR[i]));
        }
    }
};
} // namespace

int main()
{
    std::printf ("LoudnessMeter / AutoGain\n");

    // -------------------------------------------------------------- coefficients vs. BS.1770-4 tables (48 kHz)
    {
        const auto p = charm::LoudnessMeter::preFilterCoeffs (48000.0);
        const auto h = charm::LoudnessMeter::rlbCoeffs (48000.0);
        const double e1 = std::max ({ std::abs (p.b0 - 1.53512485958697), std::abs (p.b1 + 2.69169618940638),
                                      std::abs (p.b2 - 1.19839281085285), std::abs (p.a1 + 1.69065929318241),
                                      std::abs (p.a2 - 0.73248077421585) });
        const double e2 = std::max ({ std::abs (h.b0 - 1.0), std::abs (h.b1 + 2.0), std::abs (h.b2 - 1.0),
                                      std::abs (h.a1 + 1.99004745483398), std::abs (h.a2 - 0.99007225036621) });
        testkit::check (e1 < 1.0e-9, "48 kHz pre-filter == BS.1770-4 table", "max |err| %.2e", e1);
        testkit::check (e2 < 1.0e-9, "48 kHz RLB high-pass == BS.1770-4 table", "max |err| %.2e", e2);

        // the K-weighting curve must be the same analog shape at every rate (well below Nyquist)
        double worst = 0;
        for (double fs : { 44100.0, 88200.0, 96000.0, 192000.0 })
            for (double hz : { 20.0, 50.0, 100.0, 500.0, 1000.0, 2000.0, 4000.0, 8000.0 })
            {
                const double a = 20 * std::log10 (charm::LoudnessMeter::kWeightingMagnitude (hz, fs));
                const double b = 20 * std::log10 (charm::LoudnessMeter::kWeightingMagnitude (hz, 48000.0));
                worst = std::max (worst, std::abs (a - b));
            }
        testkit::check (worst < 0.05, "K-weighting identical across fs (20 Hz..8 kHz)", "max dev %.4f dB", worst);
    }

    // -------------------------------------------------------------- 1 kHz reference readings
    for (double sr : { 44100.0, 48000.0, 96000.0 })
    {
        const Vec s20 = sineAt (sr, 1000.0, 2.0, -20.0);
        const Vec s23 = sineAt (sr, 1000.0, 2.0, -23.0);
        const float lOnly = measure (sr, s20, 0), rOnly = measure (sr, s20, 1), mono = measure (sr, s20, 3);
        const float both23 = measure (sr, s23, 2), both20 = measure (sr, s20, 2);
        char what[128];
        std::snprintf (what, sizeof (what), "%.1f kHz: 1 kHz -20 dBFS in L -> -23.0 LUFS", sr / 1000);
        testkit::check (std::abs (lOnly + 23.0f) <= 0.3f, what, "%.3f LUFS", lOnly);
        std::snprintf (what, sizeof (what), "%.1f kHz: 1 kHz -20 dBFS in R -> -23.0 LUFS", sr / 1000);
        testkit::check (std::abs (rOnly + 23.0f) <= 0.3f, what, "%.3f LUFS", rOnly);
        std::snprintf (what, sizeof (what), "%.1f kHz: 1 kHz -20 dBFS mono -> -23.0 LUFS", sr / 1000);
        testkit::check (std::abs (mono + 23.0f) <= 0.3f, what, "%.3f LUFS", mono);
        std::snprintf (what, sizeof (what), "%.1f kHz: 1 kHz -23 dBFS L+R (EBU 3341 #1) -> -23.0", sr / 1000);
        testkit::check (std::abs (both23 + 23.0f) <= 0.3f, what, "%.3f LUFS", both23);
        std::snprintf (what, sizeof (what), "%.1f kHz: 1 kHz -20 dBFS L+R -> -20.0 (powers add)", sr / 1000);
        testkit::check (std::abs (both20 + 20.0f) <= 0.3f, what, "%.3f LUFS", both20);

        const float l100 = measure (sr, sineAt (sr, 100.0, 2.0, -20.0), 2);
        const float l10k = measure (sr, sineAt (sr, 10000.0, 2.0, -20.0), 2);
        const double expect100 = 20 * std::log10 (charm::LoudnessMeter::kWeightingMagnitude (100.0, sr))
                               - 20 * std::log10 (charm::LoudnessMeter::kWeightingMagnitude (1000.0, sr));
        std::snprintf (what, sizeof (what), "%.1f kHz: 100 Hz reads lower than 1 kHz (K-weighting)", sr / 1000);
        testkit::check (l100 < both20 - 0.5f && std::abs ((l100 - both20) - expect100) < 0.05, what,
                        "100 Hz %.2f vs 1 kHz %.2f LUFS (diff %.2f, curve %.2f dB)", l100, both20, l100 - both20, expect100);
        std::snprintf (what, sizeof (what), "%.1f kHz: 10 kHz reads higher (shelf)", sr / 1000);
        testkit::check (l10k > both20 + 2.0f, what, "10 kHz %.2f LUFS (+%.2f dB)", l10k, l10k - both20);
    }

    // -------------------------------------------------------------- 400 ms window behaviour
    {
        const double sr = 48000.0;
        charm::LoudnessMeter m;
        m.prepare (sr);
        const Vec tone = sineAt (sr, 1000.0, 0.4, -20.0);
        const Vec zeros ((size_t) (sr * 0.2), 0.0f);
        m.processMono (tone.data(), (int) tone.size());
        const float atFull = m.shortTermLufs();
        m.processMono (zeros.data(), (int) zeros.size());
        const float halfWay = m.shortTermLufs();
        m.processMono (zeros.data(), (int) zeros.size());
        const float after = m.shortTermLufs();
        testkit::check (std::abs (atFull + 23.0f) < 0.1f, "400 ms tone fills the window", "%.3f LUFS", atFull);
        testkit::check (std::abs (halfWay - (atFull - 3.01f)) < 0.1f, "200 ms later the window is half full (-3 dB)", "%.3f LUFS", halfWay);
        testkit::check (after <= -60.0f, "400 ms later the tone has left the window", "%.1f LUFS", after);
        testkit::check (std::abs (m.windowSeconds() - 0.4) < 1e-9, "window length", "%.4f s", m.windowSeconds());

        charm::LoudnessMeter s;
        s.prepare (44100.0);
        const Vec silence (44100, 0.0f);
        s.process (silence.data(), silence.data(), (int) silence.size());
        testkit::check (s.shortTermLufs() == charm::LoudnessMeter::kFloorLufs, "silence reads the floor", "%.1f LUFS", s.shortTermLufs());

        Vec bad (4800, 0.1f); bad[100] = std::numeric_limits<float>::quiet_NaN();
        s.process (bad.data(), bad.data(), (int) bad.size());
        s.process (tone.data(), tone.data(), (int) tone.size());
        testkit::check (std::isfinite (s.shortTermLufs()), "recovers from a NaN sample", "%.2f LUFS", s.shortTermLufs());
    }

    // -------------------------------------------------------------- real-time safety + cost
    {
        const double sr = 48000.0;
        charm::LoudnessMeter m;
        m.prepare (sr);
        charm::AutoGain ag;
        ag.prepare (sr, 256);
        Vec l, r;
        pinkish (sr, 2.0, 3, -20.0f, l, r);
        gAllocs = 0; gCountAllocs = true;
        const double t = testkit::timeIt ([&]
        {
            for (int rep = 0; rep < 5; ++rep)
                for (size_t off = 0; off + 256 <= l.size(); off += 256)
                {
                    m.process (l.data() + off, r.data() + off, 256);
                    ag.update (m.shortTermLufs(), m.shortTermLufs() - 1.0f, 256);
                    ag.apply (l.data() + off, r.data() + off, 256);
                }
        });
        gCountAllocs = false;
        testkit::check (gAllocs.load() == 0, "process/update/apply allocate nothing", "%ld allocations", gAllocs.load());
        const double cpu = t / 10.0 * 100.0;   // 10 s of stereo audio processed
        testkit::check (cpu < 1.0 * testkit::cpuGateScale(), "meter + auto-gain CPU at 48 kHz stereo", "%.3f %% of one core", cpu);
    }

    // -------------------------------------------------------------- AutoGain convergence / hold / clamp
    auto runAutoGain = [] (double sr, float effectGain, int blockMode, float& gainAt5, float& gainAt8,
                           float& expectedDb, float& heldDrift, bool& frozenInSilence, float& maxAbsDb)
    {
        Vec inL, inR;
        pinkish (sr, 8.0, 11, -18.0f, inL, inR);
        const size_t n = inL.size();
        Vec outL (n), outR (n);
        FakeEffect fx; fx.gain = effectGain; fx.prepare ((float) sr);
        fx.process (inL.data(), inR.data(), outL.data(), outR.data(), (int) n);

        // expected make-up gain = loudness difference over the whole steady signal
        charm::LoudnessMeter refIn, refOut;
        refIn.prepare (sr, 4.0); refOut.prepare (sr, 4.0);
        refIn.process (inL.data() + n / 2, inR.data() + n / 2, (int) (n / 2));
        refOut.process (outL.data() + n / 2, outR.data() + n / 2, (int) (n / 2));
        expectedDb = charm::clampf (refIn.shortTermLufs() - refOut.shortTermLufs(), -12.0f, 12.0f);

        charm::LoudnessMeter mi, mo;
        mi.prepare (sr); mo.prepare (sr);
        charm::AutoGain ag;
        ag.prepare (sr, 512);
        std::mt19937 rng (5);
        std::uniform_int_distribution<int> bs (1, 1024);
        maxAbsDb = 0;
        size_t off = 0;
        gainAt5 = 0;
        while (off < n)
        {
            const int b = (int) std::min<size_t> (blockMode == 0 ? 512 : (size_t) bs (rng), n - off);
            mi.process (inL.data() + off, inR.data() + off, b);
            mo.process (outL.data() + off, outR.data() + off, b);
            ag.update (mi.shortTermLufs(), mo.shortTermLufs(), b);
            maxAbsDb = std::max (maxAbsDb, std::abs (ag.gainDb()));
            off += (size_t) b;
            if (gainAt5 == 0 && off >= (size_t) (5.0 * sr)) gainAt5 = ag.gainDb();
        }
        gainAt8 = ag.gainDb();

        // input stops: once the input reading falls below -50 LUFS the gain must hold exactly
        const Vec silence ((size_t) (sr * 5.0), 0.0f);
        float maxDrift = 0, heldAt = 0;
        bool allFrozen = true, holding = false;
        for (size_t o = 0; o < silence.size(); o += 512)
        {
            const int b = (int) std::min<size_t> (512, silence.size() - o);
            mi.process (silence.data() + o, silence.data() + o, b);
            mo.process (silence.data() + o, silence.data() + o, b);
            ag.update (mi.shortTermLufs(), mo.shortTermLufs(), b);
            if (! holding && ag.frozen()) { holding = true; heldAt = ag.gainDb(); }
            if (holding) maxDrift = std::max (maxDrift, std::abs (ag.gainDb() - heldAt));
            if (o > (size_t) (0.5 * sr)) allFrozen = allFrozen && ag.frozen();
        }
        maxDrift = std::max (maxDrift, std::abs (heldAt - gainAt8) > 0.05f ? 1.0f : 0.0f);   // the 0.4 s fade-out must not move it either
        heldDrift = maxDrift;
        frozenInSilence = allFrozen;
    };

    for (int blockMode = 0; blockMode < 2; ++blockMode)
    {
        float g5, g8, expect, drift, maxAbs; bool frozen;
        runAutoGain (48000.0, 0.5f, blockMode, g5, g8, expect, drift, frozen, maxAbs);
        const char* tag = blockMode == 0 ? "512-sample blocks" : "random block sizes";
        char what[128];
        std::snprintf (what, sizeof (what), "AutoGain within 0.5 dB after 5 s (%s)", tag);
        testkit::check (std::abs (g5 - expect) < 0.5f, what, "gain %.2f dB, expected %.2f dB", g5, expect);
        std::snprintf (what, sizeof (what), "AutoGain within 0.1 dB after 8 s (%s)", tag);
        testkit::check (std::abs (g8 - expect) < 0.1f, what, "gain %.2f dB, expected %.2f dB", g8, expect);
        std::snprintf (what, sizeof (what), "AutoGain holds while the input is silent (%s)", tag);
        testkit::check (drift < 1.0e-6f && frozen, what, "drift %.6f dB over 5 s, frozen=%d", drift, (int) frozen);
    }
    {
        float g5, g8, expect, drift, maxAbs; bool frozen;
        runAutoGain (44100.0, 0.1f, 0, g5, g8, expect, drift, frozen, maxAbs);   // ~ -20 dB effect
        testkit::check (std::abs (g8 - 12.0f) < 0.1f && maxAbs <= 12.0001f, "AutoGain clamps at +12 dB", "gain %.2f dB (needed %.1f), max %.2f", g8, expect, maxAbs);
        runAutoGain (96000.0, 1.8f, 0, g5, g8, expect, drift, frozen, maxAbs);   // louder effect -> cut
        testkit::check (expect < -3.0f && std::abs (g8 - expect) < 0.1f, "AutoGain cuts a louder output (96 kHz)", "gain %.2f dB, expected %.2f dB", g8, expect);
    }
    {
        // time constant: from 0 dB to a 6 dB step, ~63 % after tau (+ meter latency)
        charm::AutoGain ag;
        ag.prepare (48000.0, 480);
        int blocks = 0;
        while (ag.gainDb() < 6.0f * 0.632f && blocks < 10000) { ag.update (-20.0f, -26.0f, 480); ++blocks; }
        const float tauMeasured = (float) blocks * 480.0f / 48000.0f;
        testkit::check (std::abs (tauMeasured - 1.5f) < 0.05f, "AutoGain time constant ~1.5 s", "%.3f s", tauMeasured);
        ag.update (-60.0f, -80.0f, 480);
        testkit::check (ag.frozen(), "AutoGain frozen below -50 LUFS input", "gain %.2f dB", ag.gainDb());
    }

    return testkit::summary();
}
