#pragma once

#include "Common.h"
#include <array>

/**
    CHARM flavours: curated trajectories through the effect's parameter space.

    Every flavour defines keyframes at MAGIC = 0, 0.25, 0.5, 0.75 and 1 for each
    internal parameter. resolve() interpolates them with a monotone cubic
    (Fritsch-Carlson), so turning the knob is smooth and never overshoots a
    keyframe. At MAGIC = 0 every flavour is transparent.

    Echo times are in beats (tempo-synced) unless the flavour says otherwise,
    and are constant along the knob so turning MAGIC never makes the echoes glide;
    only levels, feedback, colour, space and motion evolve.
*/
namespace charm
{
enum Flavour : int { tapeEcho = 0, dream, crystal, grit, wide, dub, numFlavours };

inline const char* flavourName (int f)
{
    static const char* names[] = { "Tape Echo", "Dream", "Crystal", "Grit", "Wide", "Dub" };
    return names[std::clamp (f, 0, (int) numFlavours - 1)];
}

/** What the flavour does, in one plain sentence (tooltips, screen readers). */
inline const char* flavourTagline (int f)
{
    static const char* lines[] = {
        "Tape delay (dotted 1/8 and 1/4 by default) with wow and tape saturation; the repeats get darker as MAGIC rises.",
        "Large diffuse hall (2 to 6 s decay) with chorus and soft, diffused echoes; a touch of shimmer at the top.",
        "Pitched shimmer (an octave up by default) into a long, bright hall (3 to 10 s decay) with ping-pong echoes.",
        "Saturation that gets harder as MAGIC rises, short slaps (1/16 and 1/8 by default) and a moving filter.",
        "Mid/side widening, Haas taps (11 ms left, 17 ms right by default), chorus and a small room.",
        "Dark ping-pong echoes (dotted 1/8 by default) with high feedback, a moving filter and tape age.",
    };
    return lines[std::clamp (f, 0, (int) numFlavours - 1)];
}

/** The flavour's signal chain as a short panel legend. */
inline const char* flavourChain (int f)
{
    static const char* lines[] = {
        "TAPE DELAY \xc2\xb7 WOW \xc2\xb7 SATURATION",
        "HALL \xc2\xb7 CHORUS \xc2\xb7 DIFFUSE ECHO",
        "SHIMMER \xc2\xb7 LONG HALL \xc2\xb7 PING-PONG",
        "DRIVE \xc2\xb7 SLAP \xc2\xb7 FILTER",
        "M/S WIDTH \xc2\xb7 HAAS \xc2\xb7 CHORUS",
        "PING-PONG \xc2\xb7 FILTER \xc2\xb7 TAPE",
    };
    return lines[std::clamp (f, 0, (int) numFlavours - 1)];
}

/** Every value the engine needs for one block. */
struct ResolvedParams
{
    // drive / body
    float drive = 0, character = 0, bias = 0, satTone = 0, satMix = 1, bodyWidth = 1;
    // echo
    float echoLevel = 0, echoBeatsL = 0.75f, echoBeatsR = 1.0f, echoFreeMsL = 0, echoFreeMsR = 0;
    float feedback = 0, pingPong = 0, echoLowCut = 120, echoHighCut = 6000, age = 0, wow = 0, echoDiffusion = 0, echoWidth = 1;
    // space
    float spaceLevel = 0, echoToSpace = 0, size = 0.5f, decay = 1.5f, damping = 0.5f, preDelay = 0.02f;
    float spaceDiffusion = 0.7f, modulation = 0.3f, shimmer = 0, shimmerInterval = 12, spaceLowCut = 150, spaceWidth = 1;
    // motion (on the wet bus)
    float motionRateBeats = 4, pan = 0, tremolo = 0, filter = 0, chorus = 0, shape = 0;
    // mix-ready
    float duckAmount = 0.5f, duckEnvelope = 0.3f, duckRelease = 0.25f;
    // wet tone tilt (dB at the shelf extremes)
    float wetTilt = 0;
};

namespace detail
{
    using Knots = std::array<float, 5>;   // values at MAGIC 0, .25, .5, .75, 1

    /** Monotone cubic interpolation (Fritsch-Carlson) of 5 equally spaced knots at t in [0, 1]. */
    inline float monotone (const Knots& y, float t) noexcept
    {
        t = clampf (t, 0.0f, 1.0f);
        constexpr float h = 0.25f;
        std::array<float, 4> d {};
        for (int i = 0; i < 4; ++i) d[(size_t) i] = (y[(size_t) i + 1] - y[(size_t) i]) / h;
        std::array<float, 5> m {};
        m[0] = d[0];
        m[4] = d[3];
        for (int i = 1; i < 4; ++i)
            m[(size_t) i] = (d[(size_t) i - 1] * d[(size_t) i] <= 0.0f) ? 0.0f : 0.5f * (d[(size_t) i - 1] + d[(size_t) i]);
        for (int i = 0; i < 4; ++i)
        {
            if (std::abs (d[(size_t) i]) < 1.0e-12f) { m[(size_t) i] = m[(size_t) i + 1] = 0.0f; continue; }
            const float a = m[(size_t) i] / d[(size_t) i], b = m[(size_t) i + 1] / d[(size_t) i];
            const float s = a * a + b * b;
            if (s > 9.0f) { const float tau = 3.0f / std::sqrt (s); m[(size_t) i] = tau * a * d[(size_t) i]; m[(size_t) i + 1] = tau * b * d[(size_t) i]; }
        }
        const int seg = std::min (3, (int) (t / h));
        const float u = (t - (float) seg * h) / h;
        const float u2 = u * u, u3 = u2 * u;
        const float h00 = 2 * u3 - 3 * u2 + 1, h10 = u3 - 2 * u2 + u, h01 = -2 * u3 + 3 * u2, h11 = u3 - u2;
        return h00 * y[(size_t) seg] + h10 * h * m[(size_t) seg] + h01 * y[(size_t) seg + 1] + h11 * h * m[(size_t) seg + 1];
    }

    struct Table
    {
        Knots drive, character, bias, satTone, satMix, bodyWidth;
        Knots echoLevel, feedback, pingPong, echoLowCut, echoHighCut, age, wow, echoDiffusion, echoWidth;
        Knots spaceLevel, echoToSpace, size, decay, damping, preDelay, spaceDiffusion, modulation, shimmer, spaceLowCut, spaceWidth;
        Knots pan, tremolo, filter, chorus;
        Knots duckAmount, duckEnvelope;
        float echoBeatsL, echoBeatsR, echoFreeMsL, echoFreeMsR, shimmerInterval, motionRateBeats, shape, duckRelease;
    };

    constexpr Knots k (float a, float b, float c, float d, float e) { return { a, b, c, d, e }; }
    constexpr Knots flat (float v) { return { v, v, v, v, v }; }

    inline const Table& table (int f)
    {
        static const std::array<Table, numFlavours> tables = { {
            // ----------------------------------------------------------------- TAPE ECHO
            { /*drive*/ k (0, 0.14f, 0.28f, 0.42f, 0.58f), /*character*/ flat (0.15f), /*bias*/ flat (0.1f),
              /*satTone*/ k (0, -0.08f, -0.14f, -0.2f, -0.26f), /*satMix*/ flat (1), /*bodyWidth*/ k (1, 1.02f, 1.05f, 1.08f, 1.1f),
              /*echoLevel*/ k (0, 0.26f, 0.4f, 0.54f, 0.7f), /*feedback*/ k (0.1f, 0.24f, 0.38f, 0.52f, 0.66f),
              /*pingPong*/ flat (0.3f), /*lowCut*/ flat (160), /*highCut*/ k (6500, 5800, 4800, 4000, 3400),
              /*age*/ k (0.15f, 0.25f, 0.38f, 0.5f, 0.62f), /*wow*/ k (0.08f, 0.14f, 0.2f, 0.28f, 0.36f),
              /*echoDiffusion*/ k (0, 0.05f, 0.12f, 0.2f, 0.3f), /*echoWidth*/ flat (0.9f),
              /*spaceLevel*/ k (0, 0.05f, 0.1f, 0.16f, 0.24f), /*echoToSpace*/ flat (0.25f), /*size*/ flat (0.38f),
              /*decay*/ k (1.0f, 1.2f, 1.5f, 1.8f, 2.2f), /*damping*/ flat (0.6f), /*preDelay*/ flat (0.012f),
              /*spaceDiffusion*/ flat (0.7f), /*modulation*/ flat (0.3f), /*shimmer*/ flat (0), /*spaceLowCut*/ flat (200), /*spaceWidth*/ flat (0.9f),
              /*pan*/ flat (0), /*tremolo*/ flat (0), /*filter*/ flat (0), /*chorus*/ k (0, 0.04f, 0.08f, 0.12f, 0.16f),
              /*duckAmount*/ flat (0.5f), /*duckEnvelope*/ flat (0.25f),
              /*beatsL*/ 0.75f, /*beatsR*/ 1.0f, /*freeL*/ 0, /*freeR*/ 0, /*shimmerInterval*/ 12, /*motionRate*/ 4, /*shape*/ 0, /*release*/ 0.28f },

            // ----------------------------------------------------------------- DREAM
            { /*drive*/ k (0, 0.06f, 0.1f, 0.14f, 0.18f), /*character*/ flat (0), /*bias*/ flat (0),
              /*satTone*/ flat (0.05f), /*satMix*/ flat (1), /*bodyWidth*/ k (1, 1.05f, 1.12f, 1.18f, 1.25f),
              /*echoLevel*/ k (0, 0.1f, 0.18f, 0.26f, 0.34f), /*feedback*/ k (0.25f, 0.32f, 0.4f, 0.48f, 0.56f),
              /*pingPong*/ flat (0.6f), /*lowCut*/ flat (220), /*highCut*/ k (7500, 7000, 6200, 5600, 5000),
              /*age*/ flat (0.12f), /*wow*/ flat (0.15f),
              /*echoDiffusion*/ k (0.35f, 0.45f, 0.58f, 0.7f, 0.82f), /*echoWidth*/ flat (1),
              /*spaceLevel*/ k (0, 0.24f, 0.38f, 0.54f, 0.72f), /*echoToSpace*/ flat (0.4f), /*size*/ k (0.55f, 0.62f, 0.7f, 0.78f, 0.86f),
              /*decay*/ k (2.2f, 2.8f, 3.6f, 4.6f, 6.0f), /*damping*/ flat (0.42f), /*preDelay*/ k (0.018f, 0.022f, 0.028f, 0.034f, 0.04f),
              /*spaceDiffusion*/ flat (0.8f), /*modulation*/ flat (0.5f), /*shimmer*/ k (0, 0, 0.05f, 0.13f, 0.24f), /*spaceLowCut*/ flat (220), /*spaceWidth*/ flat (1),
              /*pan*/ k (0, 0.04f, 0.08f, 0.14f, 0.2f), /*tremolo*/ flat (0), /*filter*/ flat (0), /*chorus*/ k (0.05f, 0.12f, 0.2f, 0.28f, 0.35f),
              /*duckAmount*/ flat (0.55f), /*duckEnvelope*/ flat (0.25f),
              /*beatsL*/ 0.75f, /*beatsR*/ 1.5f, /*freeL*/ 0, /*freeR*/ 0, /*shimmerInterval*/ 12, /*motionRate*/ 8, /*shape*/ 0, /*release*/ 0.35f },

            // ----------------------------------------------------------------- CRYSTAL
            { /*drive*/ k (0, 0.03f, 0.06f, 0.08f, 0.1f), /*character*/ flat (0), /*bias*/ flat (0),
              /*satTone*/ flat (0.1f), /*satMix*/ flat (1), /*bodyWidth*/ k (1, 1.06f, 1.14f, 1.22f, 1.3f),
              /*echoLevel*/ k (0, 0.1f, 0.17f, 0.24f, 0.32f), /*feedback*/ k (0.32f, 0.38f, 0.45f, 0.52f, 0.6f),
              /*pingPong*/ flat (0.8f), /*lowCut*/ flat (300), /*highCut*/ flat (9500),
              /*age*/ flat (0.05f), /*wow*/ flat (0.06f),
              /*echoDiffusion*/ flat (0.5f), /*echoWidth*/ flat (1),
              /*spaceLevel*/ k (0, 0.22f, 0.36f, 0.5f, 0.68f), /*echoToSpace*/ flat (0.5f), /*size*/ k (0.68f, 0.74f, 0.8f, 0.88f, 0.95f),
              /*decay*/ k (3.0f, 4.0f, 5.5f, 7.5f, 10.0f), /*damping*/ flat (0.25f), /*preDelay*/ flat (0.03f),
              /*spaceDiffusion*/ flat (0.85f), /*modulation*/ flat (0.4f), /*shimmer*/ k (0.05f, 0.2f, 0.4f, 0.6f, 0.8f), /*spaceLowCut*/ flat (350), /*spaceWidth*/ flat (1),
              /*pan*/ flat (0), /*tremolo*/ flat (0), /*filter*/ k (0, 0.04f, 0.08f, 0.12f, 0.15f), /*chorus*/ flat (0.2f),
              /*duckAmount*/ flat (0.55f), /*duckEnvelope*/ flat (0.2f),
              /*beatsL*/ 0.5f, /*beatsR*/ 0.75f, /*freeL*/ 0, /*freeR*/ 0, /*shimmerInterval*/ 12, /*motionRate*/ 8, /*shape*/ 0, /*release*/ 0.3f },

            // ----------------------------------------------------------------- GRIT
            { /*drive*/ k (0, 0.3f, 0.5f, 0.7f, 0.9f), /*character*/ k (0.8f, 1.0f, 1.3f, 1.65f, 2.0f), /*bias*/ flat (0.2f),
              /*satTone*/ k (0, 0.1f, 0.15f, 0.2f, 0.25f), /*satMix*/ k (1, 1, 0.95f, 0.9f, 0.85f), /*bodyWidth*/ flat (1),
              /*echoLevel*/ k (0, 0.08f, 0.14f, 0.2f, 0.26f), /*feedback*/ k (0.15f, 0.2f, 0.26f, 0.3f, 0.35f),
              /*pingPong*/ flat (0.2f), /*lowCut*/ flat (200), /*highCut*/ k (4000, 3600, 3100, 2800, 2500),
              /*age*/ k (0.5f, 0.6f, 0.7f, 0.8f, 0.9f), /*wow*/ k (0.2f, 0.27f, 0.35f, 0.42f, 0.5f),
              /*echoDiffusion*/ flat (0), /*echoWidth*/ flat (0.8f),
              /*spaceLevel*/ k (0, 0.05f, 0.08f, 0.12f, 0.16f), /*echoToSpace*/ flat (0.1f), /*size*/ flat (0.2f),
              /*decay*/ k (0.6f, 0.7f, 0.8f, 0.9f, 1.0f), /*damping*/ flat (0.7f), /*preDelay*/ flat (0.005f),
              /*spaceDiffusion*/ flat (0.6f), /*modulation*/ flat (0.2f), /*shimmer*/ flat (0), /*spaceLowCut*/ flat (250), /*spaceWidth*/ flat (0.7f),
              /*pan*/ flat (0), /*tremolo*/ k (0, 0, 0.04f, 0.1f, 0.16f), /*filter*/ k (0, 0.06f, 0.12f, 0.18f, 0.25f), /*chorus*/ flat (0),
              /*duckAmount*/ flat (0.4f), /*duckEnvelope*/ flat (0.15f),
              /*beatsL*/ 0.25f, /*beatsR*/ 0.5f, /*freeL*/ 0, /*freeR*/ 0, /*shimmerInterval*/ 12, /*motionRate*/ 2, /*shape*/ 0.4f, /*release*/ 0.2f },

            // ----------------------------------------------------------------- WIDE
            { /*drive*/ k (0, 0.04f, 0.07f, 0.1f, 0.12f), /*character*/ flat (0), /*bias*/ flat (0),
              /*satTone*/ k (0, 0.03f, 0.05f, 0.08f, 0.1f), /*satMix*/ flat (1), /*bodyWidth*/ k (1, 1.15f, 1.3f, 1.45f, 1.6f),
              /*echoLevel*/ k (0, 0.12f, 0.2f, 0.28f, 0.36f), /*feedback*/ flat (0), /*pingPong*/ flat (0),
              /*lowCut*/ flat (300), /*highCut*/ flat (12000), /*age*/ flat (0), /*wow*/ flat (0.05f),
              /*echoDiffusion*/ flat (0.3f), /*echoWidth*/ flat (1),
              /*spaceLevel*/ k (0, 0.07f, 0.13f, 0.2f, 0.28f), /*echoToSpace*/ flat (0), /*size*/ flat (0.3f),
              /*decay*/ k (0.6f, 0.75f, 0.9f, 1.05f, 1.2f), /*damping*/ flat (0.5f), /*preDelay*/ flat (0.008f),
              /*spaceDiffusion*/ flat (0.75f), /*modulation*/ flat (0.4f), /*shimmer*/ flat (0), /*spaceLowCut*/ flat (300), /*spaceWidth*/ flat (1),
              /*pan*/ flat (0), /*tremolo*/ flat (0), /*filter*/ flat (0), /*chorus*/ k (0.1f, 0.25f, 0.4f, 0.55f, 0.7f),
              /*duckAmount*/ flat (0.35f), /*duckEnvelope*/ flat (0.05f),
              /*beatsL*/ 0, /*beatsR*/ 0, /*freeL*/ 11.0f, /*freeR*/ 17.0f, /*shimmerInterval*/ 12, /*motionRate*/ 8, /*shape*/ 0, /*release*/ 0.2f },

            // ----------------------------------------------------------------- DUB
            { /*drive*/ k (0, 0.1f, 0.2f, 0.28f, 0.35f), /*character*/ flat (0.2f), /*bias*/ flat (0.15f),
              /*satTone*/ k (0, -0.1f, -0.15f, -0.2f, -0.25f), /*satMix*/ flat (1), /*bodyWidth*/ flat (1),
              /*echoLevel*/ k (0, 0.34f, 0.5f, 0.65f, 0.82f), /*feedback*/ k (0.35f, 0.48f, 0.6f, 0.72f, 0.85f),
              /*pingPong*/ flat (1), /*lowCut*/ flat (260), /*highCut*/ k (3200, 2800, 2400, 2100, 1800),
              /*age*/ k (0.5f, 0.58f, 0.66f, 0.74f, 0.8f), /*wow*/ flat (0.3f),
              /*echoDiffusion*/ k (0.2f, 0.25f, 0.3f, 0.35f, 0.4f), /*echoWidth*/ flat (1),
              /*spaceLevel*/ k (0, 0.06f, 0.11f, 0.16f, 0.22f), /*echoToSpace*/ flat (0.35f), /*size*/ flat (0.42f),
              /*decay*/ k (1.5f, 1.9f, 2.3f, 2.7f, 3.0f), /*damping*/ flat (0.55f), /*preDelay*/ flat (0.015f),
              /*spaceDiffusion*/ flat (0.6f), /*modulation*/ flat (0.35f), /*shimmer*/ flat (0), /*spaceLowCut*/ flat (250), /*spaceWidth*/ flat (1),
              /*pan*/ flat (0), /*tremolo*/ flat (0), /*filter*/ k (0, 0.08f, 0.16f, 0.24f, 0.3f), /*chorus*/ flat (0),
              /*duckAmount*/ flat (0.45f), /*duckEnvelope*/ flat (0.4f),
              /*beatsL*/ 0.75f, /*beatsR*/ 0.75f, /*freeL*/ 0, /*freeR*/ 0, /*shimmerInterval*/ 12, /*motionRate*/ 4, /*shape*/ 0, /*release*/ 0.35f },
        } };
        return tables[(size_t) std::clamp (f, 0, (int) numFlavours - 1)];
    }
}

/**
    Resolves every internal parameter for (flavour, magic) with the user's
    secondary controls folded in.
      tone      -1..1  dark..bright (wet tilt +-6 dB, drive tone offset)
      duck       0..1  mix-ready strength (0.5 = flavour default, 0 = off, 1 = double)
      variation  0..1  reproducible alternative choices ("Surprise me"); 0 = canonical
*/
inline ResolvedParams resolve (int flavour, float magic, float tone, float duck, float variation) noexcept
{
    using namespace detail;
    const auto& t = table (flavour);
    const float m = clampf (magic, 0.0f, 1.0f);   // clampf maps NaN to the lower bound
    tone = std::isfinite (tone) ? clampf (tone, -1.0f, 1.0f) : 0.0f;
    ResolvedParams p;

    p.drive = monotone (t.drive, m);           p.character = monotone (t.character, m);
    p.bias = monotone (t.bias, m);             p.satTone = clampf (monotone (t.satTone, m) + 0.35f * tone, -1.0f, 1.0f);
    p.satMix = monotone (t.satMix, m);         p.bodyWidth = monotone (t.bodyWidth, m);

    p.echoLevel = monotone (t.echoLevel, m);   p.feedback = monotone (t.feedback, m);
    p.pingPong = monotone (t.pingPong, m);     p.echoLowCut = monotone (t.echoLowCut, m);
    p.echoHighCut = monotone (t.echoHighCut, m) * std::pow (2.0f, 0.6f * tone);
    p.age = monotone (t.age, m);               p.wow = monotone (t.wow, m);
    p.echoDiffusion = monotone (t.echoDiffusion, m); p.echoWidth = monotone (t.echoWidth, m);
    p.echoBeatsL = t.echoBeatsL;  p.echoBeatsR = t.echoBeatsR;
    p.echoFreeMsL = t.echoFreeMsL; p.echoFreeMsR = t.echoFreeMsR;

    p.spaceLevel = monotone (t.spaceLevel, m); p.echoToSpace = monotone (t.echoToSpace, m);
    p.size = monotone (t.size, m);             p.decay = monotone (t.decay, m);
    p.damping = clampf (monotone (t.damping, m) - 0.15f * tone, 0.0f, 1.0f);
    p.preDelay = monotone (t.preDelay, m);
    p.spaceDiffusion = monotone (t.spaceDiffusion, m); p.modulation = monotone (t.modulation, m);
    p.shimmer = monotone (t.shimmer, m);       p.shimmerInterval = t.shimmerInterval;
    p.spaceLowCut = monotone (t.spaceLowCut, m); p.spaceWidth = monotone (t.spaceWidth, m);

    p.motionRateBeats = t.motionRateBeats;     p.shape = t.shape;
    p.pan = monotone (t.pan, m);               p.tremolo = monotone (t.tremolo, m);
    p.filter = monotone (t.filter, m);         p.chorus = monotone (t.chorus, m);

    const float duckScale = 2.0f * clampf (duck, 0.0f, 1.0f);
    p.duckAmount = clampf (monotone (t.duckAmount, m) * duckScale, 0.0f, 1.0f);
    p.duckEnvelope = clampf (monotone (t.duckEnvelope, m) * duckScale, 0.0f, 1.0f);
    p.duckRelease = t.duckRelease;
    p.wetTilt = 6.0f * clampf (tone, -1.0f, 1.0f);

    // Variation: musically equivalent alternatives, chosen reproducibly from the value. The value is
    // quantised to the displayed index (#1..#999) first, so one number is always one sound and a
    // value moving within one step never re-rolls the choices.
    const int varIndex = (int) std::lround (clampf (variation, 0.0f, 1.0f) * 999.0f);
    if (varIndex > 0)
    {
        variation = (float) varIndex / 999.0f;
        Rng rng (((uint32_t) varIndex * 2246822519u) ^ ((uint32_t) flavour * 2654435761u));
        static const float divisions[] = { 0.5f, 0.6667f, 0.75f, 1.0f, 1.3333f, 1.5f };   // 8th, quarter-triplet, dotted 8th, ...
        if (p.echoBeatsL > 0.0f && rng.next01() < variation)
        {
            p.echoBeatsL = divisions[rng.nextU() % 6];
            p.echoBeatsR = divisions[rng.nextU() % 6];
        }
        if (p.echoFreeMsL > 0.0f)
        {
            p.echoFreeMsL *= 0.8f + 0.5f * rng.next01();
            p.echoFreeMsR *= 0.8f + 0.5f * rng.next01();
        }
        static const float intervals[] = { 12.0f, 7.0f, 19.0f, 12.0f };
        p.shimmerInterval = intervals[rng.nextU() % 4];
        p.motionRateBeats *= (rng.next01() < 0.5f ? 0.5f : (rng.next01() < 0.5f ? 1.0f : 2.0f));
        p.feedback = clampf (p.feedback * (0.85f + 0.3f * rng.next01()), 0.0f, 1.0f);
        p.size = clampf (p.size + 0.15f * rng.nextBipolar() * variation, 0.05f, 1.0f);
        p.pingPong = clampf (p.pingPong + 0.4f * rng.nextBipolar() * variation, 0.0f, 1.0f);
    }
    return p;
}
} // namespace charm
