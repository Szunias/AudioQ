// CHARM - Analyzer ("Listen" assistant) held-out check on material outside the unit test's synth:: set.
//   g++ -std=c++17 -O2 -Wall -Wextra -Wshadow -pthread -I Source/dsp -I Tests/unit -I Tests Tests/unit/analyzer_heldout_test.cpp
//   run with --dump to print every feature of every item, --stress [n] for n random items (informational).
//
// Two families of programme material besides the synth:: set in analyzer_test.cpp:
//   sig::  Tests/CharmSignals.h (the processor-test material on which the old classifier called drums and
//          full mixes "bass"), at several tempi, seeds, lengths, levels and rates, plus variations.
//   ho::   an independent generator family written for this test (different synthesis for every source:
//          808-style and acoustic kits with ride / crash / toms, Karplus-Strong and 808 and acid basses,
//          organ / string / FM-piano keys, additive voices with jitter and breath, picked and distorted
//          guitars, and rock / EDM / hip-hop / acoustic / sparse mixes, mastered or not).
//   Round 2 added, with the same synthesis family:
//     arrangements   stems (drums, bass, harmony, voice) of seven styles - rock, EDM (side-chained), hip-hop,
//                    acoustic, one-drop (sparse), a drum-less ballad, trap (long tuned 808s) - all locked to one
//                    tempo, mixed at their own balance or with the voice / the bass 6, 9 or 12 dB above the
//                    rest combined (the failure an independent verifier reported: stem-forward mixes called
//                    "vocal" or "bass"); long 808 kicks, one-drop drums, synth / guitar leads, a pluck arp;
//     risk cases     single sources with something that could pass for a second source: mains hum, rumble and
//                    plosive pops under a voice, a slap bass, a drop-tuned 7-string riff, low piano octaves,
//                    two voices in harmony (these guard the round-2 layering rules against false alarms).
// Honest provenance: the sig:: failures motivated the round-1 shape features; the first ho:: run was blind
// and exposed a too-narrow bass prototype, and its --stress sweep set the softmax temperature. The round-2
// arrangements were written to reproduce the verifier's reported failure mode with this family's own
// synthesis, and the layering rules were then developed on them (with the verifier's summary in view), so
// treat all of ho:: as a validation set rather than an untouched test set. Generator realism fixes made
// along the way: the guitar lead was moved to a lead register (D4..F5; an A2 "lead" through a hard clipper
// is 80 % fundamental, i.e. bass-like), the slap bass got a string-like (not white) spectrum, and the stems
// were locked to one tempo (free-running chords and syllables made tempo errors a real song would not have).
// Every item has an expected class and a set of acceptable answers (e.g. a drums + bass loop may be
// "drums" or "full mix"; an FM electric piano may be "keys" or "guitar"; an arrangement without a drum kit
// whose voice / bass is 12 dB above the rest - 94 % of the energy - may be called that stem). Product rules:
//   - a dense broadband item (drums, full mix, any arrangement with a drum kit at any stem balance) is never
//     called bass or vocal;
//   - no wrong single-source answer, and no unacceptable answer with confidence >= Analyzer::kSureEnough;
//   - when unsure the analyser says "full mix", and suggest() then proposes a gentle, safe starting point;
//   - a tempo is exact (or an octave with low confidence); for arrangements, only tempi the plugin would use
//     (confidence >= 0.35) are held to that (a 4:3 tresillo ambiguity at low confidence is not used).
// Known limits seen in --stress (informational): loud plosive pops with reverb added after them read as
// sub-bass under the voice (-> full mix), a bright pick bass or a guitar lead can land on full mix.

#include "Analyzer.h"
#include "TestKit.h"
#include "../CharmSignals.h"   // relative: the CMake unit targets only add Source/dsp and Tests/unit

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <initializer_list>
#include <string>
#include <utility>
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

/** Table sine, phase in cycles (linear interpolation, error < 3e-7): keeps the additive generators fast. */
inline double tsin (double cycles)
{
    static const std::vector<double> tab = []
    {
        std::vector<double> t (4097);
        for (size_t i = 0; i < t.size(); ++i) t[i] = std::sin (kTau * (double) i / 4096.0);
        return t;
    }();
    const double p = (cycles - std::floor (cycles)) * 4096.0;
    const size_t i = std::min ((size_t) 4095, (size_t) p);
    return tab[i] + (p - (double) i) * (tab[i + 1] - tab[i]);
}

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

/** 808-style kick: a sine with a short pitch drop and a long decay (0.4 .. 1 s), soft-clipped, tuned to hz. */
inline Vec kick808 (double sr, Rng& r, float vel, double hz, double decay)
{
    Vec v ((size_t) ((2.5 * decay + 0.05) * sr));
    const double drop = r.range (1.8, 2.6), td = r.range (0.015, 0.03);
    double ph = 0;
    for (size_t i = 0; i < v.size(); ++i)
    {
        const double t = (double) i / sr;
        ph += hz * (1.0 + (drop - 1.0) * std::exp (-t / td)) / sr;
        const double env = std::min (1.0, t / 0.001) * std::exp (-t / decay);
        v[i] = vel * (float) std::tanh (1.8 * std::sin (kTau * ph) * env);
    }
    return v;
}

/** Cross-stick / rim click: a short bright tone and a noise snap. */
inline Vec rim (double sr, Rng& r, float vel)
{
    Vec v ((size_t) (0.12 * sr));
    charm::Biquad bp;
    bp.set (charm::Biquad::Type::bandpass, (float) r.range (1800, 2600), 2.0f, 0.0f, (float) sr);
    const double f = r.range (420, 520);
    for (size_t i = 0; i < v.size(); ++i)
    {
        const double t = (double) i / sr;
        v[i] = vel * (float) (0.6 * std::sin (kTau * f * t) * std::exp (-t / 0.012) + 1.2 * bp.process ((float) r.gauss()) * std::exp (-t / 0.02));
    }
    return v;
}

/** style 0 breakbeat, 1 half-time (hip-hop), 2 four-on-the-floor (EDM), 3 rock with ride and crash, 4 one-drop (kick and
    rim on beat 3 only, soft hats: mostly space), 5 trap (long 808 kicks tuned to a root progression, hat rolls).
    kickDb boosts the kick (styles 0..3); decay808 is the 808 decay time constant (style 5). */
inline Vec drums (double sr, double bpm, double seconds, uint64_t seed, int style, float kickDb = 0.0f, double decay808 = 0.6)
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
            case 4:
                if (p == 8) { mixIn (out, kick (sr, r, vel (1.0)), at, kg); mixIn (out, rim (sr, r, vel (0.8)), at, 1.0f); }
                if (p % 2 == 0 && r.uni() < 0.85) mixIn (out, hat (sr, r, vel (p % 4 == 2 ? 0.3 : 0.18), 0.03), at, 1.0f);
                if (p == 14 && bar % 2 == 1) mixIn (out, hat (sr, r, vel (0.3), 0.2), at, 1.0f);
                break;
            case 5:
            {
                static const int roots[4] = { 33, 29, 36, 31 };   // A1 F1 C2 G1
                if (p == 0 || p == 7 || (p == 10 && bar % 2 == 0)) mixIn (out, kick808 (sr, r, vel (1.0), mtof (roots[bar % 4]), decay808), at, kg);
                if (p == 8) mixIn (out, snare (sr, r, vel (0.8)), at, 1.0f);
                mixIn (out, hat (sr, r, vel (p % 4 == 0 ? 0.35 : 0.22), 0.025), at, 1.0f);
                if (p >= 12 && bar % 2 == 1) mixIn (out, hat (sr, r, vel (0.2), 0.02), at + (size_t) (0.5 * step * sr), 1.0f);   // 32nd roll
                break;
            }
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
/** Plucked string (Karplus-Strong); returns one note. The excitation is noise through a two-pole low-pass at
    brightHz (pick / finger), loopHz > 0 adds a one-pole low-pass in the loop (string losses: a bass string's
    upper partials die quickly), sustain is the loop gain until muteAt (then 0.9: palm / finger mute). */
inline Vec pluck (double sr, Rng& r, double hz, double seconds, double brightHz, double sustain, double muteAt, double loopHz = 0.0)
{
    Vec v ((size_t) (seconds * sr), 0.0f);
    const double d = sr / hz;
    const int n = (int) d + 2;
    std::vector<float> line ((size_t) n, 0.0f);
    const float a = (float) (1.0 - std::exp (-kTau * brightHz / sr));
    const float b = loopHz > 0 ? (float) (1.0 - std::exp (-kTau * loopHz / sr)) : 1.0f;
    float lp = 0, lp2 = 0, loopLp = 0;
    for (int i = 0; i < n; ++i) { lp += a * ((float) r.bip() - lp); lp2 += a * (lp - lp2); line[(size_t) i] = lp2; }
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
        loopLp += b * (0.5f * (y + prev) - loopLp);
        const float o = g * loopLp;
        prev = y;
        line[w] = charm::sanitize (o);
        w = (w + 1) % (size_t) n;
        v[i] = y;
    }
    // round 3: a 10 ms fade at the end (the note used to be cut off while still ringing: a broadband click that no
    // real muted string makes)
    const size_t fade = std::min (v.size() / 4, (size_t) (0.01 * sr));
    for (size_t i = 0; i < fade; ++i) v[v.size() - 1 - i] *= (float) (0.5 - 0.5 * std::cos (charm::kPi * (double) i / (double) fade));
    return v;
}

/** style 0 picked (KS), 1 808 sub (sine with glide and long decay), 2 acid (saw into a resonant filter), 3 distorted pick,
    4 bright pick (roundwounds, bright pick: on the guitar side of the boundary) */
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
            Vec v = pluck (sr, r, hz, len + 0.08, style == 4 ? 2600.0 : 700.0, 0.9985, len, style == 4 ? 0.0 : 1800.0);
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
/** style 0 drawbar organ, 1 string ensemble, 2 FM electric piano (percussive keys). barSeconds > 0 locks the chord
    changes to a tempo (one chord per bar), otherwise the chord length is free (1.8 .. 2.4 s). */
inline Vec keys (double sr, double seconds, uint64_t seed, int style, double barSeconds = 0.0)
{
    Rng r (seed);
    Vec out ((size_t) (seconds * sr), 0.0f);
    const int chords[4][4] = { { 57, 60, 64, 69 }, { 53, 57, 60, 65 }, { 55, 59, 62, 67 }, { 52, 55, 59, 64 } };
    const double freeLen = r.range (1.8, 2.4);
    const double barLen = barSeconds > 0.0 ? barSeconds : freeLen;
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
                    const double kIdx = std::exp (-1.0 / (0.35 * sr)), kTine = std::exp (-1.0 / (0.03 * sr)), kAmp = std::exp (-1.0 / (1.1 * sr));
                    double eIdx = 1.0, eTine = 1.0, eAmp = 1.0;
                    for (size_t i = 0; i < v.size(); ++i)
                    {
                        const double t = (double) i / sr;
                        const double idx = 1.8 * vel * eIdx + 0.15;
                        const double mod = tsin (hz * t);
                        const double tine = 0.15 * vel * tsin (14.0 * hz * t) * eTine;
                        v[i] = (float) (vel * (tsin (hz * t + idx * mod / kTau) + tine) * eAmp * std::min (1.0, t / 0.002));
                        eIdx *= kIdx; eTine *= kTine; eAmp *= kAmp;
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
                    for (int m = 0; m < 6; ++m) s += amp[m] * tsin (mult[m] * hz * t + ph[m]);
                    s *= env * (1.0 + 0.12 * tsin (6.2 * t));
                }
                else
                {
                    const double attack = 0.45, rel = 0.8, held = barLen;
                    double env = t < attack ? t / attack : 1.0;
                    if (t > held) env *= std::max (0.0, 1.0 - (t - held) / rel);
                    for (int u = 0; u < 3; ++u)
                    {
                        const double det = (u - 1) * 0.004, vib = 1.0 + 0.003 * tsin ((5.0 + u * 0.3) * t) * std::min (1.0, t / 0.6);
                        const double f = hz * (1.0 + det) * vib;
                        ph[u] += f / sr;
                        if (ph[u] >= 1.0) ph[u] -= 1.0;
                        // band-limited saw-like tone: sum_h a_h sin (h x) by the Chebyshev recurrence
                        const double x = ph[u] + 0.37 / kTau;   // cycles
                        const double c2 = 2.0 * tsin (x + 0.25);
                        double sPrev = 0.0, sCur = tsin (x);
                        static const std::vector<double> amp = []
                        {
                            std::vector<double> tab (160, 0.0);
                            for (size_t h = 1; h < tab.size(); ++h) tab[h] = 1.0 / (double) h * (h <= 3 ? 1.0 : 3.0 / (double) h);
                            return tab;
                        }();
                        const int H = std::min (159, (int) (std::min (6000.0, 0.45 * sr) / f));
                        for (int h = 1; h <= H; ++h)
                        {
                            s += amp[(size_t) h] * sCur;
                            const double sNext = c2 * sCur - sPrev;
                            sPrev = sCur; sCur = sNext;
                        }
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
    style 0 sung (legato, scoops, vibrato), 1 rap / spoken (short syllables, falling contours, no vibrato).
    bpm > 0 places the syllables on the beat grid (sixteenths for rap, eighths for singing), as in a song. */
inline Vec voice (double sr, double seconds, uint64_t seed, double lowHz, int style, double bpm = 0.0)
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
    double phase = 0;              // fundamental phase (radians): the glottal source is exactly harmonic
    double gh[64] = {};            // harmonic gains (formant envelope x spectral tilt), refreshed every 32 samples
    int H = 1;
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
                    f0 *= std::pow (2.0, vibCents / 1200.0 * std::min (1.0, std::max (0.0, (tl - 0.15) / 0.3)) * tsin (vibRate * (t + tl)));
                }
                else
                    f0 = hz * std::pow (2.0, (2.0 - 5.0 * tl / dur) / 12.0);
                f0 *= 1.0 + jit;
                if ((i & 31) == 0)
                {
                    H = std::max (1, std::min (63, (int) (std::min (7000.0, 0.45 * sr) / f0)));
                    for (int h = 1; h <= H; ++h)
                    {
                        const double fh = h * f0;
                        double g = 0;
                        for (int k = 0; k < 4; ++k)
                        {
                            const double x = (fh - F[vowel][k]) / B[k];
                            g += (k == 0 ? 1.0 : k == 1 ? 0.6 : 0.3) / (1.0 + x * x);
                        }
                        gh[h] = g * std::pow (fh / 200.0, -0.6);
                    }
                }
                phase += kTau * f0 / sr;
                if (phase >= kTau) phase -= kTau;
                const double c2 = 2.0 * tsin (phase / kTau + 0.25);
                double s = 0, sPrev = 0.0, sCur = tsin (phase / kTau);
                for (int h = 1; h <= H; ++h)
                {
                    s += gh[h] * sCur;
                    const double sNext = c2 * sCur - sPrev;
                    sPrev = sCur; sCur = sNext;
                }
                const double breath = 0.06 * breathLp.process ((float) r.gauss());
                out[v0 + i] += (float) (env * (0.25 * s + breath));
            }
            prevHz = hz;
            t += dur + (style == 0 ? r.range (0.02, 0.08) : r.range (0.01, 0.05));
            if (bpm > 0.0) { const double grid = (style == 0 ? 30.0 : 15.0) / bpm; t = std::ceil (t / grid - 0.25) * grid; }
        }
        t += style == 0 ? r.range (0.4, 1.0) : r.range (0.15, 0.5);
        if (bpm > 0.0) { const double grid = (style == 0 ? 30.0 : 15.0) / bpm; t = std::ceil (t / grid - 0.25) * grid; }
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
            Vec v = pluck (sr, r, hz, 1.8, 5000.0, 0.9993, 10.0);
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
                Vec v = pluck (sr, r, hz, len + 0.05, 8000.0, held ? 0.9995 : 0.993, len);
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

// ------------------------------------------------------------------------------------------- stabs and leads
/** Offbeat chord stabs (reggae / ska skank, house organ): style 0 muted guitar chords (Karplus-Strong, ~90 ms),
    1 organ stabs (additive drawbar tone, ~110 ms). */
inline Vec stabs (double sr, double bpm, double seconds, uint64_t seed, int style)
{
    Rng r (seed);
    Vec out ((size_t) (seconds * sr), 0.0f);
    const int chords[4][3] = { { 57, 60, 64 }, { 53, 57, 60 }, { 60, 64, 67 }, { 55, 59, 62 } };
    const double beat = 60.0 / bpm;
    for (int b = 0; (b + 0.5) * beat < seconds; ++b)
    {
        const int* ch = chords[(b / 4) % 4];
        const size_t at = (size_t) (((b + 0.5) * beat + 0.003 * r.gauss()) * sr);
        for (int k = 0; k < 3; ++k)
        {
            const double hz = mtof (ch[k]);
            if (style == 0)
                mixIn (out, pluck (sr, r, hz, 0.2, 4500.0, 0.997, 0.09), at + (size_t) (0.003 * k * sr), (float) r.range (0.7, 1.0));
            else
            {
                Vec v ((size_t) (0.14 * sr));
                for (size_t i = 0; i < v.size(); ++i)
                {
                    const double t = (double) i / sr;
                    const double env = std::min (1.0, t / 0.003) * std::min (1.0, std::max (0.0, (0.11 - t) / 0.02));
                    v[i] = (float) (env * (tsin (hz * t) + 0.6 * tsin (2.0 * hz * t) + 0.4 * tsin (3.0 * hz * t) + 0.25 * tsin (4.0 * hz * t)));
                }
                mixIn (out, v, at, 0.3f);
            }
        }
    }
    setRms (out, -18.0);
    return out;
}

/** Band-limited (PolyBLEP) sawtooth, phase in cycles. */
inline double blepSaw (double ph, double dt)
{
    double v = 2.0 * ph - 1.0;
    if (ph < dt) { const double t = ph / dt; v -= t + t - t * t - 1.0; }
    else if (ph > 1.0 - dt) { const double t = (ph - 1.0) / dt; v -= t * t + t + t + 1.0; }
    return v;
}

/** Monophonic lines: style 0 synth lead (saw, glides, delayed vibrato), 1 distorted guitar lead (bends, wide vibrato,
    amp and cabinet), 2 EDM pluck arpeggio (16ths, decaying filter) with a dotted-eighth echo. */
inline Vec lead (double sr, double bpm, double seconds, uint64_t seed, int style)
{
    Rng r (seed);
    Vec out ((size_t) (seconds * sr), 0.0f);
    const double eighth = 30.0 / bpm;
    if (style == 2)
    {
        const int arp[8] = { 57, 60, 64, 69, 72, 69, 64, 60 };
        charm::Biquad lp;
        double ph = 0;
        for (size_t i = 0; i < out.size(); ++i)
        {
            const double t = (double) i / sr;
            const int sx = (int) (t / (0.5 * eighth));
            const double tl = t - sx * 0.5 * eighth;
            const double hz = mtof (arp[sx % 8] + ((sx / 32) % 2 ? -2 : 0));
            ph += hz / sr;
            if (ph >= 1.0) ph -= 1.0;
            if ((i & 15) == 0) lp.set (charm::Biquad::Type::lowpass, (float) (400.0 + 4000.0 * std::exp (-tl / 0.06)), 1.5f, 0.0f, (float) sr);
            out[i] = (float) (lp.process ((float) blepSaw (ph, hz / sr)) * std::min (1.0, tl / 0.002) * std::exp (-tl / 0.15));
        }
        const size_t d = (size_t) (3.0 * 0.5 * eighth * sr);
        for (size_t i = d; i < out.size(); ++i) out[i] += 0.45f * out[i - d];
    }
    else
    {
        const int scale[7] = { 57, 60, 62, 64, 67, 69, 72 };
        double hz = mtof (scale[2]), ph = 0, t0 = 0;
        int deg = 2;
        while (t0 < seconds)
        {
            deg = std::max (0, std::min (6, deg + r.pick (5) - 2));
            const double target = mtof (scale[deg] + (style == 1 ? 5 : 0));   // guitar lead D4..F5
            const double dur = eighth * (1 + r.pick (4));
            const bool bend = style == 1 && r.uni() < 0.4;
            const double vibC = (style == 0 ? 25.0 : 45.0) * (dur > 2.5 * eighth ? 1.0 : 0.0);
            const size_t a = (size_t) (t0 * sr), n = (size_t) (dur * sr);
            const double startHz = hz;
            for (size_t i = 0; i < n && a + i < out.size(); ++i)
            {
                const double tl = (double) i / sr;
                double f = style == 0 ? target + (startHz - target) * std::exp (-tl / 0.04)
                                      : target * (bend ? std::pow (2.0, -2.0 / 12.0 * std::exp (-tl / 0.09)) : 1.0);
                f *= std::pow (2.0, vibC / 1200.0 * std::min (1.0, std::max (0.0, (tl - 0.15) / 0.2)) * tsin (5.5 * tl));
                hz = f;
                ph += f / sr;
                if (ph >= 1.0) ph -= 1.0;
                const double env = std::min (1.0, tl / 0.006) * std::min (1.0, std::max (0.0, (dur - tl) / 0.02));
                out[a + i] = (float) (env * blepSaw (ph, f / sr));
            }
            t0 += dur + (r.uni() < 0.2 ? eighth : 0.0);
        }
        charm::Biquad lp, lp2, hp;
        lp.set (charm::Biquad::Type::lowpass, style == 0 ? 3200.0f : 5000.0f, 0.7f, 0.0f, (float) sr);
        lp2.set (charm::Biquad::Type::lowpass, 3800.0f, 0.9f, 0.0f, (float) sr);
        hp.set (charm::Biquad::Type::highpass, 120.0f, 0.7f, 0.0f, (float) sr);
        for (auto& x : out)
            x = style == 0 ? lp.process (x) : lp2.process (lp.process ((float) std::tanh (6.0 * hp.process (x))));
    }
    setRms (out, -18.0);
    return out;
}

// ------------------------------------------------------------------------------------------- arrangements with stems
/** The stems of an arrangement (each at -18 dBFS RMS; drums empty for drum-less styles). */
struct Stems { Vec drums, bass, harm, voice; double bpm = 120.0; };

/** style 0 rock, 1 EDM (side-chained bass and pad, pluck arp), 2 hip-hop, 3 acoustic (shaker, soft kick, finger-picked
    guitar), 4 one-drop (sparse drums, offbeat guitar skank, organ stabs, bass with rests), 5 drum-less ballad (strings,
    e-piano, bass, voice), 6 trap (long tuned 808 kicks, hat rolls, sub bass, e-piano, rap). */
inline Stems stems (double sr, double seconds, uint64_t seed, int style)
{
    Rng r (seed);
    Stems s;
    const double bpmLo[7] = { 100, 120, 84, 88, 70, 64, 130 }, bpmHi[7] = { 136, 128, 98, 120, 82, 76, 150 };
    s.bpm = r.range (bpmLo[style], bpmHi[style]);
    const double bpm = s.bpm, bar = 240.0 / bpm;
    const double low = r.range (0.0, 1.0);
    switch (style)
    {
        case 0:
            s.drums = drums (sr, bpm, seconds, seed + 1, 3); s.bass = bass (sr, bpm, seconds, seed + 2, 0);
            s.harm = guitar (sr, bpm, seconds, seed + 3, 1); s.voice = voice (sr, seconds, seed + 4, 110 + 50 * low, 0, bpm);
            break;
        case 1:
        {
            s.drums = drums (sr, bpm, seconds, seed + 1, 2, 4.0f); s.bass = bass (sr, bpm, seconds, seed + 2, low < 0.5 ? 1 : 2);
            const Vec pad = keys (sr, seconds, seed + 3, 1, bar), arp = lead (sr, bpm, seconds, seed + 5, 2);
            s.harm = sum ({ { &pad, 0.8f }, { &arp, 0.5f } });
            s.voice = voice (sr, seconds, seed + 4, 200 + 80 * low, 0, bpm);
            const double beat = 60.0 / bpm;
            for (size_t i = 0; i < s.harm.size(); ++i)   // side-chain pump on every kick
            {
                const double tb = std::fmod ((double) i / sr, beat);
                const float g = (float) (1.0 - 0.75 * std::exp (-tb / 0.09));
                s.harm[i] *= g;
                if (i < s.bass.size()) s.bass[i] *= g;
            }
            setRms (s.harm, -18.0); setRms (s.bass, -18.0);
            break;
        }
        case 2:
            s.drums = drums (sr, bpm, seconds, seed + 1, 1, 3.0f); s.bass = bass (sr, bpm, seconds, seed + 2, 1);
            s.harm = keys (sr, seconds, seed + 3, 2, bar); s.voice = voice (sr, seconds, seed + 4, 100 + 40 * low, 1, bpm);
            break;
        case 3:
        {
            s.drums.assign ((size_t) (seconds * sr), 0.0f);
            Rng pr (seed + 9);
            const double step = 15.0 / bpm;
            for (int k = 0; k * step < seconds; ++k)
            {
                mixIn (s.drums, shaker (sr, pr, (float) (k % 2 ? 0.2 : 0.35)), (size_t) (k * step * sr), 1.0f);
                if (k % 8 == 0) mixIn (s.drums, kick (sr, pr, 0.5f), (size_t) (k * step * sr), 1.0f);
            }
            setRms (s.drums, -18.0);
            s.bass = bass (sr, bpm, seconds, seed + 2, 0); s.harm = guitar (sr, bpm, seconds, seed + 3, 0);
            s.voice = voice (sr, seconds, seed + 4, 190 + 70 * low, 0, bpm);
            break;
        }
        case 4:
        {
            s.drums = drums (sr, bpm, seconds, seed + 1, 4); s.bass = bass (sr, bpm, seconds, seed + 2, low < 0.5 ? 0 : 3);
            const Vec sk = stabs (sr, bpm, seconds, seed + 3, 0), org = stabs (sr, bpm, seconds, seed + 6, 1);
            s.harm = sum ({ { &sk, 1.0f }, { &org, 0.5f } });
            setRms (s.harm, -18.0);
            s.voice = voice (sr, seconds, seed + 4, 120 + 100 * low, 0, bpm);
            break;
        }
        case 5:
        {
            s.bass = bass (sr, bpm, seconds, seed + 2, 0);
            const Vec str = keys (sr, seconds, seed + 3, 1, bar), ep = keys (sr, seconds, seed + 5, 2, bar);
            s.harm = sum ({ { &str, 0.7f }, { &ep, 0.7f } });
            setRms (s.harm, -18.0);
            s.voice = voice (sr, seconds, seed + 4, 180 + 60 * low, 0, bpm);
            break;
        }
        default:
            s.drums = drums (sr, bpm, seconds, seed + 1, 5, 0.0f, 0.5 + 0.4 * low); s.bass = bass (sr, bpm, seconds, seed + 2, 1);
            s.harm = keys (sr, seconds, seed + 3, 2, bar); s.voice = voice (sr, seconds, seed + 4, 100 + 50 * low, 1, bpm);
            break;
    }
    return s;
}

/** Mixes the stems at the arrangement balance (drums 1, bass 0.8, harmony 0.7, voice 0.8). lead = 1 (bass) or 3 (voice)
    instead puts that stem aboveDb above the rest (RMS of the lead re RMS of the sum of the other stems). -18 dBFS out. */
inline Vec mixStems (const Stems& s, int lead = -1, float aboveDb = 0.0f)
{
    const Vec* part[4] = { &s.drums, &s.bass, &s.harm, &s.voice };
    float g[4] = { 1.0f, 0.8f, 0.7f, 0.8f };
    size_t n = 0;
    for (const Vec* p : part) n = std::max (n, p->size());
    if (lead >= 0 && lead < 4 && ! part[lead]->empty())
    {
        Vec rest (n, 0.0f);
        for (int k = 0; k < 4; ++k)
            if (k != lead) for (size_t i = 0; i < part[k]->size(); ++i) rest[i] += g[k] * (*part[k])[i];
        g[lead] = (float) (testkit::rms (rest) / std::max (1e-12, testkit::rms (*part[lead])) * std::pow (10.0, aboveDb / 20.0));
    }
    Vec out (n, 0.0f);
    for (int k = 0; k < 4; ++k)
        for (size_t i = 0; i < part[k]->size(); ++i) out[i] += g[k] * (*part[k])[i];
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
// ------------------------------------------------------------------------------------------- risk cases
// Single sources with something that could be mistaken for a second source: recording faults under a voice
// (mains hum, rumble, plosive pops), a slap bass (thumbed lows and popped highs alternate), a drop-tuned 7-string
// riff (B1 = 62 Hz: in the bass register), low piano octaves, and two voices in harmony.

/** Mains hum (fundamental + 2nd and 3rd harmonics) at relDb re the RMS of v. */
inline void hum (Vec& v, double sr, double hz, float relDb)
{
    const double a = testkit::rms (v) * std::pow (10.0, relDb / 20.0) / std::sqrt (0.5 * (1.0 + 0.25 + 0.0625));
    for (size_t i = 0; i < v.size(); ++i)
    {
        const double t = (double) i / sr;
        v[i] += (float) (a * (tsin (hz * t) + 0.5 * tsin (2.0 * hz * t + 0.1) + 0.25 * tsin (3.0 * hz * t + 0.3)));
    }
}

/** Low-frequency rumble (traffic, air conditioning, handling): noise through a 2nd-order 45 Hz low-pass, at relDb. */
inline void rumble (Vec& v, double sr, float relDb, uint64_t seed)
{
    Rng r (seed);
    charm::Biquad lp;
    lp.set (charm::Biquad::Type::lowpass, 45.0f, 0.7f, 0.0f, (float) sr);
    Vec n (v.size());
    for (auto& x : n) x = lp.process ((float) r.gauss());
    const float g = (float) (testkit::rms (v) / std::max (1e-12, testkit::rms (n)) * std::pow (10.0, relDb / 20.0));
    for (size_t i = 0; i < v.size(); ++i) v[i] += g * n[i];
}

/** Plosive pops (an unfiltered "p" / "b" on a close mic): 25..40 Hz one-and-a-half-cycle bumps, ~perSecond per second,
    each peakRel times the peak of v. */
inline void plosives (Vec& v, double sr, double perSecond, float peakRel, uint64_t seed)
{
    Rng r (seed);
    const double pk = testkit::peak (v);
    for (double t = r.range (0.2, 0.8); t < (double) v.size() / sr - 0.2; t += r.range (0.5, 1.5) / perSecond)
    {
        const double f = r.range (25.0, 40.0), len = 1.5 / f;
        const size_t a = (size_t) (t * sr);
        for (size_t i = 0; i < (size_t) (len * sr) && a + i < v.size(); ++i)
        {
            const double tl = (double) i / sr;
            v[a + i] += (float) (peakRel * pk * std::sin (kTau * f * tl) * std::exp (-tl / (0.4 * len)));
        }
    }
}

/** Slap bass: thumbed roots (E1 / A1 / D2 / G1, bright attack) on the beat and popped octaves on the off-sixteenths. */
inline Vec slapBass (double sr, double bpm, double seconds, uint64_t seed)
{
    Rng r (seed);
    Vec out ((size_t) (seconds * sr), 0.0f);
    const int roots[4] = { 28, 33, 38, 31 };
    const double six = 15.0 / bpm;
    for (int k = 0; k * six < seconds; ++k)
    {
        const int p = k % 16, root = roots[(k / 16) % 4];
        if (p % 4 == 0 || p == 6 || p == 10)
            mixIn (out, pluck (sr, r, mtof (root), 2.0 * six + 0.05, 1200.0, 0.9985, 1.8 * six, 2000.0), (size_t) (k * six * sr), (float) r.range (0.8, 1.0));
        else if (p == 3 || p == 11 || (p == 14 && r.uni() < 0.6))
            mixIn (out, pluck (sr, r, mtof (root + 12), six + 0.05, 3500.0, 0.997, 0.8 * six, 3000.0), (size_t) (k * six * sr), (float) r.range (0.9, 1.2));
    }
    setRms (out, -18.0);
    return out;
}

/** Drop-tuned 7-string riff: palm-muted B1 / C2 power chords (root, fifth, octave) through a high-gain amp and cabinet. */
inline Vec sevenString (double sr, double bpm, double seconds, uint64_t seed)
{
    Rng r (seed);
    Vec out ((size_t) (seconds * sr), 0.0f);
    const int roots[4] = { 35, 35, 36, 38 };   // B1 B1 C2 D2
    const double six = 15.0 / bpm;
    for (int k = 0; k * six < seconds; ++k)
    {
        const int p = k % 16;
        if (p == 1 || p == 5 || p == 9 || (p == 13 && r.uni() < 0.5)) continue;   // the gaps of the chug pattern
        const bool held = p == 0 || p == 8;
        const double len = held ? 3.0 * six : 0.8 * six;
        for (int n = 0; n < 3; ++n)
            mixIn (out, pluck (sr, r, mtof (roots[(k / 16) % 4] + (n == 0 ? 0 : n == 1 ? 7 : 12)), len + 0.05, 6000.0, held ? 0.9993 : 0.99, len),
                   (size_t) ((k * six + 0.003 * n) * sr), 1.0f);
    }
    charm::Biquad hp, lp1, lp2, mid;
    hp.set (charm::Biquad::Type::highpass, 50.0f, 0.7f, 0.0f, (float) sr);
    lp1.set (charm::Biquad::Type::lowpass, 4500.0f, 0.7f, 0.0f, (float) sr);
    lp2.set (charm::Biquad::Type::lowpass, 3600.0f, 0.9f, 0.0f, (float) sr);
    mid.set (charm::Biquad::Type::peak, 1200.0f, 0.8f, 3.0f, (float) sr);
    const double pk = std::max (1e-9, testkit::peak (out));
    for (auto& x : out) x = lp2.process (lp1.process (mid.process ((float) std::tanh (14.0 * hp.process (x) / pk))));
    setRms (out, -18.0);
    return out;
}

/** Piano in the low register: left-hand octaves (A1..G2 with the octave above), stiff-string partials
    f_n = n f0 sqrt (1 + B n^2), hammer attack, higher partials decaying faster. */
inline Vec lowPiano (double sr, double bpm, double seconds, uint64_t seed)
{
    Rng r (seed);
    Vec out ((size_t) (seconds * sr), 0.0f);
    const int roots[4] = { 33, 29, 36, 31 };
    const double half = 120.0 / bpm;
    for (int k = 0; k * half < seconds; ++k)
        for (int o = 0; o < 2; ++o)
        {
            const double f0 = mtof (roots[(k / 2) % 4] + 12 * o), B = 0.0004, vel = r.range (0.7, 1.0);
            Vec v ((size_t) (std::min (2.5, half * 1.1) * sr));
            for (int n = 1; n <= 24; ++n)
            {
                const double fn = n * f0 * std::sqrt (1.0 + B * n * n);
                if (fn > 0.45 * sr) break;
                const double amp = vel / (double) n * (n == 1 ? 0.6 : 1.0), tau = 1.6 / (1.0 + 0.25 * n);
                for (size_t i = 0; i < v.size(); ++i)
                {
                    const double t = (double) i / sr;
                    v[i] += (float) (amp * tsin (fn * t) * std::exp (-t / tau) * std::min (1.0, t / 0.002));
                }
            }
            mixIn (out, v, (size_t) ((k * half + 0.01 * o) * sr), 0.3f);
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
    bool usedTempoOnly = false;   // tempo check only when the plugin would use the tempo (bpmConfidence >= kTempoUsed)
};

/** The plugin adopts / shows a detected tempo only from this confidence (PluginProcessor, ListenPanel). */
constexpr float kTempoUsed = 0.35f;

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
        std::printf ("        cent %5.0f flat %.3f low %.2f ons %.2f reg %.2f psal %.2f wob %.1f dr %.0f att %.2f crest %.1f | upHarm %.2f upFlat %.2f comod %+.2f extent %.2f oct swing %.1f dB bursts %.1f/s\n",
                     r.brightness, f.flatness, f.lowRatio, r.onsetsPerSecond, f.regularity, f.pitchSalience, f.pitchWobble, f.dynamicRangeDb,
                     f.attackSteepness, r.crestDb, f.upperHarmonicity, f.upperFlatness, f.bandComodulation, f.spectralExtent, f.balanceSwingDb,
                     f.noiseBurstsPerSecond);
        std::printf ("        layering: coherence %.2f (%.0f %% of frames) sub-bass %.1f dB top %.1f dB -> %.2f | transients %.2f/s\n", f.upperCoherence,
                     100.0 * f.coherenceFrames, f.subBassDb, f.upperShareDb, r.layering, f.presenceTransientsPerSecond);
        std::printf ("        new: top-only transients %.2f/s postAttack %.1f dB upOn %.2f\n", f.topOnlyTransientsPerSecond, f.postAttackDb, f.upperOnsetShare);
        std::printf ("        p:");
        for (int c = 0; c < Analyzer::kNumClasses; ++c) std::printf (" %.2f", r.classScores[c]);
        std::printf ("  atypicality %.2f\n", r.atypicality);
    }
}
struct Stats
{
    int n = 0, right = 0, acceptable = 0, safeFallback = 0, harmful = 0, confidentWrong = 0, denseBad = 0, tempoN = 0, tempoBad = 0, tempoUnused = 0;
    bool calibrated = true, safeSuggestions = true, reasonsOk = true;
};

/** Scores a result list (and prints the problems, the confusion matrix and the reliability table). */
Stats evaluate (const std::vector<Result>& results, bool verbose)
{
    using A = Analyzer;
    Stats st;
    int confusion[A::kNumClasses][A::kNumClasses] = {};
    const float edges[4] = { A::kSureEnough, 0.7f, 0.9f, 1.01f };
    int binN[3] = {}, binOk[3] = {};
    for (const auto& res : results)
    {
        const auto& r = res.rep;
        const int c = r.sourceClass;
        const bool ok = c == res.item.truth, acc = (res.item.accept & bit (c)) != 0;
        const bool unsure = r.classConfidence < A::kSureEnough;
        const char* name = res.item.name.c_str();
        ++st.n; st.right += ok; st.acceptable += acc;
        confusion[res.item.truth][c]++;
        if (! acc && unsure && c == A::kFullMix) ++st.safeFallback;
        if (! acc && c != A::kFullMix) { ++st.harmful; if (verbose) std::printf ("    wrong source: %s -> %s (%.2f)\n", name, A::className (c), r.classConfidence); }
        if (res.item.dense && (c == A::kBass || c == A::kVocal)) { ++st.denseBad; if (verbose) std::printf ("    dense item called %s: %s\n", A::className (c), name); }
        if (! acc && ! unsure) { ++st.confidentWrong; if (verbose) std::printf ("    confident wrong answer: %s -> %s (%.2f)\n", name, A::className (c), r.classConfidence); }
        for (int b = 0; b < 3; ++b)
            if (r.classConfidence >= edges[b] && r.classConfidence < edges[b + 1]) { ++binN[b]; binOk[b] += acc; }
        const auto s = A::suggest (r);
        st.reasonsOk = st.reasonsOk && s.reason != nullptr && std::strlen (s.reason) > 10;
        if (unsure && ! (s.magic <= 0.32f && (s.flavour == A::kWide || s.flavour == A::kTapeEcho)))
        {
            st.safeSuggestions = false;
            if (verbose) std::printf ("    unsure item without a safe suggestion: %s -> %s %.2f\n", name, A::flavourName (s.flavour), s.magic);
        }
        if (res.item.bpm > 0)
        {
            const double b = res.item.bpm;
            const bool exact = std::abs (r.bpm - b) <= 1.0;
            const bool oct = std::abs (r.bpm - 2 * b) <= 2.0 || std::abs (r.bpm - 0.5 * b) <= 1.0;
            ++st.tempoN;
            if (exact || (oct && r.bpmConfidence < 0.5f)) {}
            else if (res.item.usedTempoOnly && r.bpmConfidence < kTempoUsed)
            {
                ++st.tempoUnused;
                if (verbose) std::printf ("    tempo (not used, confidence < %.2f): %s -> %.2f BPM (conf %.2f)\n", (double) kTempoUsed, name, r.bpm, r.bpmConfidence);
            }
            else { ++st.tempoBad; if (verbose) std::printf ("    tempo: %s -> %.2f BPM (conf %.2f)\n", name, r.bpm, r.bpmConfidence); }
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
    std::printf ("  reliability (answers with confidence in the bin that were acceptable):");
    for (int b = 0; b < 3; ++b)
    {
        std::printf ("  [%.2f, %.2f): %d / %d", (double) edges[b], (double) std::min (1.0f, edges[b + 1]), binOk[b], binN[b]);
        if (binN[b] > 0 && (double) binOk[b] / binN[b] < edges[b] - 1e-6) st.calibrated = false;
    }
    std::printf ("\n  unsure answers (< %.2f): %d, of which full-mix fallbacks on single sources: %d\n", (double) A::kSureEnough,
                 st.n - binN[0] - binN[1] - binN[2], st.safeFallback);
    return st;
}

/** --stress: random items from both families under random conditions (informational). */
int stress (int count)
{
    using A = Analyzer;
    const unsigned kDenseOk = bit (A::kDrums) | bit (A::kFullMix);
    std::vector<Result> results;
    results.reserve ((size_t) count);
    ho::Rng rr (777);
    for (int k = 0; k < count; ++k)
    {
        const int kind = rr.pick (17);
        const double sr = rr.uni() < 0.25 ? 44100.0 : rr.uni() < 0.33 ? 96000.0 : 48000.0;
        const uint64_t seed = 10000u + (uint64_t) k * 7u;
        const double bpm = rr.range (72.0, 168.0);
        const double secs = rr.range (6.0, 10.0);
        Vec x;
        int truth = A::kFullMix;
        unsigned accept = 0;
        bool dense = false;
        std::string name;
        switch (kind)
        {
            case 0:  x = sig::drums (sr, secs, bpm, (uint32_t) seed, (float) rr.range (0.05, 0.9)); truth = A::kDrums; accept = kDenseOk; dense = true; name = "sig drums"; break;
            case 1:  x = sig::fullMix (sr, rr.range (4.0, 9.0), rr.range (80.0, 150.0)); truth = A::kFullMix; accept = kDenseOk; dense = true; name = "sig fullMix"; break;
            case 2:  x = sig::vocal (sr, secs, (uint32_t) seed); truth = A::kVocal; name = "sig vocal"; break;
            case 3:  x = sig::pad (sr, secs); truth = A::kKeysPad; name = "sig pad"; break;
            case 4:  x = sig::guitar (sr, secs, (uint32_t) seed); truth = A::kGuitar; name = "sig guitar"; break;
            case 5:  x = sig::bass (sr, secs, rr.range (80.0, 150.0)); truth = A::kBass; name = "sig bass"; break;
            case 6:  x = ho::drums (sr, bpm, secs, seed, rr.pick (4), (float) rr.range (0.0, 10.0)); truth = A::kDrums; accept = kDenseOk; dense = true; name = "ho drums"; break;
            case 7:  { const int st = rr.pick (5); x = ho::bass (sr, rr.range (85.0, 135.0), secs, seed, st); truth = A::kBass; accept = st == 4 ? bit (A::kGuitar) : 0u; name = "ho bass " + std::to_string (st); break; }
            case 8:  { const int st = rr.pick (3); x = ho::keys (sr, secs, seed, st); truth = A::kKeysPad; accept = st == 2 ? bit (A::kGuitar) : 0u; name = "ho keys " + std::to_string (st); break; }
            case 9:  { const int st = rr.pick (2); x = ho::voice (sr, secs, seed, rr.range (100.0, 260.0), st); truth = A::kVocal; name = "ho voice " + std::to_string (st); break; }
            case 10: { const int st = rr.pick (2); x = ho::guitar (sr, rr.range (85.0, 135.0), secs, seed, st); truth = A::kGuitar; accept = st == 1 ? bit (A::kFullMix) : 0u; name = "ho guitar " + std::to_string (st); break; }
            case 11: { const int st = rr.pick (5); x = ho::mix (sr, secs, seed, st, (float) rr.range (0.0, 10.0)); truth = A::kFullMix; dense = st != 4;
                       accept = st == 4 ? bit (A::kVocal) | bit (A::kKeysPad) | bit (A::kGuitar) : kDenseOk; name = "ho mix " + std::to_string (st);
                       if (rr.uni() < 0.3) ho::master (x, (float) rr.range (4.0, 12.0), -12.0);
                       break; }
            case 12: { const Vec d = ho::drums (sr, bpm, secs, seed, rr.pick (4)), b = ho::bass (sr, bpm, secs, seed + 1, rr.pick (4));
                       x = ho::sum ({ { &d, 1.0f }, { &b, (float) rr.range (0.5, 1.5) } }); truth = A::kDrums; accept = kDenseOk; dense = true; name = "ho drums+bass"; break; }
            case 13: { x = sig::add (sig::fullMix (sr, secs, bpm), sig::bass (sr, secs, bpm, (float) rr.range (0.2, 0.7))); truth = A::kFullMix; accept = kDenseOk; dense = true; name = "sig mix+bass"; break; }
            case 14: { const int st = rr.pick (7), lead = rr.uni() < 0.5 ? 3 : 1;
                       const float above = (float) rr.range (0.0, 12.0);
                       x = ho::mixStems (ho::stems (sr, secs, seed, st), lead, above); truth = A::kFullMix;
                       const bool stemOk = (st == 3 || st == 5) && above >= 10.0f;
                       dense = st != 5 && ! stemOk;
                       accept = (st == 5 ? bit (A::kKeysPad) : 0u) | (stemOk ? bit (lead == 3 ? A::kVocal : A::kBass) : 0u);
                       name = "arr " + std::to_string (st) + (lead == 3 ? " voice +" : " bass +") + std::to_string ((int) above); break; }
            case 15: { const int st = rr.pick (3);
                       x = ho::voice (sr, secs, seed, rr.range (100.0, 260.0), rr.pick (2));
                       if (st == 0) ho::hum (x, sr, rr.uni() < 0.5 ? 50.0 : 60.0, (float) rr.range (-50.0, -40.0));
                       else if (st == 1) ho::rumble (x, sr, (float) rr.range (-40.0, -30.0), seed + 5);
                       else ho::plosives (x, sr, rr.range (0.5, 1.5), (float) rr.range (0.2, 0.6), seed + 6);
                       truth = A::kVocal; name = st == 0 ? "ho voice + hum" : st == 1 ? "ho voice + rumble" : "ho voice + pops"; break; }
            default: { const int st = rr.pick (5);   // 0 slap bass, 1 low piano, 2 synth lead, 3 distorted guitar lead, 4 pluck arp
                       x = st == 0 ? ho::slapBass (sr, bpm, secs, seed) : st == 1 ? ho::lowPiano (sr, rr.range (66.0, 100.0), secs, seed)
                                                                         : ho::lead (sr, bpm, secs, seed, st - 2);
                       truth = st == 0 ? A::kBass : st == 3 ? A::kGuitar : A::kKeysPad;
                       accept = st == 1 ? bit (A::kGuitar) | bit (A::kBass) : st == 2 ? bit (A::kVocal) : st == 4 ? bit (A::kGuitar) : 0u;
                       const char* nmx[5] = { "ho slap bass", "ho low piano", "ho synth lead", "ho guitar lead", "ho pluck arp" };
                       name = nmx[st]; break; }
        }
        const double u = rr.uni();
        if (u < 0.25) { ho::addNoise (x, (float) rr.range (-40.0, -20.0), seed + 3); name += " +noise"; }
        else if (u < 0.45) { ho::room (x, sr, rr.range (0.5, 1.8), (float) rr.range (-12.0, -4.0)); name += " +room"; }
        ho::gain (x, (float) rr.range (-30.0, 6.0));
        Result res { { name + " @" + std::to_string ((int) sr), truth, accept | bit (truth), dense, 0.0, false }, analyseSignal (x, sr) };
        if (gDump) row (res);
        results.push_back (res);
    }
    const Stats st = evaluate (results, true);
    std::printf ("  stress: %d items, %d expected (%.1f %%), %d acceptable, %d unsure fallbacks, %d wrong single-source, %d confident wrong, %d dense -> bass/vocal\n",
                 st.n, st.right, 100.0 * st.right / st.n, st.acceptable, st.safeFallback, st.harmful, st.confidentWrong, st.denseBad);
    return 0;
}
} // namespace

int main (int argc, char** argv)
{
    for (int i = 1; i < argc; ++i)
        if (std::strcmp (argv[i], "--dump") == 0) gDump = true;
    for (int i = 1; i < argc; ++i)
        if (std::strcmp (argv[i], "--stress") == 0) return stress (i + 1 < argc ? std::max (10, std::atoi (argv[i + 1])) : 400);
    std::printf ("Analyzer held-out check (CharmSignals.h material and an independent generator family)\n");

    using A = Analyzer;
    const unsigned kDenseOk = bit (A::kDrums) | bit (A::kFullMix);
    std::vector<Result> results;
    results.reserve (320);
    auto add = [&] (const std::string& name, const Vec& x, double sr, int truth, unsigned accept, bool dense, double bpm = 0.0, bool usedTempoOnly = false)
    {
        Result res { { name, truth, accept | bit (truth), dense, bpm, usedTempoOnly }, analyseSignal (x, sr) };
        if (gDump || res.rep.sourceClass != res.item.truth) row (res);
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
        for (int v = 0; v < 2; ++v)
        {
            const double sr = v == 1 ? 96000.0 : 48000.0;
            Vec x = ho::bass (sr, 104.0 + 9.0 * v, 9.0, 260u + (unsigned) v, 4);
            std::snprintf (nm, sizeof (nm), "ho bass bright pick%s", v == 1 ? " @96k" : "");
            add (nm, x, sr, A::kBass, bit (A::kGuitar) | bit (A::kFullMix), false);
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

    // ------------------------------------------------------------------ arrangements: stem balance, sparse and drum-less mixes
    // A dominant stem over the rest of a mix (voice or bass up to 12 dB above everything else combined), sparse
    // grooves, a drum-less ballad, long tuned 808 kicks, monophonic leads. A mix with drums is never bass or vocal,
    // whatever the balance; only a drum-less ballad with the voice 12 dB above the band may be called vocal.
    std::printf ("  arrangements (stem balance, sparse, drum-less, leads):\n");
    {
        const char* as[7] = { "rock", "EDM", "hip-hop", "acoustic", "one-drop", "drum-less ballad", "trap" };
        const double rates[3] = { 48000.0, 44100.0, 96000.0 };
        int k = 0;
        for (int style = 0; style < 7; ++style)
        {
            const bool drumless = style == 5;
            for (int v = 0; v < 2; ++v, ++k)
            {
                const double sr = rates[k % 3];
                const ho::Stems st = ho::stems (sr, 9.0, 1000u + (uint64_t) (style * 31 + v), style);
                Vec x = ho::mixStems (st);
                if (v == 1) ho::gain (x, -12.0f);
                std::snprintf (nm, sizeof (nm), "arr %s %.0f BPM%s @%.0fk", as[style], st.bpm, v == 1 ? " -30 dBFS" : "", sr / 1000.0);
                const unsigned acc = drumless ? bit (A::kKeysPad) : style == 3 || style == 4 ? 0u : kDenseOk;
                add (nm, x, sr, A::kFullMix, acc, ! drumless, drumless ? 0.0 : st.bpm, true);
            }
            for (float above : { 6.0f, 9.0f, 12.0f })
                for (int lead : { 3, 1 })
                {
                    const double sr = rates[k % 3];
                    const ho::Stems st = ho::stems (sr, 9.0, 2000u + (uint64_t) (style * 53 + (int) above * 7 + lead), style);
                    Vec x = ho::mixStems (st, lead, above);
                    if (k % 4 == 1) ho::addNoise (x, -36.0f, 3000u + (uint64_t) k);
                    if (k % 5 == 2) ho::gain (x, -10.0f);
                    ++k;
                    std::snprintf (nm, sizeof (nm), "arr %s %s +%.0f dB @%.0fk", as[style], lead == 3 ? "voice" : "bass", above, sr / 1000.0);
                    const bool mayBeStem = (drumless || style == 3) && above >= 12.0f;   // no drum kit, stem 94 % of the energy
                    add (nm, x, sr, A::kFullMix, mayBeStem ? bit (lead == 3 ? A::kVocal : A::kBass) | bit (A::kKeysPad) : drumless ? bit (A::kKeysPad) : 0u,
                         ! mayBeStem);
                }
        }
        for (int v = 0; v < 3; ++v)
        {
            const double sr = rates[v];
            Vec x = ho::drums (sr, 70.0 + 30.0 * v, 9.0, 4000u + (uint64_t) v, 5, 0.0f, 0.5 + 0.2 * v);
            std::snprintf (nm, sizeof (nm), "ho drums trap 808 decay %.1f s @%.0fk", 0.5 + 0.2 * v, sr / 1000.0);
            add (nm, x, sr, A::kDrums, kDenseOk, true, 70.0 + 30.0 * v);
            x = ho::drums (sr, 72.0 + 6.0 * v, 9.0, 4100u + (uint64_t) v, 4);
            std::snprintf (nm, sizeof (nm), "ho drums one-drop %.0f @%.0fk", 72.0 + 6.0 * v, sr / 1000.0);
            add (nm, x, sr, A::kDrums, kDenseOk, true);
        }
        const char* ls[3] = { "synth lead", "distorted guitar lead", "pluck arp + echo" };
        const int lt[3] = { A::kKeysPad, A::kGuitar, A::kKeysPad };
        const unsigned la[3] = { bit (A::kVocal), 0u, bit (A::kGuitar) };
        for (int style = 0; style < 3; ++style)
            for (int v = 0; v < 2; ++v)
            {
                const double sr = rates[(style + v) % 3];
                const Vec x = ho::lead (sr, 96.0 + 14.0 * style + 9.0 * v, 9.0, 4200u + (uint64_t) (style * 3 + v), style);
                std::snprintf (nm, sizeof (nm), "ho %s @%.0fk", ls[style], sr / 1000.0);
                add (nm, x, sr, lt[style], la[style], false);
            }
    }

    // ------------------------------------------------------------------ risk cases: single sources that look partly like a second source
    std::printf ("  risk cases (recording faults, slap bass, 7-string, low piano, duet):\n");
    {
        for (int v = 0; v < 3; ++v)
        {
            const double sr = v == 1 ? 44100.0 : v == 2 ? 96000.0 : 48000.0;
            Vec x = ho::voice (sr, 9.0, 4300u + (uint64_t) v, v == 1 ? 105.0 : 190.0, v == 2 ? 1 : 0);
            ho::hum (x, sr, v == 1 ? 60.0 : 50.0, -40.0f);
            std::snprintf (nm, sizeof (nm), "ho voice + %s Hz hum -40 dB @%.0fk", v == 1 ? "60" : "50", sr / 1000.0);
            add (nm, x, sr, A::kVocal, 0u, false);
            x = ho::voice (sr, 9.0, 4310u + (uint64_t) v, v == 1 ? 120.0 : 210.0, v == 2 ? 1 : 0);
            ho::rumble (x, sr, -30.0f, 4320u + (uint64_t) v);
            std::snprintf (nm, sizeof (nm), "ho voice + rumble -30 dB @%.0fk", sr / 1000.0);
            add (nm, x, sr, A::kVocal, 0u, false);
            x = ho::voice (sr, 9.0, 4330u + (uint64_t) v, v == 1 ? 110.0 : 200.0, v == 2 ? 1 : 0);
            ho::plosives (x, sr, 1.0, 0.5f, 4340u + (uint64_t) v);
            std::snprintf (nm, sizeof (nm), "ho voice + plosive pops @%.0fk", sr / 1000.0);
            add (nm, x, sr, A::kVocal, 0u, false);
            x = ho::slapBass (sr, 96.0 + 10.0 * v, 9.0, 4350u + (uint64_t) v);
            std::snprintf (nm, sizeof (nm), "ho slap bass %.0f @%.0fk", 96.0 + 10.0 * v, sr / 1000.0);
            add (nm, x, sr, A::kBass, 0u, false);
            x = ho::sevenString (sr, 100.0 + 15.0 * v, 9.0, 4360u + (uint64_t) v);
            std::snprintf (nm, sizeof (nm), "ho 7-string riff (B1) @%.0fk", sr / 1000.0);
            add (nm, x, sr, A::kGuitar, bit (A::kBass), false);
            x = ho::lowPiano (sr, 70.0 + 12.0 * v, 9.0, 4370u + (uint64_t) v);
            std::snprintf (nm, sizeof (nm), "ho low piano octaves @%.0fk", sr / 1000.0);
            add (nm, x, sr, A::kKeysPad, bit (A::kGuitar) | bit (A::kBass), false);
            const Vec v1 = ho::voice (sr, 9.0, 4380u + (uint64_t) v, 200.0, 0, 92.0), v2 = ho::voice (sr, 9.0, 4390u + (uint64_t) v, 130.0, 0, 92.0);
            x = ho::sum ({ { &v1, 1.0f }, { &v2, 0.8f } });
            std::snprintf (nm, sizeof (nm), "ho two voices in harmony @%.0fk", sr / 1000.0);
            add (nm, x, sr, A::kVocal, bit (A::kFullMix), false);
        }
    }

    // ------------------------------------------------------------------ evaluation
    const Stats st = evaluate (results, true);
    int sigDrums = 0, sigDrumsOk = 0, sigMix = 0, sigMixOk = 0;
    for (const auto& res : results)
    {
        if (res.item.name.rfind ("sig drums", 0) == 0 && res.item.name.find ('+') == std::string::npos)
        { ++sigDrums; sigDrumsOk += res.rep.sourceClass == A::kDrums; }
        if (res.item.name.rfind ("sig fullMix", 0) == 0) { ++sigMix; sigMixOk += res.rep.sourceClass == A::kFullMix; }
    }
    int stemFwd = 0, stemFwdBad = 0, stemFwdMix = 0;
    for (const auto& res : results)
        if (res.item.name.rfind ("arr ", 0) == 0 && res.item.dense
            && (res.item.name.find ("voice +") != std::string::npos || res.item.name.find ("bass +") != std::string::npos))
        {
            ++stemFwd;
            stemFwdBad += res.rep.sourceClass == A::kVocal || res.rep.sourceClass == A::kBass;
            stemFwdMix += res.rep.sourceClass == A::kFullMix;
        }
    testkit::check (stemFwdBad == 0, "voice / bass 6..12 dB above a band with drums: never vocal / bass", "%d of %d (%d full mix)", stemFwdBad, stemFwd,
                    stemFwdMix);
    testkit::check (sigDrumsOk == sigDrums, "sig::drums at every tempo / seed / level / rate -> drums", "%d / %d", sigDrumsOk, sigDrums);
    testkit::check (sigMixOk == sigMix, "sig::fullMix (4..8 s, tempi, rates, levels, noise, loud bass) -> full mix", "%d / %d", sigMixOk, sigMix);
    testkit::check (st.denseBad == 0, "dense broadband material is never called bass or vocal", "%d violations", st.denseBad);
    testkit::check (st.harmful == 0, "no wrong single-source answer (only the safe full-mix fallback)", "%d harmful answers", st.harmful);
    testkit::check (st.confidentWrong == 0, "no unacceptable answer given with confidence >= kSureEnough", "%d", st.confidentWrong);
    testkit::check (st.right >= (int) (0.85 * st.n), "expected class for >= 85 % of held-out items", "%d / %d (%.1f %%)", st.right, st.n, 100.0 * st.right / st.n);
    testkit::check (st.acceptable + st.safeFallback == st.n, "every item: an acceptable answer or the unsure full-mix fallback", "%d + %d fallback / %d",
                    st.acceptable, st.safeFallback, st.n);
    testkit::check (st.calibrated, "confidence is calibrated (each bin at least as accurate as it claims)", "");
    testkit::check (st.safeSuggestions, "unsure answers get a gentle, safe suggestion", "");
    testkit::check (st.reasonsOk, "every suggestion explains itself", "");
    testkit::check (st.tempoBad == 0, "held-out tempi: exact, or octave flagged by low confidence", "%d of %d wrong (+ %d arrangement tempi wrong at a confidence below the %.2f the plugin uses)",
                    st.tempoBad, st.tempoN, st.tempoUnused, (double) kTempoUsed);

    // material unlike any source (white noise, a test tone): unsure -> full mix, safe start
    {
        const auto rn = analyseSignal (testkit::noise (48000.0, 6.0, 0.1f, 5), 48000.0);
        const auto rt = analyseSignal (testkit::sine (48000.0, 1000.0, 6.0, 0.3f), 48000.0);
        const auto sn = A::suggest (rn), stn = A::suggest (rt);
        const bool ok = rn.sourceClass == A::kFullMix && rn.classConfidence < A::kSureEnough && rt.sourceClass == A::kFullMix
                     && rt.classConfidence < A::kSureEnough && sn.magic <= 0.3f && stn.magic <= 0.3f;
        testkit::check (ok, "white noise / 1 kHz tone: unlike any source -> unsure full mix", "noise %.2f (atypicality %.2f), tone %.2f (%.2f)",
                        rn.classConfidence, rn.atypicality, rt.classConfidence, rt.atypicality);
    }
    return testkit::summary();
}
