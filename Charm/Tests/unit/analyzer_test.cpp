// CHARM - Analyzer ("Listen" assistant) unit tests with deterministic synthetic material (pure C++17).
//   g++ -std=c++17 -O2 -Wall -Wextra -Wshadow -pthread -I Source/dsp -I Tests/unit Tests/unit/analyzer_test.cpp
//   run with --dump to print every feature of every item.

#include "Analyzer.h"
#include "TestKit.h"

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
    float uni (float a, float b) { return std::uniform_real_distribution<float> (a, b) (g); }
    float gauss() { return std::normal_distribution<float> (0.0f, 1.0f) (g); }
    int pick (int n) { return std::uniform_int_distribution<int> (0, n - 1) (g); }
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
inline Vec vocal (double sr, double seconds, unsigned seed, double lowHz = 110.0)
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
        midi += (vibAmt * std::sin (synth::kPi2 * vibPh)) / 100.0 + drift;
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
    std::normal_distribution<float> nd (0.0f, 1.0f);
    const float a = (float) (testkit::rms (v) * std::pow (10.0, relDb / 20.0));
    for (auto& s : v) s += a * nd (g);
}

inline void scale (Vec& v, float g) { for (auto& s : v) s *= g; }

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
    if (preparedRate != sr) { a.prepare (sr, block); preparedRate = sr; }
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
    std::printf ("      p:");
    for (int c = 0; c < Analyzer::kNumClasses; ++c) std::printf (" %s %.2f", Analyzer::className (c), r.classScores[c]);
    std::printf ("\n");
}
} // namespace

int main (int argc, char** argv)
{
    for (int i = 1; i < argc; ++i) if (std::strcmp (argv[i], "--dump") == 0) gDump = true;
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

    return testkit::summary();
}
