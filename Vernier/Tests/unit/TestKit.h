#pragma once

// Minimal measurement-oriented unit-test kit for VERNIER DSP modules (pure C++17).
//   CHECK(cond, "what", detailPrintfFormat, ...)  -> prints PASS/FAIL line, counts failures
//   return testkit::summary();                   -> process exit code

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <ctime>
#include <random>
#include <vector>

namespace testkit
{
/** CPU gates are specified for a quiet machine; shared CI runners set AUDIOQ_CPU_GATE_SCALE (1..4) for headroom. */
inline double cpuGateScale()
{
    if (const char* e = std::getenv ("AUDIOQ_CPU_GATE_SCALE"))
    {
        const double v = std::atof (e);
        if (v >= 1.0 && v <= 4.0) return v;
    }
    return 1.0;
}

inline int& failures() { static int f = 0; return f; }
inline int& passes()   { static int p = 0; return p; }

inline void check (bool ok, const char* what, const char* fmt = "", ...)
{
    (ok ? passes() : failures())++;
    char buf[512] = {};
    va_list args;
    va_start (args, fmt);
    std::vsnprintf (buf, sizeof (buf), fmt, args);
    va_end (args);
    std::printf ("  [%s] %-64s %s\n", ok ? "PASS" : "FAIL", what, buf);
}

inline int summary()
{
    std::printf ("\n%d passed, %d failed\n", passes(), failures());
    return failures() == 0 ? 0 : 1;
}

using Vec = std::vector<float>;
constexpr double kPi = 3.14159265358979323846;

inline Vec sine (double sr, double hz, double seconds, float amp = 0.5f)
{
    Vec v ((size_t) (sr * seconds));
    for (size_t i = 0; i < v.size(); ++i) v[i] = amp * (float) std::sin (2.0 * kPi * hz * (double) i / sr);
    return v;
}

/** Portable distributions for test material. std::mt19937 is fully specified by the standard, but
    std::*_distribution is implementation-defined: MSVC and libstdc++ turn the same seed into different noise, so
    CI on Windows would test different audio than Linux. These drop-in replacements (same call syntax: d (rng))
    give identical sequences on every compiler. */
template <typename G> inline double canonical53 (G& g)   // [0, 1) with 53 random bits from two 32-bit draws
{
    const uint64_t a = (uint64_t) (g() & 0xFFFFFFFFu) >> 5, b = (uint64_t) (g() & 0xFFFFFFFFu) >> 6;
    return (double) (a * 67108864ull + b) * (1.0 / 9007199254740992.0);
}
template <typename T> struct UniformReal
{
    T lo, hi;
    UniformReal (T a, T b) : lo (a), hi (b) {}
    template <typename G> T operator() (G& g) { return lo + (hi - lo) * (T) canonical53 (g); }
};
template <typename T> struct UniformInt
{
    T lo, hi;
    UniformInt (T a, T b) : lo (a), hi (b) {}
    template <typename G> T operator() (G& g)
    {
        const double span = (double) hi - (double) lo + 1.0;
        return (T) std::min ((double) hi, (double) lo + std::floor (canonical53 (g) * span));
    }
};
template <typename T> struct Normal   // Box-Muller, both outputs used
{
    T mean, sd;
    Normal (T m, T s) : mean (m), sd (s) {}
    template <typename G> T operator() (G& g)
    {
        if (haveSpare) { haveSpare = false; return mean + sd * spare; }
        double u1 = canonical53 (g);
        while (u1 <= 1.0e-300) u1 = canonical53 (g);
        const double u2 = canonical53 (g);
        const double r = std::sqrt (-2.0 * std::log (u1)), ang = 6.283185307179586 * u2;
        spare = (T) (r * std::sin (ang)); haveSpare = true;
        return mean + sd * (T) (r * std::cos (ang));
    }
private:
    T spare {};
    bool haveSpare = false;
};

inline Vec noise (double sr, double seconds, float amp = 0.3f, unsigned seed = 1)
{
    std::mt19937 rng (seed);
    Normal<float> nd (0.0f, 1.0f);
    Vec v ((size_t) (sr * seconds));
    for (auto& x : v) x = amp * nd (rng);
    return v;
}

inline Vec impulse (double sr, double seconds, size_t at = 0, float amp = 1.0f)
{
    Vec v ((size_t) (sr * seconds), 0.0f);
    if (at < v.size()) v[at] = amp;
    return v;
}

inline double rms (const Vec& v, size_t a = 0, size_t b = (size_t) -1)
{
    b = std::min (b, v.size());
    double e = 0;
    for (size_t i = a; i < b; ++i) e += (double) v[i] * v[i];
    return b > a ? std::sqrt (e / (double) (b - a)) : 0.0;
}

inline double peak (const Vec& v)
{
    double p = 0;
    for (auto x : v) p = std::max (p, (double) std::abs (x));
    return p;
}

inline bool finite (const Vec& v)
{
    for (auto x : v) if (! std::isfinite (x)) return false;
    return true;
}

inline double db (double x) { return 20.0 * std::log10 (std::max (x, 1e-30)); }

/** Magnitude of frequency `hz` in v[a, b) (Goertzel, Hann-windowed, amplitude-normalised). */
inline double toneAmplitude (const Vec& v, double sr, double hz, size_t a, size_t b)
{
    b = std::min (b, v.size());
    const size_t n = b - a;
    double sr0 = 0, si0 = 0, wsum = 0;
    for (size_t i = 0; i < n; ++i)
    {
        const double w = 0.5 - 0.5 * std::cos (2.0 * kPi * (double) i / (double) n);
        const double ph = 2.0 * kPi * hz * (double) i / sr;
        sr0 += w * v[a + i] * std::cos (ph);
        si0 += w * v[a + i] * std::sin (ph);
        wsum += w;
    }
    return 2.0 * std::sqrt (sr0 * sr0 + si0 * si0) / wsum;
}

/** RT60 from an impulse response by Schroeder backward integration (fit -5..-25 dB). */
inline double rt60 (const Vec& ir, double sr)
{
    std::vector<double> sch (ir.size(), 0.0);
    double acc = 0;
    for (size_t i = ir.size(); i-- > 0;) { acc += (double) ir[i] * ir[i]; sch[i] = acc; }
    if (acc <= 0) return 0;
    double sx = 0, sy = 0, sxx = 0, sxy = 0; int n = 0;
    for (size_t i = 0; i < ir.size(); ++i)
    {
        const double d = 10.0 * std::log10 (sch[i] / acc + 1e-30);
        if (d <= -5.0 && d >= -25.0) { const double t = (double) i / sr; sx += t; sy += d; sxx += t * t; sxy += t * d; ++n; }
    }
    if (n < 8) return 0;
    const double slope = (n * sxy - sx * sy) / (n * sxx - sx * sx);
    return slope < 0 ? -60.0 / slope : 0;
}

/** Dominant frequency of v[a,b) by FFT-free autocorrelation peak picking (for pitch checks). */
inline double dominantFrequency (const Vec& v, double sr, size_t a, size_t b, double fmin = 50, double fmax = 4000)
{
    double best = 0, bestHz = 0;
    for (double hz = fmin; hz <= fmax; hz *= 1.0005)
    {
        const double m = toneAmplitude (v, sr, hz, a, b);
        if (m > best) { best = m; bestHz = hz; }
    }
    return bestHz;
}

/** Seconds of CPU time the calling thread has used (wall time on Windows, whose thread clock ticks in 15.6 ms
    steps). A CPU gate must not count the time the thread spent waiting for a core behind other jobs. */
inline double threadSeconds()
{
#if defined (CLOCK_THREAD_CPUTIME_ID)
    timespec ts {};
    if (clock_gettime (CLOCK_THREAD_CPUTIME_ID, &ts) == 0)
        return (double) ts.tv_sec + (double) ts.tv_nsec * 1.0e-9;
#endif
    return std::chrono::duration<double> (std::chrono::steady_clock::now().time_since_epoch()).count();
}

/** CPU seconds spent in f() (see threadSeconds). */
template <typename F> double timeIt (F&& f)
{
    const double t0 = threadSeconds();
    f();
    return threadSeconds() - t0;
}
} // namespace testkit
