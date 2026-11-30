#pragma once

#include <juce_dsp/juce_dsp.h>
#include <cstdint>
#include <random>
#include <vector>

/** Deterministic synthetic material and acoustic paths for the GOBO test suite. */
namespace sig
{
using Vec = std::vector<float>;

/** Portable Gaussian noise. std::mt19937 is fully specified by the standard, but std::normal_distribution
    is implementation-defined: MSVC and libstdc++ turn the same seed into different noise, so Windows CI
    would check every threshold against audio nobody measured on Linux. Box-Muller on 53-bit uniforms
    (both outputs used) gives the same material everywhere. Same call syntax as the std distribution. */
struct Normal
{
    Normal (float m, float s) : mean (m), sd (s) {}

    template <typename G> float operator() (G& g)
    {
        if (haveSpare) { haveSpare = false; return mean + sd * spare; }
        double u1 = canonical53 (g);
        while (u1 <= 1.0e-300) u1 = canonical53 (g);
        const double u2 = canonical53 (g);
        const double r = std::sqrt (-2.0 * std::log (u1)), ang = 6.283185307179586 * u2;
        spare = (float) (r * std::sin (ang));
        haveSpare = true;
        return mean + sd * (float) (r * std::cos (ang));
    }

    template <typename G> static double canonical53 (G& g)   // [0, 1) from 53 random bits of two 32-bit draws
    {
        const uint64_t a = (uint64_t) (g() & 0xFFFFFFFFu) >> 5, b = (uint64_t) (g() & 0xFFFFFFFFu) >> 6;
        return (double) (a * 67108864ull + b) * (1.0 / 9007199254740992.0);
    }

private:
    float mean, sd, spare = 0.0f;
    bool haveSpare = false;
};

inline Vec pink (int n, unsigned seed, float level = 0.11f)
{
    std::mt19937 rng (seed);
    Normal nd (0.0f, 1.0f);
    float b0 = 0, b1 = 0, b2 = 0, b3 = 0, b4 = 0, b5 = 0, b6 = 0;
    Vec v ((size_t) n);
    for (auto& x : v)
    {
        const float w = nd (rng);
        b0 = 0.99886f * b0 + w * 0.0555179f; b1 = 0.99332f * b1 + w * 0.0750759f;
        b2 = 0.96900f * b2 + w * 0.1538520f; b3 = 0.86650f * b3 + w * 0.3104856f;
        b4 = 0.55000f * b4 + w * 0.5329522f; b5 = -0.7616f * b5 - w * 0.0168980f;
        x = (b0 + b1 + b2 + b3 + b4 + b5 + b6 + w * 0.5362f) * level;
        b6 = w * 0.115926f;
    }
    return v;
}

inline Vec white (int n, unsigned seed, float level = 0.3f)
{
    std::mt19937 rng (seed);
    Normal nd (0.0f, 1.0f);
    Vec v ((size_t) n);
    for (auto& x : v) x = nd (rng) * level;
    return v;
}

/** Glottal pulse train with vibrato through formant resonators, syllabic envelope. */
inline Vec voice (double sr, int n, unsigned seed, double f0Base = 140.0)
{
    using C = juce::dsp::IIR::Coefficients<float>;
    juce::dsp::IIR::Filter<float> f1 (C::makeBandPass (sr, 700, 4)), f2 (C::makeBandPass (sr, 1200, 6)),
                                  f3 (C::makeBandPass (sr, 2600, 8)), f4 (C::makeBandPass (sr, 3400, 9));
    std::mt19937 rng (seed);
    Normal nd (0.0f, 1.0f);
    Vec v ((size_t) n);
    double ph = 0.0;
    for (int i = 0; i < n; ++i)
    {
        const double t = i / sr;
        const double f0 = f0Base * (1.0 + 0.03 * std::sin (2.0 * juce::MathConstants<double>::pi * 5.5 * t)
                                        + 0.08 * std::sin (2.0 * juce::MathConstants<double>::pi * 0.37 * t));
        ph += f0 / sr;
        float pulse = 0.0f;
        if (ph >= 1.0) { ph -= 1.0; pulse = 1.0f; }
        const double syl = std::fmod (t + 0.05 * (seed % 7), 0.31);
        const double env = syl < 0.22 ? std::sin (juce::MathConstants<double>::pi * syl / 0.22) : 0.0;
        const float fric = (syl > 0.22 && syl < 0.27) ? 0.05f * nd (rng) : 0.0f;
        const float src = pulse + 0.02f * nd (rng);
        const float y = f1.processSample (src) + 0.7f * f2.processSample (src) + 0.4f * f3.processSample (src) + 0.25f * f4.processSample (src);
        v[(size_t) i] = (float) (y * env) + fric;
    }
    return v;
}

/** A procedural stereo beat: kick, snare, hats, bass, pad. */
inline std::pair<Vec, Vec> beat (double sr, int n, unsigned seed)
{
    std::mt19937 rng (seed);
    Normal nd (0.0f, 1.0f);
    Vec l ((size_t) n, 0.0f), r ((size_t) n, 0.0f);
    const double bpm = 92.0, beatSec = 60.0 / bpm;
    using C = juce::dsp::IIR::Coefficients<float>;
    juce::dsp::IIR::Filter<float> hatHp (C::makeHighPass (sr, 7000.0)), bassLp (C::makeLowPass (sr, 400.0)),
                                  padLpL (C::makeLowPass (sr, 2500.0)), padLpR (C::makeLowPass (sr, 2500.0));
    const double bassNotes[] = { 55.0, 55.0, 65.4, 49.0 };
    const double padChord[] = { 220.0, 261.6, 329.6 };
    double padPh[6] = {};
    double bassPh = 0.0;

    for (int i = 0; i < n; ++i)
    {
        const double t = i / sr;
        const double inBeat = std::fmod (t, beatSec);
        const int beatIdx = (int) (t / beatSec);
        float s = 0.0f, sl = 0.0f, sr_ = 0.0f;

        if (beatIdx % 2 == 0)   // kick on 1 and 3
        {
            const double f = 45.0 + 80.0 * std::exp (-inBeat * 30.0);
            s += 0.7f * (float) (std::sin (2.0 * juce::MathConstants<double>::pi * f * inBeat) * std::exp (-inBeat * 9.0));
        }
        else                    // snare on 2 and 4
        {
            s += (float) (std::exp (-inBeat * 18.0) * (0.25 * nd (rng) + 0.2 * std::sin (2.0 * juce::MathConstants<double>::pi * 185.0 * inBeat)));
        }

        const double inEighth = std::fmod (t, beatSec * 0.5);
        const float hat = hatHp.processSample ((float) (nd (rng) * std::exp (-inEighth * 60.0) * 0.25));

        const double bf = bassNotes[(beatIdx / 4) % 4];
        bassPh += bf / sr; if (bassPh >= 1.0) bassPh -= 1.0;
        const float bass = bassLp.processSample ((float) (0.35 * (2.0 * bassPh - 1.0)));

        for (int v = 0; v < 3; ++v)
        {
            padPh[v]     += padChord[v] * 1.003 / sr; if (padPh[v] >= 1.0) padPh[v] -= 1.0;
            padPh[v + 3] += padChord[v] * 0.997 / sr; if (padPh[v + 3] >= 1.0) padPh[v + 3] -= 1.0;
            sl  += (float) (0.04 * (2.0 * padPh[v] - 1.0));
            sr_ += (float) (0.04 * (2.0 * padPh[v + 3] - 1.0));
        }
        sl = padLpL.processSample (sl);
        sr_ = padLpR.processSample (sr_);

        l[(size_t) i] = s + bass + 0.8f * hat + sl;
        r[(size_t) i] = s + bass + 0.6f * hat + sr_;
    }
    return { l, r };
}

//==============================================================================
/** Fractional delay (windowed sinc) impulse. */
inline void addTap (Vec& h, double sr, double delayMs, float gain)
{
    const double d = delayMs * 0.001 * sr;
    for (int i = 0; i < (int) h.size(); ++i)
    {
        const double x = i - d;
        if (std::abs (x) >= 24.0) continue;
        const double s = std::abs (x) < 1e-9 ? 1.0 : std::sin (juce::MathConstants<double>::pi * x) / (juce::MathConstants<double>::pi * x);
        const double w = 0.5 + 0.5 * std::cos (juce::MathConstants<double>::pi * x / 24.0);
        h[(size_t) i] += (float) (gain * s * w);
    }
}

/** Speaker-in-room path: direct sound + exponential diffuse tail, band-limited. */
inline Vec roomPath (double sr, double delayMs, double rt60, double lengthMs, float gainDb, unsigned seed,
                     bool invert = false, double tailLevel = 0.3)
{
    Vec h ((size_t) (lengthMs * 0.001 * sr), 0.0f);
    addTap (h, sr, delayMs, 1.0f);
    std::mt19937 rng (seed);
    Normal nd (0.0f, 1.0f);
    const double tau = rt60 / 6.91;
    const int start = (int) (delayMs * 0.001 * sr) + 30;
    for (int i = start; i < (int) h.size(); ++i)
    {
        const double t = (i - start) / sr;
        h[(size_t) i] += (float) (tailLevel * 0.25 * nd (rng) * std::exp (-t / tau));
    }
    using C = juce::dsp::IIR::Coefficients<float>;
    juce::dsp::IIR::Filter<float> hp (C::makeHighPass (sr, 80.0)), lp (C::makeLowPass (sr, 8000.0));
    for (auto& v : h) v = lp.processSample (hp.processSample (v));
    const float g = juce::Decibels::decibelsToGain (gainDb) * (invert ? -1.0f : 1.0f);
    for (auto& v : h) v *= g;
    return h;
}

/** Headphone leakage path: short, high-passed, presence peak. */
inline Vec headphonePath (double sr, float gainDb)
{
    Vec h ((size_t) (0.02 * sr), 0.0f);
    addTap (h, sr, 0.4, 1.0f);
    using C = juce::dsp::IIR::Coefficients<float>;
    juce::dsp::IIR::Filter<float> hp (C::makeHighPass (sr, 400.0)), pk (C::makePeakFilter (sr, 3000.0, 1.0f, 2.5f));
    for (auto& v : h) v = pk.processSample (hp.processSample (v));
    for (auto& v : h) v *= juce::Decibels::decibelsToGain (gainDb);
    return h;
}

/** Fast FFT overlap-add convolution (offline). */
inline Vec convolve (const Vec& x, const Vec& h)
{
    if (h.empty() || x.empty()) return Vec (x.size(), 0.0f);
    const int L = (int) h.size();
    int order = 1;
    while ((1 << order) < 2 * L) ++order;
    const int M = 1 << order, blk = M - L + 1;
    juce::dsp::FFT fft (order);
    std::vector<float> H ((size_t) M * 2, 0.0f), buf ((size_t) M * 2, 0.0f);
    std::copy (h.begin(), h.end(), H.begin());
    fft.performRealOnlyForwardTransform (H.data(), true);

    Vec y (x.size() + (size_t) L, 0.0f);
    for (int pos = 0; pos < (int) x.size(); pos += blk)
    {
        std::fill (buf.begin(), buf.end(), 0.0f);
        const int n = std::min (blk, (int) x.size() - pos);
        std::copy (x.begin() + pos, x.begin() + pos + n, buf.begin());
        fft.performRealOnlyForwardTransform (buf.data(), true);
        for (int k = 0; k <= M / 2; ++k)
        {
            const float ar = buf[(size_t) (2 * k)], ai = buf[(size_t) (2 * k + 1)];
            const float br = H[(size_t) (2 * k)], bi = H[(size_t) (2 * k + 1)];
            buf[(size_t) (2 * k)] = ar * br - ai * bi;
            buf[(size_t) (2 * k + 1)] = ar * bi + ai * br;
        }
        fft.performRealOnlyInverseTransform (buf.data());
        for (int i = 0; i < M && pos + i < (int) y.size(); ++i)
            y[(size_t) (pos + i)] += buf[(size_t) i];
    }
    y.resize (x.size());
    return y;
}

inline Vec add (const Vec& a, const Vec& b, float gb = 1.0f)
{
    Vec y (a.size());
    for (size_t i = 0; i < a.size(); ++i) y[i] = a[i] + gb * (i < b.size() ? b[i] : 0.0f);
    return y;
}

inline double energy (const Vec& v, int a, int b)
{
    double e = 0.0;
    for (int i = std::max (0, a); i < std::min ((int) v.size(), b); ++i) e += (double) v[(size_t) i] * v[(size_t) i];
    return e;
}

inline double rmsDb (const Vec& v, int a, int b)
{
    return 10.0 * std::log10 (energy (v, a, b) / std::max (1, b - a) + 1e-30);
}

inline float scaleTo (Vec& v, const Vec& ref, double relDb)
{
    const double a = energy (v, 0, (int) v.size()), b = energy (ref, 0, (int) ref.size());
    const float g = (float) std::sqrt (b / std::max (a, 1e-30) * std::pow (10.0, relDb / 10.0));
    for (auto& x : v) x *= g;
    return g;
}
} // namespace sig
