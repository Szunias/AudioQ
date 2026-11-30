// CHARM - Analyzer ("Listen" assistant) unit tests with deterministic synthetic material (pure C++17).
//   g++ -std=c++17 -O2 -Wall -Wextra -Wshadow -pthread -I Source/dsp -I Tests/unit -I Tests Tests/unit/analyzer_test.cpp
//   run with --dump to print every feature of every item. Material the classifier was not designed around
//   is checked separately (and much more widely) in analyzer_heldout_test.cpp.

#include "Analyzer.h"
#include "TestKit.h"
#include "../CharmSignals.h"   // relative: the CMake unit targets only add Source/dsp and Tests/unit

#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <new>
#include <random>
#include <string>
#include <thread>

// ------------------------------------------------------------------ allocation counter (wait-free checks)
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
using Analyzer = charm::Analyzer;

//======================================================================================================
// Synthetic material
//======================================================================================================
namespace synth
{
constexpr double kPi2 = 6.283185307179586;

struct Rand
{
    std::mt19937 g;
    explicit Rand (unsigned seed) : g (seed * 2654435761u + 12345u) {}
    float uni (float a, float b) { return testkit::UniformReal<float> (a, b) (g); }
    float gauss() { return testkit::Normal<float> (0.0f, 1.0f) (g); }
    int pick (int n) { return testkit::UniformInt<int> (0, n - 1) (g); }
    bool chance (float p) { return uni (0.0f, 1.0f) < p; }
};

inline double midiHz (double m) { return 440.0 * std::pow (2.0, (m - 69.0) / 12.0); }

inline float polyBlep (double t, double dt)
{
    if (t < dt) { t /= dt; return (float) (t + t - t * t - 1.0); }
    if (t > 1.0 - dt) { t = (t - 1.0) / dt; return (float) (t * t + t + t + 1.0); }
    return 0.0f;
}

/** Band-limited (PolyBLEP) sawtooth. */
struct Saw
{
    double ph = 0;
    float next (double inc)
    {
        float v = (float) (2.0 * ph - 1.0) - polyBlep (ph, inc);
        ph += inc;
        if (ph >= 1.0) ph -= 1.0;
        return v;
    }
};

inline void normalise (Vec& v, float rmsDb)
{
    const double r = testkit::rms (v);
    if (r <= 0) return;
    const float g = (float) (std::pow (10.0, rmsDb / 20.0) / r);
    for (auto& s : v) s *= g;
}

inline void addAt (Vec& dst, const Vec& src, size_t at, float g)
{
    for (size_t i = 0; i < src.size() && at + i < dst.size(); ++i) dst[at + i] += g * src[i];
}

// ---------------------------------------------------------------- drums
inline Vec kick (double sr, Rand& rnd, float vel)
{
    Vec v ((size_t) (0.5 * sr));
    double ph = 0;
    const float f1 = rnd.uni (45.0f, 58.0f), f2 = rnd.uni (90.0f, 130.0f), decay = rnd.uni (0.14f, 0.24f);
    for (size_t i = 0; i < v.size(); ++i)
    {
        const double t = (double) i / sr;
        const double f = f1 + f2 * std::exp (-t / 0.03);
        ph += f / sr;
        const double body = std::sin (kPi2 * ph) * std::exp (-t / decay);
        const double click = rnd.gauss() * 0.35 * std::exp (-t / 0.0025);
        v[i] = vel * (float) (body + click);
    }
    return v;
}

inline Vec snare (double sr, Rand& rnd, float vel)
{
    Vec v ((size_t) (0.35 * sr));
    charm::Biquad bp, hp;
    bp.set (charm::Biquad::Type::bandpass, rnd.uni (1500.0f, 2400.0f), 0.6f, 0.0f, (float) sr);
    hp.set (charm::Biquad::Type::highpass, 500.0f, 0.7f, 0.0f, (float) sr);
    const float tone = rnd.uni (170.0f, 210.0f), nd = rnd.uni (0.09f, 0.15f);
    for (size_t i = 0; i < v.size(); ++i)
    {
        const double t = (double) i / sr;
        const double body = 0.55 * std::sin (kPi2 * tone * t) * std::exp (-t / 0.05);
        const double nz = 1.6 * hp.process (bp.process (rnd.gauss())) * std::exp (-t / nd);
        v[i] = vel * (float) (body + nz);
    }
    return v;
}

inline Vec hat (double sr, Rand& rnd, float vel, bool open)
{
    Vec v ((size_t) ((open ? 0.4 : 0.12) * sr));
    charm::Biquad hp1, hp2, pk;
    hp1.set (charm::Biquad::Type::highpass, 3000.0f, 0.7f, 0.0f, (float) sr);
    hp2.set (charm::Biquad::Type::highpass, 2500.0f, 0.6f, 0.0f, (float) sr);
    pk.set (charm::Biquad::Type::peak, rnd.uni (7000.0f, 9500.0f), 1.0f, 8.0f, (float) sr);
    const double d = open ? 0.13 : rnd.uni (0.025f, 0.04f);
    for (size_t i = 0; i < v.size(); ++i)
    {
        const double t = (double) i / sr;
        v[i] = vel * 0.7f * (float) (pk.process (hp2.process (hp1.process (rnd.gauss()))) * std::exp (-t / d));
    }
    return v;
}

inline Vec clap (double sr, Rand& rnd, float vel)
{
    Vec v ((size_t) (0.3 * sr));
    charm::Biquad bp;
    bp.set (charm::Biquad::Type::bandpass, rnd.uni (1000.0f, 1400.0f), 0.9f, 0.0f, (float) sr);
    for (size_t i = 0; i < v.size(); ++i)
    {
        const double t = (double) i / sr;
        double env = std::exp (-t / 0.09);
        for (double b : { 0.0, 0.011, 0.022 }) if (t >= b && t < b + 0.008) env += 0.8 * std::exp (-(t - b) / 0.003);
        v[i] = vel * 1.8f * (float) (bp.process (rnd.gauss()) * env);
    }
    return v;
}

/** style 0 rock/pop backbeat, 1 hip-hop (swung), 2 house four-on-the-floor, 3 pop with 16th hats */
inline Vec drums (double sr, double bpm, double seconds, unsigned seed, int style)
{
    Rand rnd (seed);
    Vec out ((size_t) (seconds * sr), 0.0f);
    const double step = 60.0 / bpm / 4.0;   // 16th
    const int steps = (int) (seconds / step) + 1;
    const float swing = style == 1 ? 0.12f : 0.0f;
    for (int s = 0; s < steps; ++s)
    {
        const int p = s % 16;
        const int bar = s / 16;
        double t = s * step + ((p % 4) == 2 ? swing * 2 * step : 0.0);
        auto at = [&] (double extraJitter)
        {
            const double tt = t + 0.002 * rnd.gauss() + extraJitter;
            return (size_t) std::max (0.0, tt * sr);
        };
        auto vel = [&] (float base) { return base * rnd.uni (0.85f, 1.0f); };
        bool k = false, sn = false, hc = false, ho = false, cl = false;
        float hv = 0.5f;
        switch (style)
        {
            case 0: k = p == 0 || p == 8 || (p == 10 && bar % 2 == 1); sn = p == 4 || p == 12; hc = p % 2 == 0; hv = p % 4 == 0 ? 0.6f : 0.4f; break;
            case 1: k = p == 0 || p == 7 || p == 10 || (p == 3 && bar % 2 == 0); sn = p == 4 || p == 12; hc = p % 2 == 0; hv = 0.45f; break;
            case 2: k = p % 4 == 0; cl = p == 4 || p == 12; ho = p % 4 == 2; hc = p % 2 == 1; hv = 0.3f; break;
            default: k = p == 0 || p == 8 || (p == 6 && bar % 2 == 0); sn = p == 4 || p == 12; hc = true; hv = p % 2 == 0 ? 0.45f : 0.25f; break;
        }
        if (k)  addAt (out, kick (sr, rnd, vel (1.0f)), at (0), 1.0f);
        if (sn) addAt (out, snare (sr, rnd, vel (0.8f)), at (0), 1.0f);
        if (cl) addAt (out, clap (sr, rnd, vel (0.8f)), at (0), 1.0f);
        if (hc) addAt (out, hat (sr, rnd, vel (hv), false), at (0), 1.0f);
        if (ho) addAt (out, hat (sr, rnd, vel (0.45f), true), at (0), 1.0f);
    }
    normalise (out, -20.0f);
    return out;
}

// ---------------------------------------------------------------- vocal
/** Glottal pulses with vibrato / portamento through moving formants, syllabic envelope, consonants. */
inline Vec vocal (double sr, double seconds, unsigned seed, double lowHz = 110.0, double vibratoScale = 1.0)
{
    Rand rnd (seed);
    const size_t n = (size_t) (seconds * sr);
    Vec out (n, 0.0f);

    struct Syl { double t0, dur, midi; int vowel; int cons; };
    std::vector<Syl> syl;
    {
        const double baseMidi = 12.0 * std::log2 (lowHz / 440.0) + 69.0;
        const int scale[] = { 0, 2, 4, 7, 9, 12 };
        double t = rnd.uni (0.05f, 0.3f);
        while (t < seconds)
        {
            const int count = 4 + rnd.pick (6);
            int deg = rnd.pick (6);
            for (int i = 0; i < count && t < seconds; ++i)
            {
                deg = std::clamp (deg + rnd.pick (5) - 2, 0, 5);
                const bool last = i == count - 1;
                const double dur = last ? rnd.uni (0.5f, 0.9f) : rnd.uni (0.14f, 0.42f);
                syl.push_back ({ t, dur, baseMidi + scale[deg] + (rnd.chance (0.2f) ? 12 : 0) * 0.0, rnd.pick (5), rnd.pick (3) });
                t += dur + rnd.uni (0.02f, 0.07f);
            }
            t += rnd.uni (0.3f, 0.75f);
        }
    }

    static const float formants[5][4] = { { 730, 1090, 2440, 3400 }, { 530, 1840, 2480, 3500 }, { 270, 2290, 3010, 3500 },
                                          { 570, 840, 2410, 3300 }, { 300, 870, 2240, 3300 } };
    static const float bws[4] = { 80, 100, 140, 180 };
    static const float gains[4] = { 1.0f, 0.7f, 0.45f, 0.3f };
    charm::Biquad fb[4];
    float fcur[4] = { 730, 1090, 2440, 3400 };
    charm::Biquad fric;
    fric.set (charm::Biquad::Type::highpass, 3500.0f, 0.7f, 0.0f, (float) sr);

    const float vibRate = rnd.uni (5.0f, 6.2f), vibDepth = rnd.uni (30.0f, 55.0f);
    double ph = 0, vibPh = rnd.uni (0.0f, 1.0f), drift = 0, prevMidi = syl.empty() ? 50.0 : syl[0].midi;
    size_t si = 0;
    float prevG = 0;
    for (size_t i = 0; i < n; ++i)
    {
        const double t = (double) i / sr;
        while (si + 1 < syl.size() && t >= syl[si + 1].t0 - 0.03) { prevMidi = syl[si].midi; ++si; }
        const Syl& s = syl[si];
        const double tl = t - s.t0;

        // amplitude envelope of the voiced part
        const double att = 0.06, rel = 0.09;
        double env = 0;
        if (tl >= 0 && tl < s.dur)
        {
            env = tl < att ? 0.5 - 0.5 * std::cos (synth::kPi2 * 0.5 * tl / att) : 1.0;
            if (tl > s.dur - rel) env *= 0.5 + 0.5 * std::cos (synth::kPi2 * 0.5 * (tl - (s.dur - rel)) / rel);
        }
        // pitch: portamento from the previous note, delayed vibrato, slow drift
        const double glide = std::min (1.0, std::max (0.0, tl / 0.06));
        double midi = prevMidi + (s.midi - prevMidi) * (0.5 - 0.5 * std::cos (synth::kPi2 * 0.5 * glide));
        vibPh += vibRate / sr;
        const double vibAmt = std::min (1.0, std::max (0.0, (tl - 0.12) / 0.25)) * vibDepth;
        drift += 1e-4 * rnd.gauss() - drift * 2e-5;
        midi += vibratoScale * ((vibAmt * std::sin (synth::kPi2 * vibPh)) / 100.0 + drift);
        const double f0 = midiHz (midi);
        ph += f0 / sr;
        if (ph >= 1.0) ph -= 1.0;
        // Rosenberg glottal flow, then its derivative (lip radiation)
        const double tp = 0.42, tn = 0.16;
        double g = 0;
        if (ph < tp) g = 0.5 * (1.0 - std::cos (synth::kPi2 * 0.5 * ph / tp));
        else if (ph < tp + tn) g = std::cos (synth::kPi2 * 0.25 * (ph - tp) / tn);
        const float dg = (float) g - prevG;
        prevG = (float) g;
        const float src = (float) (env * (dg * 30.0f + 0.04 * rnd.gauss() * g));

        // formants glide towards the vowel of the syllable
        if ((i & 31) == 0)
            for (int k = 0; k < 4; ++k)
            {
                fcur[k] += 0.12f * (formants[s.vowel][k] - fcur[k]);
                fb[k].set (charm::Biquad::Type::bandpass, fcur[k], fcur[k] / bws[k], 0.0f, (float) sr);
            }
        float y = 0;
        for (int k = 0; k < 4; ++k) y += gains[k] * fb[k].process (src);

        // consonants just before the vowel: fricative hiss (cons 1) or plosive burst (cons 2)
        float c = 0;
        if (s.cons == 1 && tl > -0.06 && tl < 0.01) c = 0.25f * fric.process (rnd.gauss());
        else if (s.cons == 2 && tl > -0.012 && tl < 0.0) c = 0.5f * fric.process (rnd.gauss());
        out[i] = y + c;
    }
    normalise (out, -20.0f);
    return out;
}

// ---------------------------------------------------------------- bass
inline Vec bass (double sr, double seconds, unsigned seed, double bpm = 0)
{
    Rand rnd (seed);
    if (bpm <= 0) bpm = rnd.uni (88.0f, 124.0f);
    const size_t n = (size_t) (seconds * sr);
    Vec out (n, 0.0f);
    const double eighth = 30.0 / bpm;
    const int roots[] = { 40, 45, 38, 43, 36, 41 };   // E1 A1 D1 G1 C1 F1
    const int r0 = rnd.pick (6);
    Saw saw;
    charm::Biquad lp;
    double sinePh = 0;
    const float cutBase = rnd.uni (220.0f, 380.0f), cutEnv = rnd.uni (400.0f, 900.0f);
    int slot = -1; double noteStart = 0, noteLen = 0, hz = 55;
    bool on = false;
    for (size_t i = 0; i < n; ++i)
    {
        const double t = (double) i / sr;
        const int sl = (int) (t / eighth);
        if (sl != slot)
        {
            slot = sl;
            const int bar = sl / 8;
            if (rnd.chance (0.78f) || sl % 8 == 0)
            {
                const int root = roots[(r0 + bar) % 6];
                const int offs[] = { 0, 0, 0, 7, 12, 10, 5 };
                hz = midiHz (root + offs[rnd.pick (7)]);
                noteStart = sl * eighth;
                noteLen = eighth * (rnd.chance (0.3f) ? 1.9 : rnd.uni (0.55f, 0.92f));
                on = true;
            }
        }
        const double tl = t - noteStart;
        double env = 0;
        if (on && tl < noteLen)
        {
            env = std::min (1.0, tl / 0.004) * (0.7 + 0.3 * std::exp (-tl / 0.15));
            if (tl > noteLen - 0.02) env *= (noteLen - tl) / 0.02;
        }
        if ((i & 31) == 0) lp.set (charm::Biquad::Type::lowpass, (float) (cutBase + cutEnv * std::exp (-tl / 0.09)), 0.9f, 0.0f, (float) sr);
        sinePh += hz / sr;
        if (sinePh >= 1.0) sinePh -= 1.0;
        const float raw = 0.6f * saw.next (hz / sr) + 0.8f * (float) std::sin (kPi2 * sinePh);
        out[i] = (float) env * lp.process (raw);
    }
    normalise (out, -20.0f);
    return out;
}

// ---------------------------------------------------------------- pad
inline Vec pad (double sr, double seconds, unsigned seed)
{
    Rand rnd (seed);
    const size_t n = (size_t) (seconds * sr);
    Vec out (n, 0.0f);
    static const int chords[6][4] = { { 57, 60, 64, 67 }, { 53, 57, 60, 64 }, { 48, 55, 60, 64 },
                                      { 55, 59, 62, 67 }, { 50, 57, 60, 65 }, { 52, 55, 59, 64 } };
    const double chordLen = rnd.uni (1.8f, 2.6f), attack = rnd.uni (0.8f, 1.4f), release = 1.0;
    const int c0 = rnd.pick (6);
    const int numChords = (int) (seconds / chordLen) + 2;
    const float cutoff = rnd.uni (1400.0f, 2400.0f);
    for (int c = 0; c < numChords; ++c)
    {
        const int* notes = chords[(c0 + c) % 6];
        const double t0 = c * chordLen - (c == 0 ? 0.0 : 0.0);
        Saw saws[12];
        double incs[12];
        for (int v = 0; v < 12; ++v)
        {
            const double det = (v % 3 == 0 ? -8.0 : v % 3 == 1 ? 0.0 : 7.0) + rnd.uni (-2.0f, 2.0f);
            incs[v] = midiHz (notes[v / 3] + det / 100.0) / sr;
            saws[v].ph = rnd.uni (0.0f, 1.0f);
        }
        const size_t a = (size_t) (t0 * sr), b = std::min (n, (size_t) ((t0 + chordLen + release) * sr));
        for (size_t i = a; i < b; ++i)
        {
            const double tl = (double) (i - a) / sr;
            double env = tl < attack ? 0.5 - 0.5 * std::cos (kPi2 * 0.5 * tl / attack) : 1.0;
            if (tl > chordLen) env *= 0.5 + 0.5 * std::cos (kPi2 * 0.5 * std::min (1.0, (tl - chordLen) / release));
            float s = 0;
            for (int v = 0; v < 12; ++v) s += saws[v].next (incs[v]);
            out[i] += (float) env * s * 0.1f;
        }
    }
    charm::Biquad lp1, lp2;
    for (size_t i = 0; i < n; ++i)
    {
        if ((i & 63) == 0)
        {
            const float fc = cutoff * (1.0f + 0.2f * (float) std::sin (kPi2 * 0.15 * (double) i / sr));
            lp1.set (charm::Biquad::Type::lowpass, fc, 0.7f, 0.0f, (float) sr);
            lp2.set (charm::Biquad::Type::lowpass, fc * 1.3f, 0.6f, 0.0f, (float) sr);
        }
        out[i] = lp2.process (lp1.process (out[i]));
    }
    normalise (out, -20.0f);
    return out;
}

// ---------------------------------------------------------------- guitar (Karplus-Strong strums)
inline Vec guitar (double sr, double seconds, unsigned seed, double bpm = 0)
{
    Rand rnd (seed);
    if (bpm <= 0) bpm = rnd.uni (84.0f, 116.0f);
    const size_t n = (size_t) (seconds * sr);
    Vec out (n, 0.0f);
    // open chord shapes, MIDI per string low E .. high e (-1 = muted)
    static const int shapes[7][6] = { { 40, 47, 52, 56, 59, 64 }, { -1, 45, 52, 57, 61, 64 }, { -1, -1, 50, 57, 62, 66 },
                                      { 43, 47, 50, 55, 59, 67 }, { -1, 48, 52, 55, 60, 64 }, { 40, 47, 52, 55, 59, 64 },
                                      { -1, 45, 52, 57, 60, 64 } };
    struct Str { charm::DelayLine d; double delay = 100; float prev = 0; float rho = 0.997f; int excLeft = 0; float excGain = 0; charm::OnePole lp; float damp = 1; };
    Str strings[6];
    for (int s = 0; s < 6; ++s) { strings[s].d.prepare ((int) (sr / 60.0) + 8); strings[s].rho = 0.9965f + 0.0003f * (5 - s); }
    // strum events
    struct Ev { size_t at; int string; float vel; int midi; };
    std::vector<Ev> ev;
    const double eighth = 30.0 / bpm;
    static const int downUp[8] = { 1, 0, 1, -1, 0, -1, 1, -1 };   // 1 down, -1 up, 0 rest
    const int c0 = rnd.pick (7);
    for (int e = 0; e * eighth < seconds; ++e)
    {
        const int dir = downUp[e % 8];
        if (dir == 0) continue;
        const int* shape = shapes[(c0 + e / 16) % 7];
        const double spread = rnd.uni (0.006f, 0.012f);
        const float vel = (dir > 0 ? 1.0f : 0.6f) * rnd.uni (0.8f, 1.0f);
        int k = 0;
        for (int j = 0; j < 6; ++j)
        {
            const int s = dir > 0 ? j : 5 - j;
            if (dir < 0 && j >= 4) break;           // up-strums catch the top strings
            if (shape[s] < 0) continue;
            const double t = e * eighth + k * spread + 0.003 * rnd.gauss();
            ev.push_back ({ (size_t) std::max (0.0, t * sr), s, vel * rnd.uni (0.85f, 1.0f), shape[s] });
            ++k;
        }
    }
    std::sort (ev.begin(), ev.end(), [] (const Ev& a, const Ev& b) { return a.at < b.at; });
    size_t ei = 0;
    const float bright = rnd.uni (2500.0f, 5000.0f);
    for (auto& s : strings) s.lp.setCutoff (bright, (float) sr);
    charm::Biquad body, shelf;
    body.set (charm::Biquad::Type::peak, 210.0f, 1.2f, 3.0f, (float) sr);
    shelf.set (charm::Biquad::Type::highShelf, 4000.0f, 0.7f, -4.0f, (float) sr);
    for (size_t i = 0; i < n; ++i)
    {
        while (ei < ev.size() && ev[ei].at <= i)
        {
            Str& s = strings[ev[ei].string];
            s.delay = sr / midiHz (ev[ei].midi) - 0.5;
            s.excLeft = (int) s.delay;
            s.excGain = ev[ei].vel;
            ++ei;
        }
        float mix = 0;
        for (auto& s : strings)
        {
            const float yv = s.d.read ((float) s.delay);
            float x = 0;
            float fbk = s.rho;
            if (s.excLeft > 0) { x = s.excGain * s.lp.process (rnd.uni (-1.0f, 1.0f)); --s.excLeft; fbk *= 0.5f; }
            const float lpOut = 0.5f * (yv + s.prev);
            s.prev = yv;
            s.d.push (charm::sanitize (fbk * lpOut + x));
            mix += yv;
        }
        out[i] = shelf.process (body.process (mix));
    }
    normalise (out, -20.0f);
    return out;
}

// ---------------------------------------------------------------- full mix
inline Vec fullMix (double sr, double seconds, unsigned seed)
{
    Rand rnd (seed);
    const double bpm = rnd.uni (86.0f, 128.0f);
    Vec d = drums (sr, bpm, seconds, seed + 1, rnd.pick (4));
    Vec b = bass (sr, seconds, seed + 2, bpm);
    Vec p = (seed % 2) ? guitar (sr, seconds, seed + 3, bpm) : pad (sr, seconds, seed + 3);
    Vec v = vocal (sr, seconds, seed + 4, rnd.uni (110.0f, 200.0f));
    Vec out (d.size());
    for (size_t i = 0; i < out.size(); ++i) out[i] = 1.0f * d[i] + 0.8f * b[i] + 0.55f * p[i] + 0.75f * v[i];
    normalise (out, -20.0f);
    return out;
}

inline Vec make (int cls, double sr, double seconds, unsigned seed)
{
    Rand rnd (seed + 99);
    switch (cls)
    {
        case Analyzer::kVocal:   return vocal (sr, seconds, seed, rnd.uni (110.0f, 220.0f));
        case Analyzer::kDrums:   return drums (sr, rnd.uni (80.0f, 140.0f), seconds, seed, rnd.pick (4));
        case Analyzer::kBass:    return bass (sr, seconds, seed);
        case Analyzer::kKeysPad: return pad (sr, seconds, seed);
        case Analyzer::kGuitar:  return guitar (sr, seconds, seed);
        default:                 return fullMix (sr, seconds, seed);
    }
}

inline void addNoise (Vec& v, float relDb, unsigned seed)
{
    std::mt19937 g (seed);
    testkit::Normal<float> nd (0.0f, 1.0f);
    const float a = (float) (testkit::rms (v) * std::pow (10.0, relDb / 20.0));
    for (auto& s : v) s += a * nd (g);
}

inline void scale (Vec& v, float g) { for (auto& s : v) s *= g; }

/** a + b with b at relDb re the RMS of a (a "stem-forward" layer: a dominates). */
inline Vec layer (const Vec& a, const Vec& b, float relDb)
{
    const double g = testkit::rms (a) / std::max (1e-12, testkit::rms (b)) * std::pow (10.0, relDb / 20.0);
    Vec out (std::max (a.size(), b.size()), 0.0f);
    for (size_t i = 0; i < a.size(); ++i) out[i] += a[i];
    for (size_t i = 0; i < b.size(); ++i) out[i] += (float) g * b[i];
    return out;
}

/** Round 4: a kick + hats loop with no snare or clap - kick on every beat (decay `kickDecay`, 0.6+ s is an 808), hats on
    the eighths and quiet sixteenths; tonal hats are four inharmonic partials (2.9 / 3.7 / 4.4 / 5.3 kHz) with a 40 ms
    decay (a metallic hat, not noise), the others synth::hat. hats = false: the kick alone. */
inline Vec kickHats (double sr, double bpm, double seconds, unsigned seed, bool hats, bool tonal, float kickDecay = 0.0f)
{
    Rand rnd (seed);
    Vec out ((size_t) (seconds * sr), 0.0f);
    const double six = 15.0 / bpm;
    for (int s = 0; s * six < seconds; ++s)
    {
        const size_t at = (size_t) std::max (0.0, (s * six + 0.002 * rnd.gauss()) * sr);
        if (s % 4 == 0)
        {
            Vec k = kick (sr, rnd, rnd.uni (0.9f, 1.0f));
            if (kickDecay > 0.0f)   // a long, tuned 808: the same body with a longer decay
            {
                k.assign ((size_t) (std::min (2.0, 5.0 * kickDecay) * sr), 0.0f);
                double ph = 0;
                for (size_t i = 0; i < k.size(); ++i)
                {
                    const double t = (double) i / sr;
                    ph += 48.0 * (1.0 + 1.5 * std::exp (-t / 0.03)) / sr;
                    k[i] = (float) (std::tanh (2.0 * std::sin (kPi2 * ph)) * std::exp (-t / kickDecay));
                }
            }
            addAt (out, k, at, 1.0f);
        }
        if (! hats) continue;
        const float vel = (s % 2 == 0 ? 0.35f : 0.18f) * rnd.uni (0.85f, 1.0f);
        if (! tonal) { addAt (out, hat (sr, rnd, vel, false), at, 1.0f); continue; }
        static const double partials[4] = { 2900.0, 3700.0, 4400.0, 5300.0 };
        Vec h ((size_t) (0.2 * sr), 0.0f);
        for (int p = 0; p < 4; ++p)
        {
            const double ph0 = rnd.uni (0.0f, 1.0f);
            for (size_t i = 0; i < h.size(); ++i)
                h[i] += (float) (0.25 * std::sin (kPi2 * (ph0 + partials[p] * (double) i / sr)) * std::exp (-(double) i / (0.04 * sr)));
        }
        addAt (out, h, at, vel);
    }
    normalise (out, -20.0f);
    return out;
}

/** Round 4: a sub-bass line with portamento - a sine (or tanh-driven) at 41 .. 73 Hz, gliding to each new note. */
inline Vec subGlide (double sr, double bpm, double seconds, unsigned seed, bool driven)
{
    Rand rnd (seed);
    Vec out ((size_t) (seconds * sr), 0.0f);
    static const double notes[5] = { 41.2, 49.0, 55.0, 65.4, 73.4 };
    const double eighth = 30.0 / bpm;
    double lf = std::log (notes[0]), target = lf, ph = 0, next = 0;
    for (size_t i = 0; i < out.size(); ++i)
    {
        const double t = (double) i / sr;
        if (t >= next) { target = std::log (notes[rnd.pick (5)]); next += eighth * (rnd.chance (0.5f) ? 2.0 : 1.0); }
        lf = target + (lf - target) * std::exp (-1.0 / (0.03 * sr));   // ~100 ms glide
        ph += std::exp (lf) / sr;
        const double s = std::sin (kPi2 * ph);
        out[i] = (float) (driven ? std::tanh (2.5 * s) : s);
    }
    normalise (out, -20.0f);
    return out;
}

/** Round 5: organ chords - two band-limited saws per note (8' and 4'), a 2-pole low-pass at 3.2 kHz, gated with 4 ms
    edges: held a bar each with a 6.5 Hz tremolo (+-1.5 dB, a rotary speaker's), or 110 ms chops on the off-beats. */
inline Vec organChords (double sr, double bpm, double seconds, unsigned seed, bool chops)
{
    Rand rnd (seed);
    const size_t n = (size_t) (seconds * sr);
    Vec out (n, 0.0f);
    static const int chords[4][4] = { { 60, 64, 67, 72 }, { 57, 60, 64, 69 }, { 62, 65, 69, 74 }, { 55, 59, 62, 67 } };
    const double beat = 60.0 / bpm, bar = 4.0 * beat;
    Saw saws[8];
    for (auto& s : saws) s.ph = rnd.uni (0.0f, 1.0f);
    charm::Biquad lp;
    lp.set (charm::Biquad::Type::lowpass, 3200.0f, 0.7f, 0.0f, (float) sr);
    for (size_t i = 0; i < n; ++i)
    {
        const double t = (double) i / sr;
        const int c = (int) (t / bar) % 4;
        double env;
        if (chops)
        {
            const double inHalf = std::fmod (t, 0.5 * beat), half = std::floor (t / (0.5 * beat));
            env = ((int) half % 2 == 1) ? std::min ({ 1.0, inHalf / 0.004, std::max (0.0, (0.11 - inHalf) / 0.004) }) : 0.0;
        }
        else
        {
            const double inBar = std::fmod (t, bar);
            env = std::min ({ 1.0, inBar / 0.004, std::max (0.0, (bar - 0.01 - inBar) / 0.004) }) * (1.0 + 0.17 * std::sin (kPi2 * 6.5 * t));
        }
        float s = 0;
        for (int k = 0; k < 4; ++k)
        {
            const double f = midiHz (chords[c][k]);
            s += saws[k].next (f / sr) + 0.6f * saws[k + 4].next (2.0 * f / sr);
        }
        out[i] = lp.process ((float) env * s * 0.15f);
    }
    normalise (out, -20.0f);
    return out;
}

/** Round 5: a bright picked bass line, additive: the harmonics of each note (E1 .. A2) up to 4 kHz with the weights of a
    string plucked at 1/12 of its length (sin (pi n / 12) / n: near the bridge, so bright), each decaying with
    tau = 1.2 s / (1 + (f / 1.5 kHz)^2) (the top dies first), released over 15 ms at 75 % of the eighth. extraBright: plucked at
    1/24 with a hard pick (the top lasts: 3 kHz), a faster decay (0.5 s) - the bright, percussive bass a piano prototype can claim. */
inline Vec pickedBass (double sr, double bpm, double seconds, unsigned seed, bool extraBright = false)
{
    const double pickDiv = extraBright ? 24.0 : 12.0, tau0 = extraBright ? 0.5 : 1.2, fd = extraBright ? 3000.0 : 1500.0;
    Rand rnd (seed);
    const size_t n = (size_t) (seconds * sr);
    Vec out (n, 0.0f);
    static const int notes[8] = { 28, 28, 40, 28, 35, 33, 31, 33 };
    const double eighth = 30.0 / bpm;
    for (int s = 0; s * eighth < seconds; ++s)
    {
        const double f0 = midiHz (notes[(s + rnd.pick (2)) % 8]), len = 0.75 * eighth, vel = (s % 2 ? 0.8 : 1.0) * rnd.uni (0.85f, 1.0f);
        const size_t at = (size_t) (s * eighth * sr), m = (size_t) ((len + 0.015) * sr);
        for (int h = 1; h * f0 < 4000.0; ++h)
        {
            const double f = h * f0, amp = vel * std::sin (3.141592653589793 * h / pickDiv) / h, tau = tau0 / (1.0 + (f / fd) * (f / fd));
            const double ph = rnd.uni (0.0f, 1.0f);
            for (size_t i = 0; i < m && at + i < n; ++i)
            {
                const double t = (double) i / sr;
                const double rel = t > len ? std::max (0.0, 1.0 - (t - len) / 0.015) : 1.0;
                out[at + i] += (float) (amp * rel * std::min (1.0, t / 0.0007) * std::exp (-t / tau) * std::sin (kPi2 * (ph + f * t)));
            }
        }
    }
    normalise (out, -20.0f);
    return out;
}

/** Round 5: a tom / rim groove with no hats, snare or clap - two toms (110 and 165 Hz, modes 1 and 1.59) whose pitch falls by a
    quarter in ~50 ms after each hit, rim clicks (a 1.3 kHz wood mode + a 3 ms noise crack) on the off-beats, a kick on 1. */
inline Vec tomGroove (double sr, double bpm, double seconds, unsigned seed)
{
    Rand rnd (seed);
    Vec out ((size_t) (seconds * sr), 0.0f);
    const double six = 15.0 / bpm;
    static const int pat[16] = { 3, 0, 0, 1, 0, 2, 0, 1, 0, 0, 2, 0, 1, 0, 2, 0 };
    for (int s = 0; s * six < seconds; ++s)
    {
        const size_t at = (size_t) (std::max (0.0, s * six + 0.002 * rnd.gauss()) * sr);
        const int q = s % 16;
        if (pat[q] == 3) addAt (out, kick (sr, rnd, 1.0f), at, 1.0f);
        if (pat[q] == 1 || pat[q] == 2)
        {
            const double f0 = pat[q] == 1 ? 110.0 : 165.0;
            Vec v ((size_t) (0.6 * sr));
            double ph = 0.0;
            for (size_t i = 0; i < v.size(); ++i)
            {
                const double t = (double) i / sr;
                ph += f0 * (1.0 + 0.25 * std::exp (-t / 0.05)) / sr;
                v[i] = (float) (std::exp (-t / 0.22) * std::sin (kPi2 * ph) + 0.4 * std::exp (-t / 0.12) * std::sin (kPi2 * 1.59 * ph));
            }
            addAt (out, v, at, rnd.uni (0.7f, 0.9f));
        }
        if (q % 4 == 2)
        {
            Vec v ((size_t) (0.08 * sr));
            for (size_t i = 0; i < v.size(); ++i)
            {
                const double t = (double) i / sr;
                v[i] = (float) (std::exp (-t / 0.02) * std::sin (kPi2 * 1300.0 * t) + (t < 0.003 ? 0.6 * rnd.uni (-1.0f, 1.0f) : 0.0));
            }
            addAt (out, v, at, 0.35f);
        }
    }
    normalise (out, -20.0f);
    return out;
}

/** Plosive pops on a close mic: 32 Hz one-and-a-half-cycle bumps, 60 % of the peak, every 0.9 s. */
inline void addPlosives (Vec& v, double sr)
{
    const double pk = testkit::peak (v);
    for (double t = 0.4; t + 0.1 < (double) v.size() / sr; t += 0.9)
        for (int i = 0; i < (int) (0.05 * sr); ++i)
            v[(size_t) (t * sr) + (size_t) i] += (float) (0.6 * pk * std::sin (2.0 * testkit::kPi * 32.0 * i / sr) * std::exp (-i / (0.015 * sr)));
}

/** Small room (Schroeder: 4 damped combs + 2 allpasses), mixed in at wetDb re the dry RMS. */
inline void addRoom (Vec& v, double sr, float rt60, float wetDb)
{
    const double combMs[4] = { 29.7, 37.1, 41.1, 43.7 };
    charm::DelayLine comb[4];
    float lp[4] = {};
    float g[4];
    for (int k = 0; k < 4; ++k)
    {
        comb[k].prepare ((int) (combMs[k] * 1e-3 * sr) + 4);
        g[k] = (float) std::pow (10.0, -3.0 * combMs[k] * 1e-3 / rt60);
    }
    charm::Allpass ap[2];
    ap[0].prepare ((int) (0.006 * sr)); ap[0].delay = (float) (0.005 * sr); ap[0].g = 0.7f;
    ap[1].prepare ((int) (0.003 * sr)); ap[1].delay = (float) (0.0017 * sr); ap[1].g = 0.7f;
    Vec wet (v.size());
    for (size_t i = 0; i < v.size(); ++i)
    {
        float s = 0;
        for (int k = 0; k < 4; ++k)
        {
            const float y = comb[k].read ((float) (combMs[k] * 1e-3 * sr));
            lp[k] = y + 0.3f * (lp[k] - y);
            comb[k].push (charm::sanitize (v[i] + g[k] * lp[k]));
            s += y;
        }
        wet[i] = ap[1].process (ap[0].process (0.25f * s));
    }
    const float gw = (float) (testkit::rms (v) / std::max (1e-12, testkit::rms (wet)) * std::pow (10.0, wetDb / 20.0));
    for (size_t i = 0; i < v.size(); ++i) v[i] += gw * wet[i];
}
} // namespace synth

//======================================================================================================
namespace
{
bool gDump = false;

Analyzer::Report analyseSignal (const Vec& x, double sr, int block = 512)
{
    static Analyzer a;   // reused (prepare is the expensive part only on rate changes)
    static double preparedRate = 0;
    if (! charm::exactlyEqual (preparedRate, sr)) { a.prepare (sr, block); preparedRate = sr; }
    a.reset();
    for (size_t off = 0; off < x.size(); off += (size_t) block)
        a.push (x.data() + off, (int) std::min<size_t> ((size_t) block, x.size() - off));
    Analyzer::Report r;
    a.analyse (r);
    return r;
}

void dumpHeader()
{
    std::printf ("    %-26s %-9s %5s %6s %5s %6s %6s %5s %5s %5s %5s %5s %5s %5s %5s %6s %5s\n", "item", "class", "conf", "bpm", "bconf",
                 "cent", "flat", "low", "ons", "reg", "psal", "wob", "dr", "att", "crst", "lvl", "ostr");
}

void dumpRow (const char* name, const Analyzer::Report& r)
{
    const auto& f = r.features;
    std::printf ("    %-26s %-9.9s %5.2f %6.1f %5.2f %6.0f %6.3f %5.2f %5.2f %5.2f %5.2f %5.1f %5.1f %5.2f %5.1f %6.1f %5.2f\n", name,
                 Analyzer::className (r.sourceClass), r.classConfidence, r.bpm, r.bpmConfidence, r.brightness, f.flatness,
                 f.lowRatio, r.onsetsPerSecond, f.regularity, f.pitchSalience, f.pitchWobble, f.dynamicRangeDb, f.attackSteepness,
                 r.crestDb, r.levelDb, f.onsetStrength);
    std::printf ("      shape: upHarm %.2f upFlat %.2f bursts %.1f/s comod %+.2f extent %.2f oct swing %.1f dB | brightness decay %+.1f dB/s, mid sustain %.2f\n",
                 f.upperHarmonicity, f.upperFlatness, f.noiseBurstsPerSecond, f.bandComodulation, f.spectralExtent, f.balanceSwingDb, f.brightnessDecay,
                 f.midSustain);
    std::printf ("      layering: coherence %.2f (%.0f %% of frames) sub-bass %.1f dB top %.1f dB -> %.2f\n", f.upperCoherence,
                 100.0 * f.coherenceFrames, f.subBassDb, f.upperShareDb, r.layering);
    std::printf ("      p:");
    for (int c = 0; c < Analyzer::kNumClasses; ++c) std::printf (" %s %.2f", Analyzer::className (c), r.classScores[c]);
    std::printf ("  atypicality %.2f\n", r.atypicality);
}
} // namespace

/** --stress: wide statistics over many seeds / tempi / conditions (informational, no pass/fail). */
int stress()
{
    std::printf ("stress: tempo sweep 60..190 BPM x 4 styles\n");
    int ex = 0, oc = 0, other = 0;
    double confEx = 0, confOc = 0;
    for (int bpm = 60; bpm <= 190; bpm += 5)
        for (int style = 0; style < 4; ++style)
        {
            const auto r = analyseSignal (synth::drums (48000.0, bpm, 10.0, 3000u + (unsigned) (bpm * 7 + style), style), 48000.0);
            const bool e = std::abs (r.bpm - bpm) <= 1.0f;
            const bool o = ! e && (std::abs (r.bpm - 2 * bpm) <= 2.0f || std::abs (r.bpm - 0.5f * bpm) <= 1.0f);
            ex += e; oc += o; other += ! e && ! o;
            if (e) confEx += r.bpmConfidence; else if (o) confOc += r.bpmConfidence;
            if (! e) std::printf ("    %3d BPM style %d -> %6.2f conf %.2f alt %.1f\n", bpm, style, r.bpm, r.bpmConfidence, r.bpmAlternative);
        }
    std::printf ("  exact %d, octave %d, other %d; mean conf exact %.2f, octave %.2f\n", ex, oc, other, ex ? confEx / ex : 0.0, oc ? confOc / oc : 0.0);

    std::printf ("stress: classes, 24 seeds each, random conditions\n");
    int conf[Analyzer::kNumClasses][Analyzer::kNumClasses] = {};
    for (int cls = 0; cls < Analyzer::kNumClasses; ++cls)
        for (int k = 0; k < 24; ++k)
        {
            const unsigned seed = 70000u + (unsigned) (cls * 1009 + k * 13);
            synth::Rand rr (seed);
            const int cnd = rr.pick (7);
            const double sr = cnd == 5 ? 44100.0 : cnd == 6 ? 96000.0 : 48000.0;
            Vec x = synth::make (cls, sr, 9.0, seed);
            if (cnd == 1) synth::addNoise (x, -30.0f, seed);
            if (cnd == 2) synth::addNoise (x, -20.0f, seed);
            if (cnd == 3) synth::addRoom (x, sr, rr.uni (0.5f, 1.8f), rr.uni (-12.0f, -4.0f));
            if (cnd == 4) synth::scale (x, rr.uni (0.1f, 3.0f));
            const auto r = analyseSignal (x, sr);
            conf[cls][r.sourceClass]++;
            if (r.sourceClass != cls) std::printf ("    miss %s (cond %d, seed %u) -> %s %.2f\n", Analyzer::className (cls), cnd, seed, Analyzer::className (r.sourceClass), r.classConfidence);
        }
    int ok = 0;
    for (int t = 0; t < Analyzer::kNumClasses; ++t)
    {
        std::printf ("    %-12.12s", Analyzer::className (t));
        for (int c = 0; c < Analyzer::kNumClasses; ++c) std::printf (" %4d", conf[t][c]);
        std::printf ("\n");
        ok += conf[t][t];
    }
    std::printf ("  accuracy %d / %d\n", ok, 24 * Analyzer::kNumClasses);
    return 0;
}

int main (int argc, char** argv)
{
    for (int i = 1; i < argc; ++i)
    {
        if (std::strcmp (argv[i], "--dump") == 0) gDump = true;
        if (std::strcmp (argv[i], "--stress") == 0) return stress();
    }
    std::printf ("Analyzer (Listen assistant)\n");

    // -------------------------------------------------------------- decimator / basic measurements
    {
        Analyzer a;
        a.prepare (48000.0, 512);
        testkit::check (std::abs (a.analysisRate() - 12000.0) < 1e-9 && a.decimationFactor() == 4, "48 kHz decimates by 4 to 12 kHz",
                        "fa %.1f Hz, D %d, %d taps", a.analysisRate(), a.decimationFactor(), a.firLength());
        Analyzer b;
        b.prepare (44100.0);
        Analyzer c;
        c.prepare (96000.0);
        testkit::check (b.decimationFactor() == 4 && c.decimationFactor() == 8, "44.1 / 96 kHz decimation", "%.0f Hz, %.0f Hz",
                        b.analysisRate(), c.analysisRate());

        const Vec s1k = testkit::sine (48000.0, 1000.0, 4.0, 0.5f);
        const auto r = analyseSignal (s1k, 48000.0);
        testkit::check (std::abs (r.levelDb - (float) testkit::db (0.5 / std::sqrt (2.0))) < 0.2f, "level of a 1 kHz sine", "%.2f dBFS", r.levelDb);
        testkit::check (std::abs (r.brightness - 1000.0f) < 30.0f, "centroid of a 1 kHz sine", "%.1f Hz", r.brightness);
        testkit::check (r.features.pitchSalience > 0.95f && r.features.flatness < 0.01f, "sine: salient pitch, not flat", "salience %.3f, flatness %.4f",
                        r.features.pitchSalience, r.features.flatness);
        Vec s8k = testkit::sine (48000.0, 8000.0, 4.0, 1.0f);
        for (int i = 0; i < 480; ++i) s8k[(size_t) i] *= (float) i / 480.0f;   // 10 ms fade-in (no switch-on click)
        const auto r8 = analyseSignal (s8k, 48000.0);
        testkit::check (r8.levelDb < -60.0f, "8 kHz tone rejected by the decimation filter", "%.1f dBFS after decimation", r8.levelDb);

        const auto rs = analyseSignal (Vec ((size_t) (48000 * 4), 0.0f), 48000.0);
        testkit::check (rs.silent && rs.levelDb <= -60.0f, "digital silence -> silent", "level %.1f dBFS", rs.levelDb);
        const auto rq = analyseSignal (testkit::noise (48000.0, 4.0, 0.0005f, 3), 48000.0);
        testkit::check (rq.silent, "-66 dBFS noise -> silent", "level %.1f dBFS", rq.levelDb);
        Analyzer shortA;
        shortA.prepare (48000.0);
        shortA.push (s1k.data(), 48000);
        Analyzer::Report rr;
        testkit::check (! shortA.analyse (rr), "analyse() needs >= 1.5 s of audio", "buffered %.2f s", shortA.secondsBuffered());
    }

    // -------------------------------------------------------------- onset detector, level independence, listen restart
    {
        // 5 short noise bursts per second
        const double sr = 48000.0;
        Vec clicks ((size_t) (sr * 8.0), 0.0f);
        std::mt19937 g (9);
        testkit::Normal<float> nd (0.0f, 1.0f);
        for (int k = 0; k < 40; ++k)
            for (int i = 0; i < 960; ++i) clicks[(size_t) (k * 9600 + i)] = 0.3f * nd (g) * std::exp (-(float) i / 150.0f);
        const auto rc = analyseSignal (clicks, sr);
        testkit::check (std::abs (rc.onsetsPerSecond - 5.0f) < 0.35f, "onset rate of a 5 Hz click train", "%.2f onsets/s", rc.onsetsPerSecond);
        bool sub = false;   // an isochronous 300 BPM pulse: any grouping 300 / k inside 60..190 is a valid answer
        for (int k = 2; k <= 5; ++k) sub = sub || std::abs (rc.bpm - 300.0f / (float) k) < 1.0f;
        testkit::check (sub, "click train tempo (300 BPM grouped into range)", "%.2f BPM", rc.bpm);

        // the same loop from -50 dBFS to +6 dBFS RMS: identical answers
        const Vec loop = synth::drums (sr, 104.0, 10.0, 55u, 0);
        bool same = true;
        float lo = 1e9f, hi = -1e9f;
        for (float lvl : { -50.0f, -30.0f, -10.0f, 6.0f })
        {
            Vec x = loop;
            synth::normalise (x, lvl);
            const auto r = analyseSignal (x, sr);
            same = same && ! r.silent && r.sourceClass == Analyzer::kDrums && std::abs (r.bpm - 104.0f) <= 1.0f;
            lo = std::min (lo, r.bpm); hi = std::max (hi, r.bpm);
        }
        testkit::check (same, "level independence -50 .. +6 dBFS", "bpm %.2f .. %.2f, class drums", lo, hi);

        // requestReset() from another thread starts a fresh window at the next push
        Analyzer a;
        a.prepare (sr, 512);
        for (size_t off = 0; off + 512 <= loop.size(); off += 512) a.push (loop.data() + off, 512);
        const double before = a.secondsBuffered();
        a.requestReset();
        const double pending = a.secondsBuffered();
        a.push (loop.data(), 512);
        testkit::check (before > 9.0 && pending > 9.0 && a.secondsBuffered() < 0.05, "requestReset() restarts listening at the next push",
                        "%.2f s -> %.2f s -> %.3f s", before, pending, a.secondsBuffered());
    }

    // -------------------------------------------------------------- tempo
    std::printf ("  tempo:\n");
    {
        struct T { double bpm; int style; };
        const T loops[] = { { 80, 1 }, { 95, 0 }, { 120, 2 }, { 140, 3 } };
        int exact = 0, total = 0;
        for (const auto& L : loops)
            for (int variant = 0; variant < 4; ++variant)
            {
                const double sr = variant == 2 ? 44100.0 : 48000.0;
                Vec x = synth::drums (sr, L.bpm, 10.0, 7 + (unsigned) variant * 31, variant == 3 ? (L.style + 1) % 4 : L.style);
                if (variant == 1) synth::addNoise (x, -30.0f, 77);
                if (variant == 3) synth::scale (x, 2.0f);
                const auto r = analyseSignal (x, sr);
                const bool ok = std::abs (r.bpm - L.bpm) <= 1.0;
                const bool octave = std::abs (r.bpm - 2 * L.bpm) <= 2.0 || std::abs (r.bpm - 0.5 * L.bpm) <= 1.0;
                exact += ok; ++total;
                const char* vn[] = { "clean", "noise -30 dB", "44.1 kHz seed2", "2x level, other pattern" };
                char what[128];
                std::snprintf (what, sizeof (what), "%3.0f BPM loop (%s)", L.bpm, vn[variant]);
                char alt[32] = "";
                if (r.bpmAlternative > 0) std::snprintf (alt, sizeof (alt), ", alt %.1f", r.bpmAlternative);
                testkit::check (ok || (octave && r.bpmConfidence < 0.5f), what, "%.2f BPM, confidence %.2f%s", r.bpm, r.bpmConfidence, alt);
            }
        std::printf ("    tempo exact (+-1 BPM): %d / %d\n", exact, total);
    }

    // -------------------------------------------------------------- source classes
    std::printf ("  classes:\n");
    {
        int confusion[Analyzer::kNumClasses][Analyzer::kNumClasses] = {};
        const char* variants[] = { "base", "noise-30", "0.5x", "2x", "seed2@44k1", "seed3@96k", "seed4+noise", "seed5", "seed6+room", "seed7+room+n" };
        const int numVariants = 10;
        if (gDump) dumpHeader();
        int correct = 0, total = 0;
        for (int cls = 0; cls < Analyzer::kNumClasses; ++cls)
        {
            for (int v = 0; v < numVariants; ++v)
            {
                const unsigned seed = v < 4 ? 1u : (unsigned) v * 17u + 3u;
                const double sr = v == 4 ? 44100.0 : v == 5 ? 96000.0 : 48000.0;
                Vec x = synth::make (cls, sr, 10.0, seed + (unsigned) cls * 1000u);
                if (v >= 8) synth::addRoom (x, sr, 0.9f, -9.0f);
                if (v == 1 || v == 6 || v == 9) synth::addNoise (x, -30.0f, 1234u + (unsigned) v);
                if (v == 2) synth::scale (x, 0.5f);
                if (v == 3) synth::scale (x, 2.0f);
                const auto r = analyseSignal (x, sr);
                confusion[cls][r.sourceClass]++;
                const bool ok = r.sourceClass == cls;
                correct += ok; ++total;
                char name[64];
                std::snprintf (name, sizeof (name), "%s/%s", Analyzer::className (cls), variants[v]);
                if (gDump) dumpRow (name, r);
                else if (! ok) std::printf ("    miss: %-24s -> %s (%.2f)\n", name, Analyzer::className (r.sourceClass), r.classConfidence);
            }
        }
        std::printf ("    confusion (rows = truth, cols = detected):\n    %-12s", "");
        for (int c = 0; c < Analyzer::kNumClasses; ++c) std::printf (" %9.9s", Analyzer::className (c));
        std::printf ("\n");
        for (int t = 0; t < Analyzer::kNumClasses; ++t)
        {
            std::printf ("    %-12.12s", Analyzer::className (t));
            for (int c = 0; c < Analyzer::kNumClasses; ++c) std::printf (" %9d", confusion[t][c]);
            std::printf ("\n");
        }
        testkit::check (correct == total, "every synthetic item classified correctly", "%d / %d (%.1f %%)", correct, total, 100.0 * correct / total);
    }

    // -------------------------------------------------------------- held-out material (seeds/conditions not used in design)
    std::printf ("  held-out set (new seeds, harsher conditions):\n");
    {
        const char* cond[] = { "noise-24", "big room", "0.25x@44k1", "4x@96k", "room+noise-24@44k1" };
        int correct = 0, total = 0;
        int confusion[Analyzer::kNumClasses][Analyzer::kNumClasses] = {};
        for (int cls = 0; cls < Analyzer::kNumClasses; ++cls)
            for (int v = 0; v < 5; ++v)
            {
                const unsigned seed = 5000u + (unsigned) (cls * 37 + v * 101);
                const double sr = (v == 2 || v == 4) ? 44100.0 : v == 3 ? 96000.0 : 48000.0;
                Vec x = synth::make (cls, sr, 9.0, seed);
                if (v == 1) synth::addRoom (x, sr, 1.6f, -5.0f);
                if (v == 4) synth::addRoom (x, sr, 1.0f, -8.0f);
                if (v == 0 || v == 4) synth::addNoise (x, -24.0f, seed + 1);
                if (v == 2) synth::scale (x, 0.25f);
                if (v == 3) synth::scale (x, 4.0f);
                const auto r = analyseSignal (x, sr);
                confusion[cls][r.sourceClass]++;
                correct += r.sourceClass == cls; ++total;
                char name[64];
                std::snprintf (name, sizeof (name), "%s/%s", Analyzer::className (cls), cond[v]);
                if (gDump) dumpRow (name, r);
                else if (r.sourceClass != cls) std::printf ("    miss: %-24s -> %s (%.2f)\n", name, Analyzer::className (r.sourceClass), r.classConfidence);
            }
        // voices the prototypes were not drawn from: a pitch-corrected (flat, no vibrato) take and a high voice
        for (int k = 0; k < 2; ++k)
        {
            const Vec x = k == 0 ? synth::vocal (48000.0, 9.0, 8080u, 130.0, 0.0) : synth::vocal (44100.0, 9.0, 8081u, 260.0, 1.0);
            const auto r = analyseSignal (x, k == 0 ? 48000.0 : 44100.0);
            confusion[Analyzer::kVocal][r.sourceClass]++;
            correct += r.sourceClass == Analyzer::kVocal; ++total;
            if (gDump) dumpRow (k == 0 ? "Vocal/flat (tuned) take" : "Vocal/high voice 260 Hz", r);
            else if (r.sourceClass != Analyzer::kVocal) std::printf ("    miss: %s -> %s (%.2f)\n", k == 0 ? "flat vocal" : "high vocal", Analyzer::className (r.sourceClass), r.classConfidence);
        }
        std::printf ("    held-out confusion:\n");
        for (int t = 0; t < Analyzer::kNumClasses; ++t)
        {
            std::printf ("    %-12.12s", Analyzer::className (t));
            for (int c = 0; c < Analyzer::kNumClasses; ++c) std::printf (" %9d", confusion[t][c]);
            std::printf ("\n");
        }
        testkit::check (correct >= total - 1, "held-out accuracy (at most one miss)", "%d / %d (%.1f %%)", correct, total, 100.0 * correct / total);
    }

    // -------------------------------------------------------------- processor-test material (Tests/CharmSignals.h)
    // Regression for the processor suite: the old classifier called this kick-heavy drum loop and these
    // bass-heavy full mixes "bass" (-> Grit at low MAGIC). Dense broadband material must never be bass / vocal.
    std::printf ("  processor-test material (CharmSignals.h):\n");
    {
        const double sr = 48000.0;
        const auto rd = analyseSignal (sig::drums (sr, 9.0, 120.0, 4), sr);
        if (gDump) dumpRow ("sig drums 120 seed 4", rd);
        testkit::check (rd.sourceClass == Analyzer::kDrums, "sig::drums (120 BPM, seed 4) -> drums", "%s %.2f", Analyzer::className (rd.sourceClass),
                        rd.classConfidence);
        int mixOk = 0;
        float lo = 1.0f, hi = 0.0f;
        for (double secs : { 4.0, 5.0, 6.0, 7.0, 8.0 })
        {
            const auto rm = analyseSignal (sig::fullMix (sr, secs), sr);
            if (gDump) { char nm[32]; std::snprintf (nm, sizeof (nm), "sig fullMix %.0f s", secs); dumpRow (nm, rm); }
            mixOk += rm.sourceClass == Analyzer::kFullMix;
            lo = std::min (lo, rm.classConfidence); hi = std::max (hi, rm.classConfidence);
        }
        testkit::check (mixOk == 5, "sig::fullMix (4..8 s) -> full mix", "%d / 5, confidence %.2f .. %.2f", mixOk, lo, hi);
        const auto rv = analyseSignal (sig::vocal (sr, 9.0, 11), sr), rp = analyseSignal (sig::pad (sr, 9.0), sr);
        testkit::check (rv.sourceClass == Analyzer::kVocal && rp.sourceClass == Analyzer::kKeysPad, "sig::vocal -> vocal, sig::pad -> keys / pad", "%s %.2f, %s %.2f",
                        Analyzer::className (rv.sourceClass), rv.classConfidence, Analyzer::className (rp.sourceClass), rp.classConfidence);
        const auto rdb = analyseSignal (sig::add (sig::drums (sr, 9.0, 120.0, 2), sig::bass (sr, 9.0, 120.0)), sr);
        testkit::check (rdb.sourceClass == Analyzer::kDrums || rdb.sourceClass == Analyzer::kFullMix, "drums + bass loop -> drums or full mix, never bass",
                        "%s %.2f", Analyzer::className (rdb.sourceClass), rdb.classConfidence);
    }

    // -------------------------------------------------------------- layering: a dominant source over (or under) a second one
    // A voice 6..12 dB above a bass line or a drum loop is a mix, not a vocal; a bass 6..12 dB above a drum loop is
    // not a bass; a voice with plosive pops (transient sub-bass) is still a voice. The bass lines differ on purpose:
    // sig::bass reaches 30..60 Hz (sub-bass evidence), synth::bass plays in the voice's own register (only the
    // low band's own pitch gives it away). Regression checks for the round-2 layering rules, written with them
    // (not held out: the held-out arrangements and risk cases are in analyzer_heldout_test.cpp).
    std::printf ("  layering (stem-forward material):\n");
    {
        const double sr = 48000.0;
        int notVocal = 0, nV = 0, notBass = 0, nB = 0;
        float maxVocalScore = 0, maxBassScore = 0;
        for (float rel : { -12.0f, -6.0f })
        {
            const Analyzer::Report rs[3] = { analyseSignal (synth::layer (sig::vocal (sr, 9.0, 11), sig::bass (sr, 9.0, 100.0), rel), sr),
                                             analyseSignal (synth::layer (synth::vocal (sr, 9.0, 21u, 180.0), synth::bass (sr, 9.0, 22u, 100.0), rel), sr),
                                             analyseSignal (synth::layer (synth::vocal (sr, 9.0, 29u, 150.0), synth::drums (sr, 100.0, 9.0, 30u, 1), rel), sr) };
            for (const auto& r : rs)
            {
                notVocal += r.sourceClass != Analyzer::kVocal; ++nV;
                maxVocalScore = std::max (maxVocalScore, r.classScores[Analyzer::kVocal]);
                if (gDump) dumpRow ("voice over bass / drums", r);
            }
            const auto rb = analyseSignal (synth::layer (synth::bass (sr, 9.0, 27u, 100.0), synth::drums (sr, 100.0, 9.0, 28u, 0), rel), sr);
            if (gDump) dumpRow ("bass over drums", rb);
            notBass += rb.sourceClass != Analyzer::kBass; ++nB;
            maxBassScore = std::max (maxBassScore, rb.classScores[Analyzer::kBass]);
        }
        testkit::check (notVocal == nV, "voice 6..12 dB over a bass line or drums -> not vocal", "%d / %d, max p(vocal) %.2f", notVocal, nV, maxVocalScore);
        testkit::check (notBass == nB, "bass 6..12 dB over drums -> not bass", "%d / %d, max p(bass) %.2f", notBass, nB, maxBassScore);
        Vec pops = synth::vocal (sr, 9.0, 31u, 140.0);
        synth::addPlosives (pops, sr);
        const auto rp = analyseSignal (pops, sr);
        if (gDump) dumpRow ("voice + plosive pops", rp);
        testkit::check (rp.sourceClass == Analyzer::kVocal && rp.layering < 0.25f, "voice with plosive pops is still a voice (pops are not a bass line)",
                        "%s %.2f, layering %.2f, sub-bass %.1f dB", Analyzer::className (rp.sourceClass), rp.classConfidence, rp.layering, rp.features.subBassDb);
        // the report stays a probability: moved shares are conserved, ruled-out shares removed
        float sum = 0;
        for (float p : rp.classScores) sum += p;
        testkit::check (sum <= 1.0001f && rp.layering >= 0.0f && rp.layering <= 1.0f, "class scores sum to <= 1, layering in 0..1", "sum %.3f", sum);
    }

    // -------------------------------------------------------------- round 4: the register above the bass
    // Regression checks for the round-4 rules, written with them (the held-out version is the r4:: family of
    // analyzer_heldout_test.cpp): the register descriptors separate struck percussion from sustained notes; a kick + hats
    // loop without snare or clap (noise or tonal hats, a short kick or a long 808) is drums, not a full mix; a kick alone
    // and a sub-bass glide have no register above the bass, so they are never a confident full mix (nor the kick a bass).
    std::printf ("  round 4 (register above the bass):\n");
    {
        float drumsMax = 0.0f, sustainedMin = 1.0f;
        for (unsigned s = 0; s < 4; ++s)
        {
            const auto rd = analyseSignal (synth::drums (48000.0, 96.0 + 12.0 * s, 9.0, 400u + s, (int) s), 48000.0);
            drumsMax = std::max (drumsMax, rd.features.midSustain);
            for (int cls : { Analyzer::kKeysPad, Analyzer::kGuitar, Analyzer::kFullMix })
                sustainedMin = std::min (sustainedMin, analyseSignal (synth::make (cls, 48000.0, 9.0, 410u + s * 7u + (unsigned) cls), 48000.0).features.midSustain);
        }
        testkit::check (drumsMax < 0.5f && sustainedMin > 0.85f, "mid sustain: drum loops struck, pads / guitars / mixes sustained", "drums <= %.2f, others >= %.2f",
                        drumsMax, sustainedMin);

        int kh = 0, khDrums = 0, khConfOther = 0;
        float lo = 1.0f, hi = 0.0f;
        for (int v = 0; v < 6; ++v)
        {
            const double sr = v % 3 == 0 ? 48000.0 : v % 3 == 1 ? 44100.0 : 96000.0;
            const Analyzer::Report r = analyseSignal (synth::kickHats (sr, 122.0 + 6.0 * v, 9.0, 420u + (unsigned) v, true, v % 2 == 1, v >= 4 ? 0.8f : 0.0f), sr);
            if (gDump) dumpRow ("kick + hats (no snare)", r);
            ++kh; khDrums += r.sourceClass == Analyzer::kDrums;
            khConfOther += r.sourceClass != Analyzer::kDrums && r.classConfidence >= Analyzer::kSureEnough;
            lo = std::min (lo, r.classConfidence); hi = std::max (hi, r.classConfidence);
        }
        // (one tonal-hat loop stays unsure: it shows mid-only onsets, 0.6 /s, so nothing rules out notes above the bass)
        testkit::check (khDrums >= kh - 1 && khConfOther == 0, "kick + hats loops without snare (noise / tonal hats, 808) -> drums, never a confident other class",
                        "%d / %d drums, confidence %.2f .. %.2f (%d confident other)", khDrums, kh, lo, hi, khConfOther);

        bool lowOk = true;
        for (int v = 0; v < 4; ++v)
        {
            const double sr = v % 2 ? 44100.0 : 48000.0;
            const Analyzer::Report r = v < 2 ? analyseSignal (synth::kickHats (sr, 124.0, 9.0, 430u + (unsigned) v, false, false, v ? 0.7f : 0.0f), sr)
                                             : analyseSignal (synth::subGlide (sr, 130.0, 9.0, 440u + (unsigned) v, v == 3), sr);
            if (gDump) dumpRow (v < 2 ? "kick alone" : "sub-bass glide", r);
            const bool sure = r.classConfidence >= Analyzer::kSureEnough;
            lowOk = lowOk && (v < 2 ? ! (sure && r.sourceClass != Analyzer::kDrums) : ! (sure && r.sourceClass != Analyzer::kBass));
            std::printf ("    %-16s -> %s %.2f\n", v < 2 ? (v ? "808 alone" : "kick alone") : (v == 3 ? "driven sub glide" : "sine sub glide"),
                         Analyzer::className (r.sourceClass), r.classConfidence);
        }
        testkit::check (lowOk, "kick alone: drums or unsure; sub-bass glide: bass or unsure (never a confident full mix)", "");
    }

    // -------------------------------------------------------------- round 5 / 6: what a plucked string does that a keyboard does not
    // Regression checks for the round-5 rules (the held-out version is the r5:: family of analyzer_heldout_test.cpp), multi-seed
    // since round 6: each generator family runs over kSeeds seeds (rates cycling 48 / 44.1 / 96 kHz, tempi moving with the seed) and
    // the checks hold per family, with margin, instead of on one lucky draw. Round 6 history: with portable random distributions a
    // different noise realisation of these organ chords measured a brightness decay of -4.4 dB/s and was called guitar - the round-5
    // brightness decay (anchored at one peak frame) has no margin on held notes (-4.1 .. +2.8 dB/s on these organ chords over 12
    // seeds, -1.7 on a 96 kHz Karplus-Strong strum), so held notes are now judged by the within-note level / tone decay (12 seeds:
    // organ chords level -0.03 .. +0.37, tone >= -1.04 dB/s; strums level <= -4.98), the anchored brightness decay only judges gated
    // chops (organ chops >= -0.35 over 12 seeds). Pass rates over 12 seeds before / after round 6: organ chords and chops 24 / 24
    // unsure both (the test seeds: 1 guitar before), strums 12 / 12 guitar both, picked basses 21 / 24 bass with 2 keys before,
    // 21 / 24 bass with 0 keys after (the rest unsure), tom / rim grooves 12 / 12 drums both.
    {
        constexpr int kSeeds = 6;
        std::printf ("  round 5 / 6 (plucked or not, one string in the bass register, struck-only grooves; %d seeds per family):\n", kSeeds);
        const double rates[3] = { 48000.0, 44100.0, 96000.0 };
        float gtrLevelMax = -1e9f, orgLevelMin = 1e9f, orgToneMin = 1e9f, chopBrightMin = 1e9f;
        int organs = 0, organGuitar = 0, organKeys = 0, organConfOther = 0, strums = 0, strumGuitar = 0, strumKeys = 0;
        for (unsigned s = 0; s < (unsigned) kSeeds; ++s)
        {
            const double sr = rates[s % 3];
            const Analyzer::Report g = analyseSignal (synth::guitar (sr, 9.0, 500u + s), sr);
            if (gDump) dumpRow ("guitar strums", g);
            gtrLevelMax = std::max (gtrLevelMax, g.features.levelDecay);
            ++strums; strumGuitar += g.sourceClass == Analyzer::kGuitar; strumKeys += g.sourceClass == Analyzer::kKeysPad;
            for (bool chops : { false, true })
            {
                const Analyzer::Report r = analyseSignal (synth::organChords (sr, 90.0 + 8.0 * s, 9.0, 510u + s, chops), sr);
                if (gDump) dumpRow (chops ? "organ chops" : "organ chords", r);
                if (chops) chopBrightMin = std::min (chopBrightMin, r.features.brightnessDecay);
                else { orgLevelMin = std::min (orgLevelMin, r.features.levelDecay); orgToneMin = std::min (orgToneMin, r.features.toneDecay); }
                ++organs;
                organGuitar += r.sourceClass == Analyzer::kGuitar;
                organKeys += r.sourceClass == Analyzer::kKeysPad;
                organConfOther += r.sourceClass != Analyzer::kKeysPad && r.classConfidence >= Analyzer::kSureEnough;
            }
        }
        // the rules' full-evidence points: held notes hold above -1.5 dB/s (level and tone), a string decays below -2.5 (level); a
        // chop's doubt is complete above -6 dB/s (brightness)
        testkit::check (gtrLevelMax < -3.0f && orgLevelMin > -1.5f && orgToneMin > -1.5f,
                        "level / tone decay: strums decay (level < -3 dB/s), held organ chords hold (level and tone > -1.5)",
                        "strums level <= %.1f dB/s; organ chords level >= %.2f, tone >= %.2f dB/s", gtrLevelMax, orgLevelMin, orgToneMin);
        testkit::check (chopBrightMin > -6.0f, "brightness decay: organ chops never clearly darken (> -6 dB/s)", "organ chops >= %.1f dB/s", chopBrightMin);
        testkit::check (organGuitar == 0 && organConfOther == 0, "organ chords / chops -> keys or unsure, never guitar", "%d / %d keys, %d guitar",
                        organKeys, organs, organGuitar);
        testkit::check (strumGuitar == strums && strumKeys == 0, "Karplus-Strong strums (96 kHz ones too) -> guitar, never keys", "%d / %d guitar",
                        strumGuitar, strums);

        int pb = 0, pbBass = 0, pbKeys = 0, tg = 0, tgDrums = 0, tgConfOther = 0;
        for (unsigned s = 0; s < (unsigned) kSeeds; ++s)
        {
            const double sr = rates[(s + 2) % 3];
            for (bool xb : { false, true })
            {
                const Analyzer::Report rb = analyseSignal (synth::pickedBass (sr, 100.0 + 4.0 * s, 9.0, 520u + s, xb), sr);
                if (gDump) dumpRow (xb ? "picked bass, extra bright" : "picked bass", rb);
                ++pb; pbBass += rb.sourceClass == Analyzer::kBass; pbKeys += rb.sourceClass == Analyzer::kKeysPad;
            }
            const Analyzer::Report rt = analyseSignal (synth::tomGroove (sr, 96.0 + 4.0 * s, 9.0, 530u + s), sr);
            if (gDump) dumpRow ("tom / rim groove", rt);
            ++tg; tgDrums += rt.sourceClass == Analyzer::kDrums;
            tgConfOther += rt.sourceClass != Analyzer::kDrums && rt.classConfidence >= Analyzer::kSureEnough;
        }
        testkit::check (pbKeys == 0 && 3 * pbBass >= 2 * pb, "bright picked bass lines -> bass (>= 2 / 3; else unsure), never keys", "%d / %d bass, %d keys",
                        pbBass, pb, pbKeys);
        testkit::check (tgConfOther == 0 && tgDrums >= tg - 1, "tom / rim grooves (no hats, no snare) -> drums (all but one) or unsure, never a confident other class",
                        "%d / %d drums", tgDrums, tg);
    }

    // -------------------------------------------------------------- tempo beyond the four reference loops (informational + octave rule)
    std::printf ("  tempo, other material:\n");
    {
        int exact = 0, octaveLowConf = 0, total = 0, bad = 0;
        const double extra[] = { 72, 87, 100, 110, 128, 150, 165 };
        for (int i = 0; i < 7; ++i)
        {
            const Vec x = synth::drums (48000.0, extra[i], 10.0, 900u + (unsigned) i, i % 4);
            const auto r = analyseSignal (x, 48000.0);
            const bool ok = std::abs (r.bpm - extra[i]) <= 1.0;
            const bool oct = std::abs (r.bpm - 2 * extra[i]) <= 2.0 || std::abs (r.bpm - 0.5 * extra[i]) <= 1.0;
            exact += ok; octaveLowConf += (! ok && oct && r.bpmConfidence < 0.5f); bad += ! ok && ! (oct && r.bpmConfidence < 0.5f); ++total;
            std::printf ("    drums %5.1f BPM (style %d) -> %6.2f  conf %.2f  alt %.1f\n", extra[i], i % 4, r.bpm, r.bpmConfidence, r.bpmAlternative);
        }
        for (unsigned seed : { 11u, 12u, 13u, 14u })
        {
            synth::Rand rr (seed);
            const double bpm = rr.uni (86.0f, 128.0f);   // same draw as synth::fullMix
            const auto r = analyseSignal (synth::fullMix (48000.0, 10.0, seed), 48000.0);
            const bool ok = std::abs (r.bpm - bpm) <= 1.0;
            const bool oct = std::abs (r.bpm - 2 * bpm) <= 2.0 || std::abs (r.bpm - 0.5 * bpm) <= 1.0;
            exact += ok; octaveLowConf += (! ok && oct && r.bpmConfidence < 0.5f); bad += ! ok && ! (oct && r.bpmConfidence < 0.5f); ++total;
            std::printf ("    full mix %5.1f BPM -> %6.2f  conf %.2f  alt %.1f\n", bpm, r.bpm, r.bpmConfidence, r.bpmAlternative);
        }
        testkit::check (bad == 0, "other tempi: exact, or octave flagged by low confidence", "%d exact, %d octave (low conf), %d wrong of %d", exact,
                        octaveLowConf, bad, total);
    }

    // -------------------------------------------------------------- suggestions
    std::printf ("  suggestions:\n");
    {
        Analyzer::Suggestion sug[Analyzer::kNumClasses];
        Analyzer::Report rep[Analyzer::kNumClasses];
        for (int cls = 0; cls < Analyzer::kNumClasses; ++cls)
        {
            rep[cls] = analyseSignal (synth::make (cls, 48000.0, 10.0, 1u + (unsigned) cls * 1000u), 48000.0);
            sug[cls] = charm::suggest (rep[cls]);
            std::printf ("    %-10s -> %-9s magic %.2f tone %+.2f duck %.2f  \"%s\"\n", Analyzer::className (cls),
                         Analyzer::flavourName (sug[cls].flavour), sug[cls].magic, sug[cls].tone, sug[cls].duck, sug[cls].reason);
        }
        using A = Analyzer;
        auto is = [&] (int cls, int f1, int f2) { return sug[cls].flavour == f1 || sug[cls].flavour == f2; };
        testkit::check (is (A::kVocal, A::kDream, A::kTapeEcho) && sug[A::kVocal].magic > 0.3f && sug[A::kVocal].magic < 0.55f,
                        "vocal -> Dream (~0.45) or Tape Echo", "%s %.2f", A::flavourName (sug[A::kVocal].flavour), sug[A::kVocal].magic);
        testkit::check (is (A::kDrums, A::kGrit, A::kDub), "drums -> Grit or Dub", "%s", A::flavourName (sug[A::kDrums].flavour));
        testkit::check (is (A::kKeysPad, A::kCrystal, A::kWide), "pad -> Crystal or Wide", "%s", A::flavourName (sug[A::kKeysPad].flavour));
        testkit::check (is (A::kGuitar, A::kTapeEcho, A::kTapeEcho), "guitar -> Tape Echo", "%s", A::flavourName (sug[A::kGuitar].flavour));
        testkit::check (is (A::kBass, A::kGrit, A::kGrit) && sug[A::kBass].magic <= 0.3f, "bass -> Grit, low MAGIC", "%s %.2f",
                        A::flavourName (sug[A::kBass].flavour), sug[A::kBass].magic);
        testkit::check (is (A::kFullMix, A::kWide, A::kWide) && sug[A::kFullMix].magic <= 0.3f, "full mix -> Wide, low MAGIC", "%s %.2f",
                        A::flavourName (sug[A::kFullMix].flavour), sug[A::kFullMix].magic);
        testkit::check (sug[A::kDrums].duck > sug[A::kKeysPad].duck + 0.15f && sug[A::kFullMix].duck > sug[A::kKeysPad].duck + 0.15f,
                        "duck higher for onset-rich material", "drums %.2f mix %.2f vs pad %.2f", sug[A::kDrums].duck, sug[A::kFullMix].duck,
                        sug[A::kKeysPad].duck);
        bool reasons = true;
        for (const auto& sg : sug) reasons = reasons && sg.reason != nullptr && std::strlen (sg.reason) > 10;
        testkit::check (reasons, "every suggestion explains itself", "");

        // tone counteracts brightness: the same guitar, darkened and brightened
        Vec g = synth::make (A::kGuitar, 48000.0, 10.0, 77u);
        Vec dark = g, bright = g;
        charm::Biquad lp, hs;
        lp.set (charm::Biquad::Type::lowpass, 900.0f, 0.7f, 0.0f, 48000.0f);
        hs.set (charm::Biquad::Type::highShelf, 1500.0f, 0.7f, 9.0f, 48000.0f);
        for (auto& v : dark) v = lp.process (v);
        for (auto& v : bright) v = hs.process (v);
        const auto rd = analyseSignal (dark, 48000.0), rb = analyseSignal (bright, 48000.0);
        const auto sd = charm::suggest (rd), sb = charm::suggest (rb);
        testkit::check (sb.tone < 0.0f && sd.tone > 0.0f && sb.tone < sd.tone, "tone counteracts brightness", "bright (%.0f Hz) %+.2f, dark (%.0f Hz) %+.2f",
                        rb.brightness, sb.tone, rd.brightness, sd.tone);
        Analyzer::Report silentRep;
        const auto ss = charm::suggest (silentRep);
        testkit::check (charm::exactlyEqual (ss.magic, 0.0f), "silence -> no effect suggested", "\"%s\"", ss.reason);

        // unsure (classConfidence < kSureEnough): a gentle, safe starting point that says so
        Analyzer::Report unsure = rep[A::kDrums];
        unsure.sourceClass = A::kFullMix; unsure.bestGuess = A::kDrums; unsure.classConfidence = 0.4f;
        const auto su = charm::suggest (unsure);
        Analyzer::Report unsureMel = rep[A::kGuitar];
        unsureMel.sourceClass = A::kFullMix; unsureMel.bestGuess = A::kGuitar; unsureMel.classConfidence = 0.45f;
        unsureMel.bpm = 100.0f; unsureMel.bpmConfidence = 0.6f; unsureMel.features.regularity = 0.6f;
        const auto sm = charm::suggest (unsureMel);
        const bool safe = su.flavour == A::kWide && su.magic >= 0.25f && su.magic <= 0.3f && std::strstr (su.reason, "safe starting point") != nullptr;
        const bool safeMel = sm.flavour == A::kTapeEcho && sm.magic >= 0.25f && sm.magic <= 0.3f && std::strstr (sm.reason, "safe starting point") != nullptr;
        testkit::check (safe && safeMel, "unsure -> safe start (Wide, or Tape Echo for a melodic guess on a beat)", "%s %.2f, %s %.2f",
                        A::flavourName (su.flavour), su.magic, A::flavourName (sm.flavour), sm.magic);
        // round 3: the unsure reason names what it sounds most like (guitar / keys / drums), but never a bass or vocal
        // guess - the risky ones on dense material
        Analyzer::Report unsureBass = unsure;
        unsureBass.bestGuess = A::kBass;
        const auto sub = charm::suggest (unsureBass);
        testkit::check (std::strstr (su.reason, "drums") != nullptr && std::strstr (sm.reason, "guitar") != nullptr && std::strstr (sub.reason, "bass") == nullptr
                            && std::strstr (sub.reason, "safe starting point") != nullptr && sub.magic <= 0.3f,
                        "unsure reasons name the best guess, except a bass / vocal one", "\"%s\"", sm.reason);
        Analyzer::Report sure = rep[A::kDrums];
        sure.classConfidence = A::kSureEnough;
        testkit::check (charm::suggest (sure).flavour == sug[A::kDrums].flavour, "at kSureEnough the class suggestion applies", "%s",
                        A::flavourName (charm::suggest (sure).flavour));

        // probable (kSureEnough .. 0.85): the class flavour, MAGIC between the safe 0.28 and the class value, and
        // the reason says so; evidence of other instruments under the source (layering) makes it gentler still
        Analyzer::Report probable = rep[A::kVocal];
        probable.classConfidence = 0.6f; probable.layering = 0.0f;
        const auto sp = charm::suggest (probable);
        Analyzer::Report layered = probable;
        layered.layering = 1.0f;
        const auto sl = charm::suggest (layered);
        Analyzer::Report certain = probable;
        certain.classConfidence = 0.95f;
        const auto sc = charm::suggest (certain);
        testkit::check (sp.flavour == sc.flavour && sp.magic > 0.27f && sp.magic < sc.magic && sl.magic <= sp.magic && std::strstr (sp.reason, "Probably") != nullptr
                            && std::strstr (sc.reason, "Probably") == nullptr,
                        "probable answers start gentler and say so", "%s %.2f (layered %.2f) -> %.2f at 0.95: \"%s\"", A::flavourName (sp.flavour), sp.magic,
                        sl.magic, sc.magic, sp.reason);
        bool monotone = true;
        float prev = 0.0f;
        for (float cf = A::kSureEnough; cf <= 1.0f; cf += 0.05f)
        {
            Analyzer::Report q = rep[A::kGuitar];
            q.classConfidence = cf;
            const float m = charm::suggest (q).magic;
            monotone = monotone && m >= prev - 1e-6f;
            prev = m;
        }
        testkit::check (monotone, "MAGIC never decreases as the confidence grows", "guitar up to %.2f", prev);
    }

    // -------------------------------------------------------------- real-time safety and cost
    std::printf ("  real-time:\n");
    {
        const double sr = 48000.0;
        Analyzer a;
        a.prepare (sr, 256);
        const Vec x = synth::drums (sr, 120.0, 10.0, 3u, 2);
        Vec r (x.size());
        for (size_t i = 0; i < x.size(); ++i) r[i] = x[(i + 7) % x.size()];
        gAllocs = 0;
        gCountAllocs = true;
        const double t = testkit::timeIt ([&]
        {
            for (int rep = 0; rep < 3; ++rep)
                for (size_t off = 0; off + 256 <= x.size(); off += 256)
                {
                    a.push (x.data() + off, 256);
                    a.push (x.data() + off, r.data() + off, 256);   // stereo overload
                }
        });
        gCountAllocs = false;
        const long pushAllocs = gAllocs.load();
        testkit::check (pushAllocs == 0, "push() performs no allocation", "%ld allocations in %d calls", pushAllocs, (int) (6 * x.size() / 256));
        const double cpu = t / 60.0 * 100.0;   // 60 s of audio pushed
        testkit::check (cpu < 0.5, "push() cost at 48 kHz", "%.3f %% of one core", cpu);

        Analyzer::Report rep;
        gAllocs = 0;
        gCountAllocs = true;
        bool ok = false;
        const double ta = testkit::timeIt ([&] { ok = a.analyse (rep); });
        gCountAllocs = false;
        testkit::check (ok && gAllocs.load() == 0, "analyse() performs no allocation (workspace from prepare)", "%ld allocations, %.1f ms",
                        gAllocs.load(), ta * 1000.0);
        testkit::check (ta < 0.25, "analyse() of 8 s runs well under real time", "%.1f ms", ta * 1000.0);

        // NaN / inf input must not poison the analysis
        Vec bad = x;
        for (size_t i = 0; i < bad.size(); i += 997) bad[i] = (i % 2) ? std::numeric_limits<float>::infinity() : std::numeric_limits<float>::quiet_NaN();
        const auto rb = analyseSignal (bad, sr);
        testkit::check (std::isfinite (rb.bpm) && std::isfinite (rb.levelDb) && std::abs (rb.bpm - 120.0f) <= 1.0f, "NaN / inf samples are ignored",
                        "%.2f BPM, %.1f dBFS", rb.bpm, rb.levelDb);
    }

    // -------------------------------------------------------------- concurrent producer / consumer
    {
        const double sr = 48000.0;
        Analyzer a;
        a.prepare (sr, 512);
        const Vec loop = synth::drums (sr, 120.0, 10.0, 21u, 0);
        std::atomic<bool> stop { false };
        std::atomic<long> pushed { 0 };
        std::thread producer ([&]
        {
            size_t pos = 0;
            float blockBuf[512];
            while (! stop.load (std::memory_order_relaxed))
            {
                for (int i = 0; i < 512; ++i) { blockBuf[i] = loop[pos]; pos = (pos + 1) % loop.size(); }
                a.push (blockBuf, 512);
                pushed.fetch_add (512, std::memory_order_relaxed);
                if ((pushed.load (std::memory_order_relaxed) / 512) % 4 == 0) std::this_thread::sleep_for (std::chrono::microseconds (500));
            }
        });
        int analyses = 0, good = 0, valid = 0;
        const auto t0 = std::chrono::steady_clock::now();
        while (std::chrono::steady_clock::now() - t0 < std::chrono::milliseconds (1500)
               || (valid < 10 && std::chrono::steady_clock::now() - t0 < std::chrono::seconds (20)))   // slow (sanitizer) builds
        {
            Analyzer::Report rep;
            const bool okA = a.analyse (rep);
            ++analyses;
            if (okA && a.secondsBuffered() >= 8.5)
            {
                ++valid;
                good += std::abs (rep.bpm - 120.0f) <= 1.0f && rep.sourceClass == Analyzer::kDrums;
            }
        }
        stop = true;
        producer.join();
        testkit::check (valid >= 10 && good == valid, "concurrent push/analyse: consistent reports", "%d/%d good (%d analyses, %.1f s of audio pushed)",
                        good, valid, analyses, (double) pushed.load() / sr);
    }

    return testkit::summary();
}
