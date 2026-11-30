#pragma once

// Deterministic synthetic programme material for CHARM tests and demo renders (pure C++).

#include <cmath>
#include <cstdint>
#include <vector>

namespace sig
{
using Vec = std::vector<float>;
constexpr double kPi = 3.14159265358979323846;

struct Rng
{
    uint32_t s;
    explicit Rng (uint32_t seed) : s (seed ? seed : 1u) {}
    float uni() { s ^= s << 13; s ^= s >> 17; s ^= s << 5; return (float) (s >> 8) * (1.0f / 16777216.0f) * 2.0f - 1.0f; }
};

/** Kick/snare/hat loop at `bpm` (16th-note grid). */
inline Vec drums (double sr, double seconds, double bpm, uint32_t seed = 1, float gain = 0.5f)
{
    Vec v ((size_t) (sr * seconds), 0.0f);
    Rng rng (seed);
    const double sixteenth = 60.0 / bpm / 4.0;
    const int steps = (int) (seconds / sixteenth);
    for (int s = 0; s < steps; ++s)
    {
        const size_t at = (size_t) (s * sixteenth * sr);
        const int pos = s % 16;
        const bool kick = pos == 0 || pos == 6 || pos == 8 || pos == 11;
        const bool snare = pos == 4 || pos == 12;
        for (size_t i = 0; at + i < v.size() && i < (size_t) (0.4 * sr); ++i)
        {
            const double t = (double) i / sr;
            float x = 0.0f;
            if (kick) x += (float) (0.9 * std::sin (2.0 * kPi * (50.0 * t + 90.0 * (1.0 - std::exp (-t * 30.0)) / 30.0)) * std::exp (-t * 9.0));
            if (snare) x += (float) ((0.45 * rng.uni() * std::exp (-t * 22.0)) + 0.3 * std::sin (2.0 * kPi * 185.0 * t) * std::exp (-t * 30.0));
            if (t < 0.05) x += (float) (0.12 * rng.uni() * std::exp (-t * 90.0) * (pos % 2 == 0 ? 1.0 : 0.6));
            v[at + i] += gain * x;
        }
    }
    return v;
}

/** Vocal-like line: glottal pulses with vibrato through three formant resonators, syllabic envelope. */
inline Vec vocal (double sr, double seconds, uint32_t seed = 3, float gain = 0.35f)
{
    Vec v ((size_t) (sr * seconds), 0.0f);
    Rng rng (seed);
    const double notes[] = { 196.0, 220.0, 246.9, 220.0, 174.6, 196.0, 261.6, 246.9 };
    const double formants[3][3] = { { 700, 1220, 2600 }, { 400, 2000, 2550 }, { 300, 870, 2250 } };
    double phase = 0.0;
    struct Res { double b0, a1, a2, z1 = 0, z2 = 0; };
    Res res[3] {};
    int vowel = -1;
    for (size_t i = 0; i < v.size(); ++i)
    {
        const double t = (double) i / sr;
        const int syl = (int) (t / 0.42);
        const double inSyl = t - syl * 0.42;
        const double env = inSyl < 0.34 ? std::sin (kPi * std::min (1.0, inSyl / 0.34)) : 0.0;
        if (syl % 3 != vowel)
        {
            vowel = syl % 3;
            for (int k = 0; k < 3; ++k)
            {
                const double f = formants[vowel][k], bw = 80.0 + 40.0 * k;
                const double r = std::exp (-kPi * bw / sr);
                res[k].a1 = -2.0 * r * std::cos (2.0 * kPi * f / sr);
                res[k].a2 = r * r;
                res[k].b0 = (1.0 - r) * (k == 0 ? 1.0 : 0.6);
            }
        }
        const double f0 = notes[(syl / 2) % 8] * (1.0 + 0.012 * std::sin (2.0 * kPi * 5.5 * t));
        phase += f0 / sr;
        double src = 0.0;
        if (phase >= 1.0) { phase -= 1.0; src = 1.0; }
        src += 0.02 * rng.uni();
        double y = 0.0;
        for (auto& r : res) { const double o = r.b0 * src - r.a1 * r.z1 - r.a2 * r.z2; r.z2 = r.z1; r.z1 = o; y += o; }
        v[i] = gain * (float) (y * env * 6.0);
    }
    return v;
}

/** Plucked guitar strums (Karplus-Strong). */
inline Vec guitar (double sr, double seconds, uint32_t seed = 5, float gain = 0.4f)
{
    Vec v ((size_t) (sr * seconds), 0.0f);
    Rng rng (seed);
    const double chord[] = { 82.4, 123.5, 164.8, 207.7, 246.9, 329.6 };
    for (double start = 0.0; start < seconds; start += 1.0)
        for (int s = 0; s < 6; ++s)
        {
            const size_t at = (size_t) ((start + 0.012 * s) * sr);
            const int period = (int) (sr / chord[s]);
            std::vector<float> line ((size_t) period);
            for (auto& x : line) x = rng.uni();
            for (size_t i = 0; at + i < v.size() && i < (size_t) (sr * 1.6); ++i)
            {
                const size_t k = i % (size_t) period, k1 = (i + 1) % (size_t) period;
                const float y = line[k];
                line[k] = 0.996f * 0.5f * (line[k] + line[k1]);
                v[at + i] += gain * 0.3f * y;
            }
        }
    return v;
}

/** Sustained detuned-saw pad, low-passed. */
inline Vec pad (double sr, double seconds, float gain = 0.25f)
{
    Vec v ((size_t) (sr * seconds), 0.0f);
    const double chord[] = { 130.8, 164.8, 196.0, 246.9 };
    double ph[8] = {};
    double lp = 0.0;
    const double a = std::exp (-2.0 * kPi * 1800.0 / sr);
    for (size_t i = 0; i < v.size(); ++i)
    {
        const double t = (double) i / sr;
        double x = 0.0;
        for (int k = 0; k < 8; ++k)
        {
            ph[k] += chord[k / 2] * (k % 2 ? 1.004 : 0.996) / sr;
            if (ph[k] >= 1.0) ph[k] -= 1.0;
            x += 2.0 * ph[k] - 1.0;
        }
        lp = x + (lp - x) * a;
        v[i] = gain * (float) (lp * 0.18 * std::min (1.0, t / 0.8));
    }
    return v;
}

/** Bass line (sine + soft saw). */
inline Vec bass (double sr, double seconds, double bpm = 120.0, float gain = 0.4f)
{
    Vec v ((size_t) (sr * seconds), 0.0f);
    const double notes[] = { 55.0, 55.0, 65.4, 49.0 };
    double ph = 0.0;
    const double eighth = 60.0 / bpm / 2.0;
    for (size_t i = 0; i < v.size(); ++i)
    {
        const double t = (double) i / sr;
        const int step = (int) (t / eighth);
        const double inStep = t - step * eighth;
        ph += notes[(step / 4) % 4] / sr;
        if (ph >= 1.0) ph -= 1.0;
        const double env = std::exp (-inStep * 4.0);
        v[i] = gain * (float) ((std::sin (2.0 * kPi * ph) + 0.25 * (2.0 * ph - 1.0)) * env);
    }
    return v;
}

inline Vec add (const Vec& a, const Vec& b)
{
    Vec v (std::max (a.size(), b.size()), 0.0f);
    for (size_t i = 0; i < a.size(); ++i) v[i] += a[i];
    for (size_t i = 0; i < b.size(); ++i) v[i] += b[i];
    return v;
}

inline Vec fullMix (double sr, double seconds, double bpm = 120.0)
{
    return add (add (drums (sr, seconds, bpm, 9, 0.35f), bass (sr, seconds, bpm, 0.3f)),
                add (pad (sr, seconds, 0.18f), vocal (sr, seconds, 4, 0.25f)));
}
} // namespace sig
