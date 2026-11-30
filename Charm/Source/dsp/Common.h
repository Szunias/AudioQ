#pragma once

// CHARM shared DSP toolkit. Pure C++17 (no JUCE), header-only, real-time safe after prepare().

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <functional>
#include <vector>

namespace charm
{
constexpr float kPi    = 3.14159265358979323846f;
constexpr float kTwoPi = 6.28318530717958647692f;

/** Exact comparison, for cache invalidation and sentinels (keeps -Wfloat-equal quiet where exactness is intended). */
template <typename T> inline bool exactlyEqual (T a, T b) noexcept { return std::equal_to<T>{} (a, b); }

/** NaN-safe clamp: a NaN maps to lo (so a poisoned parameter can never reach an index computation). */
inline float clampf (float v, float lo, float hi) noexcept { return v >= lo ? (v <= hi ? v : hi) : lo; }
/** v if finite, otherwise fallback. */
inline float finiteOr (float v, float fallback) noexcept    { return std::isfinite (v) ? v : fallback; }
inline float lerp (float a, float b, float t) noexcept     { return a + (b - a) * t; }
inline float dbToGain (float db) noexcept                  { return std::pow (10.0f, db * 0.05f); }
inline float gainToDb (float g) noexcept                   { return 20.0f * std::log10 (std::max (g, 1.0e-9f)); }
inline float smoothstep (float x) noexcept                 { x = clampf (x, 0.0f, 1.0f); return x * x * (3.0f - 2.0f * x); }

/** Cheap Pade-style tanh (within ~2 %; saturates at +-1). Use std::tanh where tone matters. */
inline float fastTanh (float x) noexcept
{
    if (x < -3.0f) return -1.0f;
    if (x >  3.0f) return  1.0f;
    const float x2 = x * x;
    return x * (27.0f + x2) / (27.0f + 9.0f * x2);
}

/** Flushes denormals / non-finite values to zero (cheap guard for recursive states). */
inline float sanitize (float v) noexcept
{
    return (std::isfinite (v) && std::abs (v) > 1.0e-25f) ? v : 0.0f;
}

/** One-pole smoother / low-pass. coefficient from time constant in seconds. */
struct OnePole
{
    float a = 0.0f, z = 0.0f;
    void setTime (float seconds, float sampleRate) noexcept
    {
        a = seconds <= 0.0f ? 0.0f : std::exp (-1.0f / (seconds * sampleRate));
    }
    void setCutoff (float hz, float sampleRate) noexcept
    {
        a = std::exp (-kTwoPi * clampf (hz, 1.0f, 0.49f * sampleRate) / sampleRate);
    }
    float process (float x) noexcept { z = x + (z - x) * a; return z; }
    void reset (float v = 0.0f) noexcept { z = v; }
};

/** Linear parameter ramp across a block (avoids zipper noise). */
struct Ramp
{
    float current = 0.0f, target = 0.0f, step = 0.0f;
    int remaining = 0;
    void reset (float v) noexcept { current = target = v; step = 0.0f; remaining = 0; }
    void setTarget (float t, int samples) noexcept
    {
        target = t;
        remaining = std::max (1, samples);
        step = (target - current) / (float) remaining;
    }
    /** Re-arms only when the target actually moves, so a target that is re-sent every block finishes
        as one linear ramp of `samples` (a fixed time) instead of restarting at every block boundary. */
    void glideTo (float t, int samples) noexcept
    {
        if (std::abs (t - target) > 1.0e-7f) setTarget (t, samples);
    }
    float next() noexcept
    {
        if (remaining > 0) { current += step; if (--remaining == 0) current = target; }
        return current;
    }
};

/** A list of audio buffers to zero incrementally: lets a module drop its state in a cheap "light" reset
    on the audio thread and have the (multi-megabyte) delay memory cleared in bounded slices over the
    following idle blocks. Spans are registered in prepare() (allocation happens there only). */
struct ClearSpans
{
    struct Span { float* data; size_t size; };
    std::vector<Span> spans;
    size_t span = 0, pos = 0;
    bool pending = false;

    void clearList() { spans.clear(); span = pos = 0; pending = false; }
    void add (std::vector<float>& v) { if (! v.empty()) spans.push_back ({ v.data(), v.size() }); }
    void begin() noexcept { span = 0; pos = 0; pending = ! spans.empty(); }
    /** Zeroes at most `budget` samples; returns the number zeroed. pending turns false when done. */
    size_t step (size_t budget) noexcept
    {
        size_t done = 0;
        while (pending && done < budget)
        {
            const Span& sp = spans[span];
            const size_t k = std::min (budget - done, sp.size - pos);
            std::fill (sp.data + pos, sp.data + pos + k, 0.0f);
            pos += k; done += k;
            if (pos >= sp.size) { pos = 0; if (++span >= spans.size()) pending = false; }
        }
        return done;
    }
    size_t total() const noexcept { size_t t = 0; for (const auto& sp : spans) t += sp.size; return t; }
    size_t remaining() const noexcept
    {
        if (! pending) return 0;
        size_t r = spans[span].size - pos;
        for (size_t k = span + 1; k < spans.size(); ++k) r += spans[k].size;
        return r;
    }
};

/** RBJ biquad (transposed direct form II), per-channel state. */
struct Biquad
{
    enum class Type { lowpass, highpass, bandpass, peak, lowShelf, highShelf, allpass };

    float b0 = 1, b1 = 0, b2 = 0, a1 = 0, a2 = 0;
    float z1 = 0, z2 = 0;

    void set (Type t, float hz, float q, float gainDb, float sampleRate) noexcept
    {
        hz = clampf (hz, 5.0f, 0.49f * sampleRate);
        q = std::max (q, 0.05f);
        const float A = std::pow (10.0f, gainDb / 40.0f);
        const float w = kTwoPi * hz / sampleRate;
        const float cs = std::cos (w), sn = std::sin (w);
        const float alpha = sn / (2.0f * q);
        float nb0 = 1, nb1 = 0, nb2 = 0, na0 = 1, na1 = 0, na2 = 0;
        switch (t)
        {
            case Type::lowpass:  nb0 = (1 - cs) / 2; nb1 = 1 - cs; nb2 = (1 - cs) / 2; na0 = 1 + alpha; na1 = -2 * cs; na2 = 1 - alpha; break;
            case Type::highpass: nb0 = (1 + cs) / 2; nb1 = -(1 + cs); nb2 = (1 + cs) / 2; na0 = 1 + alpha; na1 = -2 * cs; na2 = 1 - alpha; break;
            case Type::bandpass: nb0 = alpha; nb1 = 0; nb2 = -alpha; na0 = 1 + alpha; na1 = -2 * cs; na2 = 1 - alpha; break;
            case Type::peak:     nb0 = 1 + alpha * A; nb1 = -2 * cs; nb2 = 1 - alpha * A; na0 = 1 + alpha / A; na1 = -2 * cs; na2 = 1 - alpha / A; break;
            case Type::allpass:  nb0 = 1 - alpha; nb1 = -2 * cs; nb2 = 1 + alpha; na0 = 1 + alpha; na1 = -2 * cs; na2 = 1 - alpha; break;
            case Type::lowShelf:
            {
                const float sq = 2.0f * std::sqrt (A) * alpha;
                nb0 = A * ((A + 1) - (A - 1) * cs + sq); nb1 = 2 * A * ((A - 1) - (A + 1) * cs); nb2 = A * ((A + 1) - (A - 1) * cs - sq);
                na0 = (A + 1) + (A - 1) * cs + sq; na1 = -2 * ((A - 1) + (A + 1) * cs); na2 = (A + 1) + (A - 1) * cs - sq;
                break;
            }
            case Type::highShelf:
            {
                const float sq = 2.0f * std::sqrt (A) * alpha;
                nb0 = A * ((A + 1) + (A - 1) * cs + sq); nb1 = -2 * A * ((A - 1) + (A + 1) * cs); nb2 = A * ((A + 1) + (A - 1) * cs - sq);
                na0 = (A + 1) - (A - 1) * cs + sq; na1 = 2 * ((A - 1) - (A + 1) * cs); na2 = (A + 1) - (A - 1) * cs - sq;
                break;
            }
        }
        b0 = nb0 / na0; b1 = nb1 / na0; b2 = nb2 / na0; a1 = na1 / na0; a2 = na2 / na0;
    }

    float process (float x) noexcept
    {
        const float y = b0 * x + z1;
        z1 = sanitize (b1 * x - a1 * y + z2);
        z2 = sanitize (b2 * x - a2 * y);
        return y;
    }
    void reset() noexcept { z1 = z2 = 0.0f; }
};

/** Circular delay line with fractional (cubic Hermite) read. Capacity fixed in prepare(). */
struct DelayLine
{
    std::vector<float> buf;
    int mask = 0, write = 0;

    void prepare (int maxDelaySamples)
    {
        int size = 1;
        while (size < maxDelaySamples + 4) size <<= 1;
        buf.assign ((size_t) size, 0.0f);
        mask = size - 1;
        write = 0;
    }
    void reset() noexcept { std::fill (buf.begin(), buf.end(), 0.0f); write = 0; }
    int capacity() const noexcept { return mask - 3; }

    void push (float x) noexcept { buf[(size_t) write] = x; write = (write + 1) & mask; }

    /** Sample written `delay` samples ago (delay >= 1; fractional). Call before push for "delay" semantics
        relative to the next write, i.e. read(d) after push(x) returns x for d == 1. */
    float read (float delay) const noexcept
    {
        delay = clampf (delay, 1.0f, (float) capacity());
        const float pos = (float) write - delay;
        const int i = (int) std::floor (pos);
        const float f = pos - (float) i;
        const float xm1 = buf[(size_t) ((i - 1) & mask)];
        const float x0  = buf[(size_t) (i & mask)];
        const float x1  = buf[(size_t) ((i + 1) & mask)];
        const float x2  = buf[(size_t) ((i + 2) & mask)];
        const float c1 = 0.5f * (x1 - xm1);
        const float c2 = xm1 - 2.5f * x0 + 2.0f * x1 - 0.5f * x2;
        const float c3 = 0.5f * (x2 - xm1) + 1.5f * (x0 - x1);
        return ((c3 * f + c2) * f + c1) * f + x0;
    }

    float readInt (int delay) const noexcept { return buf[(size_t) ((write - delay) & mask)]; }
};

/** Schroeder allpass on a DelayLine (used for diffusion). */
struct Allpass
{
    DelayLine d;
    float g = 0.6f;
    float delay = 100.0f;
    void prepare (int maxDelay) { d.prepare (maxDelay); }
    void reset() noexcept { d.reset(); }
    float process (float x) noexcept
    {
        const float v = d.read (delay);
        const float w = x + g * v;
        d.push (sanitize (w));
        return v - g * w;
    }
};

/** xorshift32 RNG (deterministic, allocation-free). */
struct Rng
{
    uint32_t s = 0x9E3779B9u;
    explicit Rng (uint32_t seed = 0x9E3779B9u) : s (seed ? seed : 1u) {}
    uint32_t nextU() noexcept { s ^= s << 13; s ^= s >> 17; s ^= s << 5; return s; }
    float next01() noexcept { return (float) (nextU() >> 8) * (1.0f / 16777216.0f); }
    float nextBipolar() noexcept { return next01() * 2.0f - 1.0f; }
};

/** Sine LFO + smoothed random ("drift") LFO. Phase in [0,1). */
struct Lfo
{
    float phase = 0.0f, inc = 0.0f;
    Rng rng;
    float randA = 0.0f, randB = 0.0f, randPhase = 0.0f, randInc = 0.0f;

    void setRate (float hz, float sampleRate) noexcept { inc = hz / sampleRate; randInc = inc; }
    void setPhase (float p) noexcept { phase = p - std::floor (p); }
    float sine() noexcept
    {
        const float v = std::sin (kTwoPi * phase);
        phase += inc; if (phase >= 1.0f) phase -= 1.0f;
        return v;
    }
    /** Smooth random in [-1, 1] (cosine-interpolated new target each cycle). */
    float drift() noexcept
    {
        randPhase += randInc;
        if (randPhase >= 1.0f) { randPhase -= 1.0f; randA = randB; randB = rng.nextBipolar(); }
        const float t = 0.5f - 0.5f * std::cos (kPi * randPhase);
        return randA + (randB - randA) * t;
    }
};

/** DC blocker (one-zero one-pole). */
struct DcBlocker
{
    float x1 = 0, y1 = 0, r = 0.995f;
    void prepare (float sampleRate) noexcept { r = std::exp (-kTwoPi * 12.0f / sampleRate); }
    float process (float x) noexcept { const float y = x - x1 + r * y1; x1 = x; y1 = sanitize (y); return y; }
    void reset() noexcept { x1 = y1 = 0.0f; }
};

/** Musical time helpers. */
inline float beatsToSeconds (float beats, float bpm) noexcept { return beats * 60.0f / std::max (bpm, 20.0f); }
} // namespace charm
