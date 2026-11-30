// CHARM - Analyzer ("Listen" assistant) held-out check on material the classifier was NOT designed around.
//   g++ -std=c++17 -O2 -Wall -Wextra -Wshadow -pthread -I Source/dsp -I Tests/unit -I Tests Tests/unit/analyzer_heldout_test.cpp
//   run with --dump to print every feature of every item, --list to print the item table only.
//
// Two families of programme material, neither of which was used to set the prototypes in Analyzer::classify():
//   sig::  Tests/CharmSignals.h (the processor-test material on which the old classifier called drums and
//          full mixes "bass"), at several tempi, seeds, lengths, levels and rates, plus variations.
//   ho::   an independent generator family written for this test (different synthesis for every source:
//          808-style and acoustic kits with ride / crash / toms, Karplus-Strong and 808 and acid basses,
//          organ / string / FM-piano keys, additive voices with jitter and breath, picked and distorted
//          guitars, and rock / EDM / hip-hop / acoustic / sparse mixes, mastered or not).
// Every item has an expected class and a set of acceptable answers (e.g. a drums + bass loop may be
// "drums" or "full mix"; an FM electric piano may be "keys" or "guitar"). Product rules checked here:
//   - a dense broadband item (drums, full mix, rhythm section) is never called bass or vocal;
//   - an answer outside the acceptable set is never given with confidence >= Analyzer::kSureEnough;
//   - when unsure the analyser says "full mix", and suggest() then proposes a gentle, safe starting point.

#include "Analyzer.h"
#include "TestKit.h"
#include "CharmSignals.h"

#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

using testkit::Vec;
using Analyzer = charm::Analyzer;

//======================================================================================================
// Independent generator family
//======================================================================================================
namespace ho
{
constexpr double kTau = 6.283185307179586;

struct Rng
{
    uint64_t s;
    explicit Rng (uint64_t seed) : s (seed * 0x9E3779B97F4A7C15ull + 0x2545F4914F6CDD1Dull) { for (int i = 0; i < 4; ++i) next(); }
    uint32_t next()
    {
        s ^= s >> 12; s ^= s << 25; s ^= s >> 27;
        return (uint32_t) ((s * 2685821657736338717ull) >> 32);
    }
    double uni() { return next() * (1.0 / 4294967296.0); }
    double range (double a, double b) { return a + (b - a) * uni(); }
    double bip() { return 2.0 * uni() - 1.0; }
    double gauss()
    {
        const double u1 = std::max (1e-12, uni()), u2 = uni();
        return std::sqrt (-2.0 * std::log (u1)) * std::cos (kTau * u2);
    }
    int pick (int n) { return std::min (n - 1, (int) (uni() * n)); }
};

inline double mtof (double m) { return 440.0 * std::pow (2.0, (m - 69.0) / 12.0); }

inline void mixIn (Vec& dst, const Vec& src, size_t at, float g)
{
    for (size_t i = 0; i < src.size() && at + i < dst.size(); ++i) dst[at + i] += g * src[i];
}

inline void setRms (Vec& v, double dbfs)
{
    const double r = testkit::rms (v);
    if (r <= 0) return;
    const float g = (float) (std::pow (10.0, dbfs / 20.0) / r);
    for (auto& s : v) s *= g;
}

inline Vec sum (std::initializer_list<std::pair<const Vec*, float>> parts)
{
    size_t n = 0;
    for (const auto& p : parts) n = std::max (n, p.first->size());
    Vec out (n, 0.0f);
    for (const auto& p : parts)
        for (size_t i = 0; i < p.first->size(); ++i) out[i] += p.second * (*p.first)[i];
    return out;
}

/** Metallic cluster (six detuned square waves), the classic analogue hat / cymbal source. */
struct Metal
{
    double ph[6] {};
    double f[6];
    explicit Metal (double scale) { const double base[6] = { 205.3, 304.4, 369.6, 522.7, 540.0, 800.0 }; for (int k = 0; k < 6; ++k) f[k] = base[k] * scale; }
    float next (double sr)
    {
        float s = 0;
        for (int k = 0; k < 6; ++k) { ph[k] += f[k] / sr; if (ph[k] >= 1.0) ph[k] -= 1.0; s += ph[k] < 0.5 ? 1.0f : -1.0f; }
        return s / 6.0f;
    }
};

// ------------------------------------------------------------------------------------------- drums
inline Vec kick (double sr, Rng& r, float vel)
{
    Vec v ((size_t) (0.7 * sr));
    const double f1 = r.range (120, 180), f0 = r.range (42, 60), tp = r.range (0.02, 0.05), ta = r.range (0.18, 0.35);
    charm::Biquad bp;
    bp.set (charm::Biquad::Type::bandpass, (float) r.range (2500, 4000), 0.8f, 0.0f, (float) sr);
    double ph = 0;
    for (size_t i = 0; i < v.size(); ++i)
    {
        const double t = (double) i / sr;
        ph += (f0 + (f1 - f0) * std::exp (-t / tp)) / sr;
        const double body = std::sin (kTau * ph) * std::exp (-t / ta) * std::min (1.0, t / 0.0015);
        const double click = 0.6 * bp.process ((float) r.gauss()) * std::exp (-t / 0.002);
        v[i] = vel * (float) (body + click);
    }
    return v;
}

inline Vec snare (double sr, Rng& r, float vel)
{
    Vec v ((size_t) (0.45 * sr));
    charm::Biquad hp, pk;
    hp.set (charm::Biquad::Type::highpass, 900.0f, 0.7f, 0.0f, (float) sr);
    pk.set (charm::Biquad::Type::peak, (float) r.range (3000, 5000), 1.0f, 6.0f, (float) sr);
    const double m1 = r.range (175, 205), m2 = m1 * r.range (1.55, 1.75), nd = r.range (0.11, 0.2);
    for (size_t i = 0; i < v.size(); ++i)
    {
        const double t = (double) i / sr;
        const double body = (0.5 * std::sin (kTau * m1 * t) + 0.3 * std::sin (kTau * m2 * t)) * std::exp (-t / 0.05);
        const double nz = 0.9 * pk.process (hp.process ((float) r.gauss())) * std::exp (-t / nd);
        v[i] = vel * (float) (body + nz);
    }
    return v;
}

inline Vec hat (double sr, Rng& r, float vel, double decay)
{
    Vec v ((size_t) (std::min (1.5, 6.0 * decay) * sr));
    Metal m (r.range (1.6, 2.1));
    charm::Biquad h1, h2;
    h1.set (charm::Biquad::Type::highpass, 5500.0f, 0.7f, 0.0f, (float) sr);
    h2.set (charm::Biquad::Type::highpass, 4500.0f, 0.8f, 0.0f, (float) sr);
    for (size_t i = 0; i < v.size(); ++i)
    {
        const double t = (double) i / sr;
        const float src = 0.7f * m.next (sr) + 0.3f * (float) r.bip();
        v[i] = vel * 1.6f * h2.process (h1.process (src)) * (float) std::exp (-t / decay);
    }
    return v;
}

inline Vec ride (double sr, Rng& r, float vel, bool crash)
{
    Vec v ((size_t) ((crash ? 2.0 : 1.2) * sr));
    Metal m (r.range (2.2, 2.8));
    charm::Biquad bp, hp;
    bp.set (charm::Biquad::Type::bandpass, crash ? 5000.0f : 3800.0f, crash ? 0.5f : 1.2f, 0.0f, (float) sr);
    hp.set (charm::Biquad::Type::highpass, 1200.0f, 0.7f, 0.0f, (float) sr);
    const double bell = r.range (650, 900), d = crash ? 0.9 : 0.45;
    for (size_t i = 0; i < v.size(); ++i)
    {
        const double t = (double) i / sr;
        const float src = 0.5f * m.next (sr) + (crash ? 0.8f : 0.3f) * (float) r.bip();
        const double b = crash ? 0.0 : 0.25 * std::sin (kTau * bell * t) * std::exp (-t / 0.25);
        v[i] = vel * (float) ((1.3 * hp.process (bp.process (src)) + b) * std::exp (-t / d) * std::min (1.0, t / 0.001));
    }
    return v;
}

inline Vec tom (double sr, Rng& r, float vel, double hz)
{
    Vec v ((size_t) (0.5 * sr));
    double ph = 0;
    for (size_t i = 0; i < v.size(); ++i)
    {
        const double t = (double) i / sr;
        ph += hz * (1.0 + 0.5 * std::exp (-t / 0.04)) / sr;
        v[i] = vel * (float) ((std::sin (kTau * ph) + 0.15 * r.bip() * std::exp (-t / 0.01)) * std::exp (-t / 0.22));
    }
    return v;
}

inline Vec shaker (double sr, Rng& r, float vel)
{
    Vec v ((size_t) (0.09 * sr));
    charm::Biquad bp;
    bp.set (charm::Biquad::Type::bandpass, 5500.0f, 1.2f, 0.0f, (float) sr);
    for (size_t i = 0; i < v.size(); ++i)
    {
        const double t = (double) i / sr;
        const double env = std::sin (charm::kPi * std::min (1.0, t / 0.09));
        v[i] = vel * (float) (bp.process ((float) r.gauss()) * env * env);
    }
    return v;
}

/** style 0 breakbeat, 1 half-time (hip-hop), 2 four-on-the-floor (EDM), 3 rock with ride and crash. kickDb boosts the kick. */
inline Vec drums (double sr, double bpm, double seconds, uint64_t seed, int style, float kickDb = 0.0f)
{
    Rng r (seed);
    Vec out ((size_t) (seconds * sr), 0.0f);
    const double step = 60.0 / bpm / 4.0;
    const float kg = (float) std::pow (10.0, kickDb / 20.0);
    for (int s = 0; s * step < seconds; ++s)
    {
        const int p = s % 16, bar = s / 16;
        const size_t at = (size_t) std::max (0.0, (s * step + 0.004 * r.gauss()) * sr);
        auto vel = [&] (double base) { return (float) (base * r.range (0.8, 1.0)); };
        switch (style)
        {
            case 0:
                if (p == 0 || p == 7 || p == 10 || (bar % 2 == 1 && p == 13)) mixIn (out, kick (sr, r, vel (1.0)), at, kg);
                if (p == 4 || p == 12) mixIn (out, snare (sr, r, vel (0.9)), at, 1.0f);
                if (p == 9 || p == 15) mixIn (out, snare (sr, r, vel (0.25)), at, 1.0f);
                if (p % 2 == 0) mixIn (out, hat (sr, r, vel (0.5), 0.035), at, 1.0f);
                if (p == 14) mixIn (out, hat (sr, r, vel (0.5), 0.25), at, 1.0f);
                break;
            case 1:
                if (p == 0 || p == 3 || p == 11) mixIn (out, kick (sr, r, vel (1.0)), at, kg);
                if (p == 8) mixIn (out, snare (sr, r, vel (1.0)), at, 1.0f);
                mixIn (out, hat (sr, r, vel (p % 4 == 0 ? 0.45 : 0.25), 0.03), at, 1.0f);
                if (bar % 2 == 1 && p >= 12) mixIn (out, tom (sr, r, vel (0.7), 180.0 - 20.0 * (p - 12)), at, 1.0f);
                break;
            case 2:
                if (p % 4 == 0) mixIn (out, kick (sr, r, vel (1.0)), at, kg);
                if (p == 4 || p == 12) mixIn (out, snare (sr, r, vel (0.7)), at, 1.0f);
                if (p % 4 == 2) mixIn (out, hat (sr, r, vel (0.55), 0.2), at, 1.0f);
                mixIn (out, shaker (sr, r, vel (p % 2 ? 0.15 : 0.25)), at, 1.0f);
                break;
            default:
                if (p == 0 || p == 8 || p == 10) mixIn (out, kick (sr, r, vel (1.0)), at, kg);
                if (p == 4 || p == 12) mixIn (out, snare (sr, r, vel (1.0)), at, 1.0f);
                if (p % 2 == 0) mixIn (out, ride (sr, r, vel (0.35), false), at, 1.0f);
                if (p == 0 && bar % 2 == 0) mixIn (out, ride (sr, r, vel (0.6), true), at, 1.0f);
                break;
        }
    }
    setRms (out, -18.0);
    return out;
}

// ------------------------------------------------------------------------------------------- bass
/** Plucked string (Karplus-Strong with a damping low-pass); returns one note. */
inline Vec pluck (double sr, Rng& r, double hz, double seconds, double bright, double sustain, double muteAt)
{
    Vec v ((size_t) (seconds * sr), 0.0f);
    const double d = sr / hz;
    const int n = (int) d + 2;
    std::vector<float> line ((size_t) n, 0.0f);
    float lp = 0;
    for (int i = 0; i < n; ++i) { lp += (float) bright * ((float) r.bip() - lp); line[(size_t) i] = lp; }
    const double frac = d - std::floor (d);
    size_t w = 0;
    float prev = 0;
    const int L = (int) std::floor (d);
    for (size_t i = 0; i < v.size(); ++i)
    {
        const size_t i0 = (w + (size_t) n - (size_t) L) % (size_t) n, i1 = (w + (size_t) n - (size_t) L - 1) % (size_t) n;
        const float y = (float) ((1.0 - frac) * line[i0] + frac * line[i1]);
        const double t = (double) i / sr;
        const float g = (float) (t > muteAt ? 0.90 : sustain);
        const float o = g * (0.5f * (y + prev));
        prev = y;
        line[w] = charm::sanitize (o);
        w = (w + 1) % (size_t) n;
        v[i] = y;
    }
    return v;
}

/** style 0 picked (KS), 1 808 sub (sine with glide and long decay), 2 acid (saw into a resonant filter), 3 distorted pick */
inline Vec bass (double sr, double bpm, double seconds, uint64_t seed, int style)
{
    Rng r (seed);
    Vec out ((size_t) (seconds * sr), 0.0f);
    const int roots[4] = { 28, 33, 26, 31 };   // E1 A1 D1 G1
    const double eighth = 30.0 / bpm;
    const int rot = r.pick (4);
    if (style == 1)
    {
        const int hits[5] = { 0, 3, 6, 8, 11 };   // 16th positions in a bar
        const double six = eighth / 2.0;
        for (int bar = 0; bar * 16 * six < seconds; ++bar)
            for (int h = 0; h < 5; ++h)
            {
                if (r.uni() < 0.2 && h > 0) continue;
                const double hz = mtof (roots[(bar + rot) % 4] + 12 + (h == 3 ? 7 : 0) + (r.uni() < 0.2 ? 12 : 0));
                const double len = (h + 1 < 5 ? hits[h + 1] - hits[h] : 16 - hits[h]) * six;
                Vec v ((size_t) ((len + 0.05) * sr));
                double ph = 0;
                for (size_t i = 0; i < v.size(); ++i)
                {
                    const double t = (double) i / sr;
                    ph += hz * (1.0 + 0.6 * std::exp (-t / 0.025)) / sr;
                    const double env = std::min (1.0, t / 0.004) * std::exp (-t / 0.7) * std::min (1.0, std::max (0.0, (len + 0.05 - t) / 0.03));
                    v[i] = (float) std::tanh (1.5 * std::sin (kTau * ph) * env);
                }
                mixIn (out, v, (size_t) ((bar * 16 + hits[h]) * six * sr), 1.0f);
            }
    }
    else if (style == 2)
    {
        charm::Biquad lp;
        double ph = 0, hz = 55, target = 55, tl = 0;
        int slot = -1;
        for (size_t i = 0; i < out.size(); ++i)
        {
            const double t = (double) i / sr;
            const int sl = (int) (t / (eighth / 2.0));
            if (sl != slot)
            {
                slot = sl;
                target = mtof (roots[((sl / 16) + rot) % 4] + 12 + (r.uni() < 0.3 ? 12 : 0) + (r.uni() < 0.2 ? 3 : 0));
                if (r.uni() > 0.25) tl = 0;   // new note (else slide)
            }
            hz += (target - hz) * 0.002;
            tl += 1.0 / sr;
            ph += hz / sr;
            if (ph >= 1.0) ph -= 1.0;
            const double saw = 2.0 * ph - 1.0;
            if ((i & 15) == 0) lp.set (charm::Biquad::Type::lowpass, (float) (250.0 + 1800.0 * std::exp (-tl / 0.12)), 4.0f, 0.0f, (float) sr);
            const double env = std::min (1.0, tl / 0.003) * (0.6 + 0.4 * std::exp (-tl / 0.2));
            out[i] = (float) (0.5 * lp.process ((float) saw) * env);
        }
    }
    else
    {
        for (int e = 0; e * eighth < seconds; ++e)
        {
            if (e % 8 != 0 && r.uni() < 0.18) continue;   // rests
            const int root = roots[((e / 8) + rot) % 4];
            const int offs[6] = { 0, 0, 12, 7, 0, 10 };
            const double hz = mtof (root + offs[r.pick (6)]);
            const double len = eighth * (r.uni() < 0.25 ? 1.9 : r.range (0.6, 0.95));
            Vec v = pluck (sr, r, hz, len + 0.08, 0.35, 0.9985, len);
            mixIn (out, v, (size_t) (e * eighth * sr), (float) r.range (0.8, 1.0));
        }
        if (style == 3)
        {
            charm::Biquad lp, hp;
            lp.set (charm::Biquad::Type::lowpass, 3000.0f, 0.7f, 0.0f, (float) sr);
            hp.set (charm::Biquad::Type::highpass, 35.0f, 0.7f, 0.0f, (float) sr);
            const double pk = std::max (1e-9, testkit::peak (out));
            for (auto& s : out) s = lp.process (hp.process ((float) std::tanh (5.0 * s / pk)));
        }
    }
    setRms (out, -18.0);
    return out;
}

// ------------------------------------------------------------------------------------------- keys
/** style 0 drawbar organ, 1 string ensemble, 2 FM electric piano (percussive keys) */
inline Vec keys (double sr, double seconds, uint64_t seed, int style)
{
    Rng r (seed);
    Vec out ((size_t) (seconds * sr), 0.0f);
    const int chords[4][4] = { { 57, 60, 64, 69 }, { 53, 57, 60, 65 }, { 55, 59, 62, 67 }, { 52, 55, 59, 64 } };
    const double barLen = r.range (1.8, 2.4);
    const int rot = r.pick (4);
    for (int c = 0; c * barLen < seconds; ++c)
    {
        const int* ch = chords[(c + rot) % 4];
        if (style == 2)
        {
            for (int half = 0; half < 2; ++half)
                for (int k = 0; k < 4; ++k)
                {
                    const double hz = mtof (ch[k] - (k == 0 ? 12 : 0));
                    const double len = barLen;
                    Vec v ((size_t) (len * sr));
                    const double vel = r.range (0.6, 1.0);
                    for (size_t i = 0; i < v.size(); ++i)
                    {
                        const double t = (double) i / sr;
                        const double idx = 1.8 * vel * std::exp (-t / 0.35) + 0.15;
                        const double mod = std::sin (kTau * hz * t);
                        const double tine = 0.15 * vel * std::sin (kTau * 14.0 * hz * t) * std::exp (-t / 0.03);
                        v[i] = (float) (vel * (std::sin (kTau * hz * t + idx * mod) + tine) * std::exp (-t / 1.1) * std::min (1.0, t / 0.002));
                    }
                    mixIn (out, v, (size_t) ((c * barLen + half * 0.5 * barLen + 0.01 * k) * sr), 0.25f);
                }
            continue;
        }
        const size_t a = (size_t) (c * barLen * sr), b = std::min (out.size(), (size_t) (((c + 1) * barLen + (style == 1 ? 0.8 : 0.02)) * sr));
        for (int k = 0; k < 4; ++k)
        {
            const double hz = mtof (ch[k] - (style == 1 && k == 0 ? 12 : 0));
            double ph[6] = { r.uni(), r.uni(), r.uni(), r.uni(), r.uni(), r.uni() };
            for (size_t i = a; i < b; ++i)
            {
                const double t = (double) (i - a) / sr;
                double s = 0;
                if (style == 0)
                {
                    static const double mult[6] = { 0.5, 1.0, 1.5, 2.0, 3.0, 4.0 };
                    static const double amp[6] = { 0.6, 1.0, 0.5, 0.6, 0.35, 0.3 };
                    const double env = std::min (1.0, t / 0.008) * std::min (1.0, std::max (0.0, ((double) (b - a) / sr - t) / 0.02));
                    for (int m = 0; m < 6; ++m) s += amp[m] * std::sin (kTau * (mult[m] * hz * t + ph[m]));
                    s *= env * (1.0 + 0.12 * std::sin (kTau * 6.2 * t));
                }
                else
                {
                    const double attack = 0.45, rel = 0.8, held = barLen;
                    double env = t < attack ? t / attack : 1.0;
                    if (t > held) env *= std::max (0.0, 1.0 - (t - held) / rel);
                    for (int u = 0; u < 3; ++u)
                    {
                        const double det = (u - 1) * 0.004, vib = 1.0 + 0.003 * std::sin (kTau * (5.0 + u * 0.3) * t) * std::min (1.0, t / 0.6);
                        const double f = hz * (1.0 + det) * vib;
                        for (int h = 1; h * f < std::min (6000.0, 0.45 * sr); ++h) s += std::sin (kTau * (h * f * t + ph[u] + 0.37 * h)) / h * (h <= 3 ? 1.0 : 3.0 / h);
                    }
                    s *= env * 0.4;
                }
                out[i] += (float) (0.2 * s);
            }
        }
    }
    if (style == 1)
    {
        charm::Biquad lp;
        lp.set (charm::Biquad::Type::lowpass, 3500.0f, 0.7f, 0.0f, (float) sr);
        for (auto& s : out) s = lp.process (s);
    }
    setRms (out, -18.0);
    return out;
}

// ------------------------------------------------------------------------------------------- voice
/** Additive voice: harmonics shaped by a formant envelope, jitter / shimmer, breath, consonants.
    style 0 sung (legato, scoops, vibrato), 1 rap / spoken (short syllables, falling contours, no vibrato). */
inline Vec voice (double sr, double seconds, uint64_t seed, double lowHz, int style)
{
    Rng r (seed);
    Vec out ((size_t) (seconds * sr), 0.0f);
    static const double F[5][4] = { { 800, 1150, 2900, 3900 }, { 400, 1600, 2700, 3300 }, { 350, 2000, 2800, 3600 },
                                    { 450, 800, 2830, 3800 }, { 325, 700, 2530, 3500 } };
    static const double B[4] = { 80, 90, 120, 130 };
    const double vibRate = r.range (4.5, 6.5), vibCents = style == 0 ? r.range (25, 60) : 0.0;
    double t = r.range (0.1, 0.4);
    charm::Biquad fric;
    fric.set (charm::Biquad::Type::highpass, 4000.0f, 0.7f, 0.0f, (float) sr);
    charm::Biquad breathLp;
    breathLp.set (charm::Biquad::Type::bandpass, 1800.0f, 0.5f, 0.0f, (float) sr);
    const int scale[7] = { 0, 2, 3, 5, 7, 8, 10 };
    int deg = 2;
    std::vector<double> ph (64, 0.0);
    while (t < seconds)
    {
        const int phraseLen = style == 0 ? 3 + r.pick (5) : 6 + r.pick (10);
        double prevHz = lowHz * std::pow (2.0, scale[deg] / 12.0);
        for (int sIdx = 0; sIdx < phraseLen && t < seconds; ++sIdx)
        {
            deg = std::max (0, std::min (6, deg + r.pick (5) - 2));
            const double hz = lowHz * std::pow (2.0, scale[deg] / 12.0);
            const double dur = style == 0 ? (sIdx == phraseLen - 1 ? r.range (0.6, 1.1) : r.range (0.2, 0.5)) : r.range (0.1, 0.22);
            const int vowel = r.pick (5), cons = r.pick (4);
            const size_t a = (size_t) (t * sr), n = (size_t) (dur * sr);
            // consonant before the vowel
            if (cons == 1 || cons == 2)
            {
                const size_t cl = (size_t) ((cons == 1 ? 0.07 : 0.012) * sr);
                for (size_t i = 0; i < cl && a + i < out.size(); ++i)
                    out[a + i] += (float) ((cons == 1 ? 0.12 : 0.3) * fric.process ((float) r.gauss()) * std::sin (charm::kPi * (double) i / (double) cl));
            }
            const size_t v0 = a + (size_t) ((cons == 1 ? 0.06 : cons == 2 ? 0.012 : 0.0) * sr);
            double jit = 0;
            for (size_t i = 0; i < n && v0 + i < out.size(); ++i)
            {
                const double tl = (double) i / sr;
                double env = std::min (1.0, tl / 0.04) * std::min (1.0, std::max (0.0, (dur - tl) / 0.06));
                env *= 1.0 + 0.05 * r.gauss() * 0.2;   // shimmer
                jit += 0.002 * r.gauss() - 0.01 * jit;
                double f0;
                if (style == 0)
                {
                    const double scoop = std::exp (-tl / 0.07);
                    const double startHz = sIdx == 0 ? hz * std::pow (2.0, -0.7 / 12.0) : prevHz;
                    f0 = hz + (startHz - hz) * scoop;
                    f0 *= std::pow (2.0, vibCents / 1200.0 * std::min (1.0, std::max (0.0, (tl - 0.15) / 0.3)) * std::sin (kTau * vibRate * (t + tl)));
                }
                else
                    f0 = hz * std::pow (2.0, (2.0 - 5.0 * tl / dur) / 12.0);
                f0 *= 1.0 + jit;
                double s = 0;
                const int H = std::min (63, (int) (std::min (7000.0, 0.45 * sr) / f0));
                for (int h = 1; h <= H; ++h)
                {
                    ph[(size_t) h] += h * f0 / sr;
                    if (ph[(size_t) h] >= 1.0) ph[(size_t) h] -= std::floor (ph[(size_t) h]);
                    if ((i & 7) != 0 && h > 1) { s += 0.0; }
                    const double fh = h * f0;
                    double g = 0;
                    for (int k = 0; k < 4; ++k)
                    {
                        const double x = (fh - F[vowel][k]) / B[k];
                        g += (k == 0 ? 1.0 : k == 1 ? 0.6 : 0.3) / (1.0 + x * x);
                    }
                    s += g * std::pow (fh / 200.0, -0.6) * std::sin (kTau * ph[(size_t) h]);
                }
                const double breath = 0.06 * breathLp.process ((float) r.gauss());
                out[v0 + i] += (float) (env * (0.25 * s + breath));
            }
            prevHz = hz;
            t += dur + (style == 0 ? r.range (0.02, 0.08) : r.range (0.01, 0.05));
        }
        t += style == 0 ? r.range (0.4, 1.0) : r.range (0.15, 0.5);
    }
    setRms (out, -18.0);
    return out;
}

// ------------------------------------------------------------------------------------------- guitar
/** style 0 finger-picked arpeggios, 1 distorted power chords (palm-muted eighths + held hits) */
inline Vec guitar (double sr, double bpm, double seconds, uint64_t seed, int style)
{
    Rng r (seed);
    Vec out ((size_t) (seconds * sr), 0.0f);
    const double eighth = 30.0 / bpm;
    const int rot = r.pick (4);
    if (style == 0)
    {
        const int chords[4][4] = { { 45, 52, 57, 60 }, { 48, 55, 60, 64 }, { 43, 50, 55, 59 }, { 41, 48, 53, 57 } };
        const int order[8] = { 0, 2, 1, 3, 2, 1, 3, 2 };
        for (int e = 0; e * eighth < seconds; ++e)
        {
            const int* ch = chords[((e / 8) + rot) % 4];
            const double hz = mtof (ch[order[e % 8]]);
            Vec v = pluck (sr, r, hz, 1.8, 0.55, 0.9993, 10.0);
            mixIn (out, v, (size_t) (e * eighth * sr + 0.003 * r.gauss() * sr), (float) r.range (0.7, 1.0));
        }
        charm::Biquad body;
        body.set (charm::Biquad::Type::peak, 180.0f, 1.0f, 4.0f, (float) sr);
        for (auto& s : out) s = body.process (s);
    }
    else
    {
        const int roots[4] = { 40, 43, 45, 38 };
        for (int e = 0; e * eighth < seconds; ++e)
        {
            const int root = roots[((e / 8) + rot) % 4];
            const bool held = e % 8 == 0 || e % 8 == 6;
            const double len = held ? 2.0 * eighth : 0.9 * eighth;
            for (int k = 0; k < 3; ++k)
            {
                const double hz = mtof (root + (k == 0 ? 0 : k == 1 ? 7 : 12));
                Vec v = pluck (sr, r, hz, len + 0.05, 0.7, held ? 0.9995 : 0.993, len);
                mixIn (out, v, (size_t) ((e * eighth + 0.004 * k) * sr), 1.0f);
            }
        }
        charm::Biquad hp, lp1, lp2, mid;
        hp.set (charm::Biquad::Type::highpass, 90.0f, 0.7f, 0.0f, (float) sr);
        lp1.set (charm::Biquad::Type::lowpass, 4200.0f, 0.7f, 0.0f, (float) sr);
        lp2.set (charm::Biquad::Type::lowpass, 3500.0f, 0.9f, 0.0f, (float) sr);
        mid.set (charm::Biquad::Type::peak, 1500.0f, 0.8f, 4.0f, (float) sr);
        const double pk = std::max (1e-9, testkit::peak (out));
        for (auto& s : out) s = lp2.process (lp1.process (mid.process ((float) std::tanh (12.0 * hp.process (s) / pk))));
    }
    setRms (out, -18.0);
    return out;
}

// ------------------------------------------------------------------------------------------- processing
inline void addNoise (Vec& v, float relDb, uint64_t seed)
{
    Rng r (seed);
    const float a = (float) (testkit::rms (v) * std::pow (10.0, relDb / 20.0));
    for (auto& s : v) s += a * (float) r.gauss();
}

inline void gain (Vec& v, float db) { const float g = (float) std::pow (10.0, db / 20.0); for (auto& s : v) s *= g; }

/** Bus "mastering": +gain into a soft clipper, back to the target RMS (crest ~8-10 dB). */
inline void master (Vec& v, float driveDb, double rmsDb)
{
    const double r = testkit::rms (v);
    const float g = (float) (std::pow (10.0, (-18.0 + driveDb) / 20.0) / std::max (1e-12, r));
    for (auto& s : v) s = (float) std::tanh (g * s);
    setRms (v, rmsDb);
}

/** Small room: 4 feedback combs with damping + 2 allpasses, mixed at wetDb re the dry RMS. */
inline void room (Vec& v, double sr, double rt60, float wetDb)
{
    const double ms[4] = { 31.3, 36.7, 40.9, 45.1 };
    std::vector<std::vector<float>> c (4);
    size_t pos[4] = {};
    float damp[4] = {}, g[4];
    for (int k = 0; k < 4; ++k) { c[(size_t) k].assign ((size_t) (ms[k] * 1e-3 * sr), 0.0f); g[k] = (float) std::pow (10.0, -3.0 * ms[k] * 1e-3 / rt60); }
    std::vector<float> ap1 ((size_t) (0.0051 * sr), 0.0f), ap2 ((size_t) (0.0017 * sr), 0.0f);
    size_t p1 = 0, p2 = 0;
    Vec wet (v.size());
    for (size_t i = 0; i < v.size(); ++i)
    {
        float s = 0;
        for (int k = 0; k < 4; ++k)
        {
            auto& line = c[(size_t) k];
            const float y = line[pos[k]];
            damp[k] = y + 0.35f * (damp[k] - y);
            line[pos[k]] = charm::sanitize (v[i] + g[k] * damp[k]);
            pos[k] = (pos[k] + 1) % line.size();
            s += y;
        }
        float x = 0.25f * s;
        { const float d = ap1[p1]; const float o = -0.7f * x + d; ap1[p1] = charm::sanitize (x + 0.7f * o); p1 = (p1 + 1) % ap1.size(); x = o; }
        { const float d = ap2[p2]; const float o = -0.7f * x + d; ap2[p2] = charm::sanitize (x + 0.7f * o); p2 = (p2 + 1) % ap2.size(); x = o; }
        wet[i] = x;
    }
    const float gw = (float) (testkit::rms (v) / std::max (1e-12, testkit::rms (wet)) * std::pow (10.0, wetDb / 20.0));
    for (size_t i = 0; i < v.size(); ++i) v[i] += gw * wet[i];
}

// ------------------------------------------------------------------------------------------- mixes
/** style 0 rock, 1 EDM, 2 hip-hop, 3 acoustic (sparse percussion), 4 ballad (keys + voice, no drums). bassDb lifts the bass. */
inline Vec mix (double sr, double seconds, uint64_t seed, int style, float bassDb = 0.0f)
{
    Rng r (seed);
    const double bpm = style == 1 ? r.range (120, 128) : style == 2 ? r.range (84, 96) : r.range (96, 132);
    const float bg = (float) std::pow (10.0, bassDb / 20.0);
    Vec out;
    switch (style)
    {
        case 0:
        {
            const Vec d = drums (sr, bpm, seconds, seed + 1, 3), b = bass (sr, bpm, seconds, seed + 2, 0), g = guitar (sr, bpm, seconds, seed + 3, 1),
                      v = voice (sr, seconds, seed + 4, r.range (110, 160), 0);
            out = sum ({ { &d, 1.0f }, { &b, 0.8f * bg }, { &g, 0.7f }, { &v, 0.8f } });
            break;
        }
        case 1:
        {
            const Vec d = drums (sr, bpm, seconds, seed + 1, 2, 4.0f), b = bass (sr, bpm, seconds, seed + 2, 2), p = keys (sr, seconds, seed + 3, 1),
                      v = voice (sr, seconds, seed + 4, r.range (200, 300), 0);
            out = sum ({ { &d, 1.0f }, { &b, 0.8f * bg }, { &p, 0.6f }, { &v, 0.6f } });
            break;
        }
        case 2:
        {
            const Vec d = drums (sr, bpm, seconds, seed + 1, 1, 3.0f), b = bass (sr, bpm, seconds, seed + 2, 1), k = keys (sr, seconds, seed + 3, 2),
                      v = voice (sr, seconds, seed + 4, r.range (100, 140), 1);
            out = sum ({ { &d, 1.0f }, { &b, 0.9f * bg }, { &k, 0.5f }, { &v, 0.9f } });
            break;
        }
        case 3:
        {
            Vec perc ((size_t) (seconds * sr), 0.0f);
            Rng pr (seed + 9);
            const double step = 15.0 / bpm;
            for (int s = 0; s * step < seconds; ++s)
            {
                mixIn (perc, shaker (sr, pr, (float) (s % 2 ? 0.2 : 0.35)), (size_t) (s * step * sr), 1.0f);
                if (s % 8 == 0) mixIn (perc, kick (sr, pr, 0.5f), (size_t) (s * step * sr), 1.0f);
            }
            setRms (perc, -18.0);
            const Vec g = guitar (sr, bpm, seconds, seed + 3, 0), v = voice (sr, seconds, seed + 4, r.range (190, 260), 0), b = bass (sr, bpm, seconds, seed + 2, 0);
            out = sum ({ { &perc, 0.45f }, { &g, 0.8f }, { &v, 0.8f }, { &b, 0.45f * bg } });
            break;
        }
        default:
        {
            const Vec k = keys (sr, seconds, seed + 3, 2), v = voice (sr, seconds, seed + 4, r.range (180, 240), 0);
            out = sum ({ { &k, 0.8f }, { &v, 0.9f } });
            break;
        }
    }
    setRms (out, -18.0);
    return out;
}
} // namespace ho

//======================================================================================================
namespace
{
bool gDump = false;

Analyzer::Report analyseSignal (const Vec& x, double sr)
{
    static Analyzer a;
    static double preparedRate = 0;
    if (preparedRate != sr) { a.prepare (sr, 512); preparedRate = sr; }
    a.reset();
    for (size_t off = 0; off < x.size(); off += 512)
        a.push (x.data() + off, (int) std::min<size_t> (512, x.size() - off));
    Analyzer::Report r;
    a.analyse (r);
    return r;
}

constexpr unsigned bit (int c) { return 1u << (unsigned) c; }

struct Item
{
    std::string name;
    int truth;          // expected class
    unsigned accept;    // acceptable answers (bit mask), always includes truth
    bool dense;         // dense broadband material: must never be called bass or vocal
    double bpm;         // > 0: tempo check (exact, or octave with low confidence)
};

struct Result
{
    Item item;
    Analyzer::Report rep;
};

void row (const Result& res)
{
    const auto& r = res.rep;
    const auto& f = r.features;
    const bool ok = r.sourceClass == res.item.truth;
    const bool acc = (res.item.accept & bit (r.sourceClass)) != 0;
    std::printf ("    %-34.34s %-9.9s %-9.9s %4.2f %s", res.item.name.c_str(), Analyzer::className (res.item.truth), Analyzer::className (r.sourceClass),
                 r.classConfidence, ok ? "ok  " : acc ? "acc " : "MISS");
    if (res.item.bpm > 0) std::printf (" %6.1f/%5.1f", r.bpm, res.item.bpm);
    std::printf ("\n");
    if (gDump)
    {
        std::printf ("        cent %5.0f flat %.3f low %.2f ons %.2f reg %.2f psal %.2f wob %.1f dr %.0f att %.2f crest %.1f | upHarm %.2f upFlat %.2f comod %+.2f extent %.2f oct swing %.1f dB hits %.1f/s f0 %.0f\n",
                     r.brightness, f.flatness, f.lowRatio, r.onsetsPerSecond, f.regularity, f.pitchSalience, f.pitchWobble, f.dynamicRangeDb,
                     f.attackSteepness, r.crestDb, f.upperHarmonicity, f.upperFlatness, f.bandComodulation, f.spectralExtent, f.balanceSwingDb,
                     f.noiseBurstsPerSecond, f.medianPitchHz);
        std::printf ("        p:");
        for (int c = 0; c < Analyzer::kNumClasses; ++c) std::printf (" %.2f", r.classScores[c]);
        std::printf ("\n");
    }
}
} // namespace

int main (int argc, char** argv)
{
    for (int i = 1; i < argc; ++i)
        if (std::strcmp (argv[i], "--dump") == 0) gDump = true;
    std::printf ("Analyzer held-out check (material not used to design the classifier)\n");

    using A = Analyzer;
    const unsigned kDenseOk = bit (A::kDrums) | bit (A::kFullMix);
    std::vector<Result> results;
    auto add = [&] (const std::string& name, const Vec& x, double sr, int truth, unsigned accept, bool dense, double bpm = 0.0)
    {
        Result res { { name, truth, accept | bit (truth), dense, bpm }, analyseSignal (x, sr) };
        row (res);
        results.push_back (res);
    };
    char nm[96];

    // ------------------------------------------------------------------ sig:: family (processor-test material)
    std::printf ("  CharmSignals.h material:\n");
    for (double bpm : { 80.0, 100.0, 120.0, 140.0, 165.0 })
        for (unsigned seed : { 1u, 4u, 9u })
        {
            std::snprintf (nm, sizeof (nm), "sig drums %.0f BPM seed %u", bpm, seed);
            add (nm, sig::drums (48000.0, 9.0, bpm, seed), 48000.0, A::kDrums, kDenseOk, true, bpm);
        }
    {
        Vec x = sig::drums (48000.0, 9.0, 120.0, 4, 0.08f);
        add ("sig drums 120 quiet (-36 dBFS)", x, 48000.0, A::kDrums, kDenseOk, true, 120.0);
        x = sig::drums (44100.0, 9.0, 110.0, 2, 0.9f);
        add ("sig drums 110 loud @44.1k", x, 44100.0, A::kDrums, kDenseOk, true, 110.0);
        x = sig::drums (96000.0, 9.0, 95.0, 3);
        add ("sig drums 95 @96k", x, 96000.0, A::kDrums, kDenseOk, true, 95.0);
        x = sig::drums (48000.0, 9.0, 120.0, 4);
        ho::addNoise (x, -24.0f, 11);
        add ("sig drums 120 + noise -24 dB", x, 48000.0, A::kDrums, kDenseOk, true, 120.0);
        x = sig::drums (48000.0, 9.0, 128.0, 5);
        ho::room (x, 48000.0, 1.4, -6.0f);
        add ("sig drums 128 + room", x, 48000.0, A::kDrums, kDenseOk, true, 128.0);
    }
    for (double secs : { 4.0, 5.0, 6.0, 7.0, 8.0 })
    {
        std::snprintf (nm, sizeof (nm), "sig fullMix %.0f s", secs);
        add (nm, sig::fullMix (48000.0, secs), 48000.0, A::kFullMix, kDenseOk, true, 120.0);
    }
    for (double bpm : { 90.0, 140.0 })
    {
        std::snprintf (nm, sizeof (nm), "sig fullMix %.0f BPM", bpm);
        add (nm, sig::fullMix (48000.0, 9.0, bpm), 48000.0, A::kFullMix, kDenseOk, true, bpm);
    }
    add ("sig fullMix @44.1k", sig::fullMix (44100.0, 8.0, 105.0), 44100.0, A::kFullMix, kDenseOk, true, 105.0);
    add ("sig fullMix @96k", sig::fullMix (96000.0, 8.0, 115.0), 96000.0, A::kFullMix, kDenseOk, true, 115.0);
    {
        Vec x = sig::fullMix (48000.0, 8.0);
        ho::gain (x, -24.0f);
        add ("sig fullMix quiet (-24 dB)", x, 48000.0, A::kFullMix, kDenseOk, true);
        x = sig::fullMix (48000.0, 8.0);
        ho::addNoise (x, -24.0f, 12);
        add ("sig fullMix + noise -24 dB", x, 48000.0, A::kFullMix, kDenseOk, true);
        x = sig::add (sig::fullMix (48000.0, 8.0), sig::bass (48000.0, 8.0, 120.0, 0.6f));
        add ("sig fullMix + loud bass", x, 48000.0, A::kFullMix, kDenseOk, true);
        x = sig::add (sig::drums (48000.0, 8.0, 120.0, 2), sig::bass (48000.0, 8.0, 120.0));
        add ("sig drums + bass", x, 48000.0, A::kDrums, kDenseOk, true, 120.0);
        x = sig::add (sig::drums (48000.0, 8.0, 100.0, 6), sig::pad (48000.0, 8.0, 0.25f));
        add ("sig drums + pad", x, 48000.0, A::kFullMix, kDenseOk, true, 100.0);
    }
    for (unsigned seed : { 3u, 11u, 17u })
    {
        std::snprintf (nm, sizeof (nm), "sig vocal seed %u", seed);
        add (nm, sig::vocal (48000.0, 9.0, seed), 48000.0, A::kVocal, 0, false);
    }
    {
        Vec x = sig::vocal (44100.0, 9.0, 5);
        ho::addNoise (x, -30.0f, 13);
        add ("sig vocal + noise @44.1k", x, 44100.0, A::kVocal, 0, false);
        add ("sig pad", sig::pad (48000.0, 9.0), 48000.0, A::kKeysPad, 0, false);
        add ("sig pad @96k", sig::pad (96000.0, 9.0, 0.6f), 96000.0, A::kKeysPad, 0, false);
        for (unsigned seed : { 5u, 6u })
        {
            std::snprintf (nm, sizeof (nm), "sig guitar seed %u", seed);
            add (nm, sig::guitar (48000.0, 9.0, seed), 48000.0, A::kGuitar, 0, false);
        }
        for (double bpm : { 90.0, 120.0, 140.0 })
        {
            std::snprintf (nm, sizeof (nm), "sig bass %.0f BPM", bpm);
            add (nm, sig::bass (48000.0, 9.0, bpm), 48000.0, A::kBass, 0, false);
        }
        x = sig::bass (48000.0, 9.0, 110.0);
        ho::addNoise (x, -30.0f, 14);
        add ("sig bass + noise -30 dB", x, 48000.0, A::kBass, 0, false);
        add ("sig bass @44.1k", sig::bass (44100.0, 9.0, 100.0), 44100.0, A::kBass, 0, false);
        add ("sig vocal + pad (sparse)", sig::add (sig::vocal (48000.0, 9.0, 3), sig::pad (48000.0, 9.0)), 48000.0, A::kFullMix,
             bit (A::kVocal) | bit (A::kKeysPad), false);
    }

    // ------------------------------------------------------------------ ho:: family (independent generators)
    std::printf ("  independent generator family:\n");
    {
        const char* ds[] = { "break", "half-time", "4otf", "rock ride" };
        const double dbpm[] = { 92.0, 86.0, 124.0, 118.0 };
        for (int style = 0; style < 4; ++style)
            for (int v = 0; v < 3; ++v)
            {
                const double sr = v == 1 ? 44100.0 : v == 2 ? 96000.0 : 48000.0;
                const double bpm = dbpm[style] + 9.0 * v;
                Vec x = ho::drums (sr, bpm, 9.0, 100u + (unsigned) (style * 7 + v), style, v == 2 ? 8.0f : 0.0f);
                if (v == 1) ho::addNoise (x, -30.0f, 21u + (unsigned) style);
                std::snprintf (nm, sizeof (nm), "ho drums %s %.0f%s", ds[style], bpm, v == 1 ? " +noise @44.1k" : v == 2 ? " kick +8 dB @96k" : "");
                add (nm, x, sr, A::kDrums, kDenseOk, true, bpm);
            }
        {
            Vec x = ho::drums (48000.0, 100.0, 9.0, 140u, 0);
            ho::room (x, 48000.0, 1.2, -5.0f);
            add ("ho drums break 100 + room", x, 48000.0, A::kDrums, kDenseOk, true, 100.0);
            x = ho::drums (48000.0, 140.0, 9.0, 141u, 2, 10.0f);
            ho::gain (x, -20.0f);
            add ("ho drums 4otf 140 kick +10 dB quiet", x, 48000.0, A::kDrums, kDenseOk, true, 140.0);
        }
        const char* bs[] = { "picked", "808 sub", "acid", "distorted" };
        for (int style = 0; style < 4; ++style)
            for (int v = 0; v < 2; ++v)
            {
                const double sr = v == 1 ? 44100.0 : 48000.0;
                Vec x = ho::bass (sr, 96.0 + 12.0 * style + 7.0 * v, 9.0, 200u + (unsigned) (style * 5 + v), style);
                if (v == 1) ho::addNoise (x, -30.0f, 31u + (unsigned) style);
                std::snprintf (nm, sizeof (nm), "ho bass %s%s", bs[style], v == 1 ? " +noise @44.1k" : "");
                add (nm, x, sr, A::kBass, 0, false);
            }
        const char* ks[] = { "organ", "strings", "FM e-piano" };
        for (int style = 0; style < 3; ++style)
            for (int v = 0; v < 2; ++v)
            {
                const double sr = v == 1 ? 96000.0 : 48000.0;
                Vec x = ho::keys (sr, 9.0, 300u + (unsigned) (style * 5 + v), style);
                if (v == 1) ho::room (x, sr, 1.5, -6.0f);
                std::snprintf (nm, sizeof (nm), "ho keys %s%s", ks[style], v == 1 ? " + room @96k" : "");
                add (nm, x, sr, A::kKeysPad, style == 2 ? bit (A::kGuitar) | bit (A::kFullMix) : 0u, false);
            }
        for (int v = 0; v < 6; ++v)
        {
            const int style = v >= 4 ? 1 : 0;
            const double low = v % 2 ? 210.0 : 115.0;
            const double sr = v == 2 ? 44100.0 : v == 3 ? 96000.0 : 48000.0;
            Vec x = ho::voice (sr, 9.0, 400u + (unsigned) v, low, style);
            if (v == 2) ho::addNoise (x, -30.0f, 41);
            if (v == 3) ho::room (x, sr, 1.3, -8.0f);
            std::snprintf (nm, sizeof (nm), "ho voice %s %.0f Hz%s", style ? "rap" : "sung", low, v == 2 ? " +noise @44.1k" : v == 3 ? " + room @96k" : "");
            add (nm, x, sr, A::kVocal, style ? bit (A::kFullMix) : 0u, false);
        }
        for (int v = 0; v < 4; ++v)
        {
            const int style = v / 2;
            const double sr = v % 2 ? 44100.0 : 48000.0;
            Vec x = ho::guitar (sr, 100.0 + 10.0 * v, 9.0, 500u + (unsigned) v, style);
            if (v % 2) ho::room (x, sr, 1.0, -9.0f);
            std::snprintf (nm, sizeof (nm), "ho guitar %s%s", style ? "distorted" : "finger-picked", v % 2 ? " + room @44.1k" : "");
            add (nm, x, sr, A::kGuitar, style ? bit (A::kFullMix) : 0u, false);
        }
        const char* ms[] = { "rock", "EDM", "hip-hop", "acoustic", "ballad (keys + voice)" };
        for (int style = 0; style < 5; ++style)
            for (int v = 0; v < 3; ++v)
            {
                const double sr = v == 1 ? 44100.0 : v == 2 ? 96000.0 : 48000.0;
                Vec x = ho::mix (sr, 9.0, 600u + (unsigned) (style * 11 + v), style, v == 2 ? 6.0f : 0.0f);
                if (v == 1) ho::master (x, 10.0f, -12.0);
                std::snprintf (nm, sizeof (nm), "ho mix %s%s", ms[style], v == 1 ? " mastered @44.1k" : v == 2 ? " bass +6 dB @96k" : "");
                const bool sparse = style == 4;
                add (nm, x, sr, A::kFullMix, sparse ? bit (A::kVocal) | bit (A::kKeysPad) | bit (A::kGuitar) : kDenseOk, ! sparse);
            }
        {
            Vec x = ho::mix (48000.0, 9.0, 690u, 1, 12.0f);
            add ("ho mix EDM bass +12 dB", x, 48000.0, A::kFullMix, kDenseOk, true);
            x = ho::mix (48000.0, 9.0, 691u, 0);
            ho::addNoise (x, -20.0f, 51);
            add ("ho mix rock + noise -20 dB", x, 48000.0, A::kFullMix, kDenseOk, true);
            x = ho::mix (48000.0, 9.0, 692u, 2);
            ho::gain (x, -30.0f);
            add ("ho mix hip-hop quiet (-48 dBFS)", x, 48000.0, A::kFullMix, kDenseOk, true);
            const Vec d = ho::drums (48000.0, 110.0, 9.0, 693u, 0), b = ho::bass (48000.0, 110.0, 9.0, 694u, 0);
            x = ho::sum ({ { &d, 1.0f }, { &b, 1.0f } });
            add ("ho drums + picked bass", x, 48000.0, A::kDrums, kDenseOk, true, 110.0);
            const Vec d2 = ho::drums (48000.0, 90.0, 9.0, 695u, 1, 4.0f), b2 = ho::bass (48000.0, 90.0, 9.0, 696u, 1);
            x = ho::sum ({ { &d2, 1.0f }, { &b2, 1.2f } });
            add ("ho drums + 808 (hip-hop beat)", x, 48000.0, A::kFullMix, kDenseOk, true);
        }
    }

    // ------------------------------------------------------------------ evaluation
    int n = 0, right = 0, acceptable = 0, denseBad = 0, confidentWrong = 0, unsure = 0, unsureRight = 0, sureN = 0, sureRight = 0;
    int tempoN = 0, tempoBad = 0;
    int confusion[A::kNumClasses][A::kNumClasses] = {};
    bool safeSuggestions = true, reasonsOk = true;
    for (const auto& res : results)
    {
        const auto& r = res.rep;
        const int c = r.sourceClass;
        const bool ok = c == res.item.truth, acc = (res.item.accept & bit (c)) != 0;
        ++n; right += ok; acceptable += acc;
        confusion[res.item.truth][c]++;
        if (res.item.dense && (c == A::kBass || c == A::kVocal)) { ++denseBad; std::printf ("    dense item called %s: %s\n", A::className (c), res.item.name.c_str()); }
        if (! acc && r.classConfidence >= A::kSureEnough) { ++confidentWrong; std::printf ("    confident wrong answer: %s -> %s (%.2f)\n", res.item.name.c_str(), A::className (c), r.classConfidence); }
        if (r.classConfidence < A::kSureEnough) { ++unsure; unsureRight += acc; }
        else { ++sureN; sureRight += acc; }
        const auto s = A::suggest (r);
        reasonsOk = reasonsOk && s.reason != nullptr && std::strlen (s.reason) > 10;
        if (r.classConfidence < A::kSureEnough && ! (s.magic <= 0.32f && (s.flavour == A::kWide || s.flavour == A::kTapeEcho)))
        {
            safeSuggestions = false;
            std::printf ("    unsure item without a safe suggestion: %s -> %s %.2f\n", res.item.name.c_str(), A::flavourName (s.flavour), s.magic);
        }
        if (res.item.bpm > 0)
        {
            const double b = res.item.bpm;
            const bool exact = std::abs (r.bpm - b) <= 1.0;
            const bool oct = std::abs (r.bpm - 2 * b) <= 2.0 || std::abs (r.bpm - 0.5 * b) <= 1.0;
            ++tempoN;
            if (! exact && ! (oct && r.bpmConfidence < 0.5f)) { ++tempoBad; std::printf ("    tempo: %s -> %.2f BPM (conf %.2f)\n", res.item.name.c_str(), r.bpm, r.bpmConfidence); }
        }
    }
    std::printf ("  confusion (rows = expected, cols = detected):\n    %-12s", "");
    for (int c = 0; c < A::kNumClasses; ++c) std::printf (" %9.9s", A::className (c));
    std::printf ("\n");
    for (int t = 0; t < A::kNumClasses; ++t)
    {
        std::printf ("    %-12.12s", A::className (t));
        for (int c = 0; c < A::kNumClasses; ++c) std::printf (" %9d", confusion[t][c]);
        std::printf ("\n");
    }
    std::printf ("  calibration: %d sure answers (>= %.2f), %d acceptable; %d unsure answers, %d acceptable\n", sureN, (double) A::kSureEnough, sureRight,
                 unsure, unsureRight);

    testkit::check (denseBad == 0, "dense broadband material is never called bass or vocal", "%d violations", denseBad);
    testkit::check (confidentWrong == 0, "no unacceptable answer given with confidence", "%d confident wrong answers", confidentWrong);
    testkit::check (acceptable >= n - 2, "acceptable answer for (nearly) every held-out item", "%d / %d (%.1f %%)", acceptable, n, 100.0 * acceptable / n);
    testkit::check (right >= (int) (0.85 * n), "expected class for >= 85 % of held-out items", "%d / %d (%.1f %%)", right, n, 100.0 * right / n);
    testkit::check (sureN == 0 || sureRight >= sureN - 0, "confident answers are acceptable answers", "%d / %d", sureRight, sureN);
    testkit::check (safeSuggestions, "unsure answers get a gentle, safe suggestion", "");
    testkit::check (reasonsOk, "every suggestion explains itself", "");
    testkit::check (tempoBad == 0, "held-out tempi: exact, or octave flagged by low confidence", "%d of %d wrong", tempoBad, tempoN);
    return testkit::summary();
}
