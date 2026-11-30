#pragma once

// CHARM - MixReady: keeps the wet bus out of the dry signal's way (zero latency).
//
//   wet  --[6-band LR4 tree]--> b0..b5 --x g0..g5--> sum --> wet (in place)
//   dry  --[identical tree]---> per-band envelopes --+
//   wet bands ------------------> per-band envelopes --+--> spectral reduction (dB) per band
//   dry broadband envelope vs its own recent peak ---------> envelope ducking (dB, all bands)
//
// Crossover. Linkwitz-Riley 4th order at 150, 400, 1000, 2500, 6000 Hz. Each LR4 split is built from
// two Butterworth (k = sqrt2) TPT state-variable filters:
//      SVF1(x):  lp1, bp1        AP = x - 2k bp1                (2nd-order allpass, same fc/Q)
//      SVF2(lp1): LP4 = lp of lp1                                (LR4 low-pass = Butterworth^2)
//      HP4 = AP - LP4
// The LR4 identity  LP_bw^2 + HP_bw^2 = AP  holds exactly for the bilinear (TPT) forms too, so
// HP4 computed this way is the true LR4 high-pass, LP4 + HP4 == AP by construction (perfect
// reconstruction to rounding), and each split costs two SVFs instead of four biquads. TPT SVFs keep
// their precision at low fc/fs (150 Hz at 192 kHz), unlike direct-form biquads in float.
//
// Tree with allpass phase compensation (each band must see the allpass of every crossover it did not
// pass through, so all bands share one common phase and sum flat):
//      x -> split 1k -> L, H
//      L -> AP2.5k -> AP6k -> split 400 -> LL, LH;   LL -> split 150 -> b0, b1;   b2 = AP150 (LH)
//      H -> AP150  -> AP400 -> split 2.5k -> HL, HH;  b3 = AP6k (HL);              HH -> split 6k -> b4, b5
//   => b0 + .. + b5 = AP150 AP400 AP1k AP2.5k AP6k (x): |H| = 1 exactly; 16 SVFs per lane in total.
// Low sample rates: every crossover (and the allpass that compensates it, which goes through the same
// Svf4::set) is clamped to 0.45 fs, so at 8 / 11.025 kHz the 6 kHz split sits at 3.6 / 4.96 kHz instead of
// at or above Nyquist (where tan() turns negative and the SVFs diverge). The split and its allpasses always
// share one fc, so the LR4 identity, and with it the flat allpass sum, holds at every rate.
// The four lanes (wetL, wetR, dryL, dryR) run through identical filters in lock step as one 4-wide
// vector (GCC/Clang vector extensions -> SSE/NEON; a plain struct fallback elsewhere), so the dry
// reference analysis costs nothing extra over the stereo wet split.
//
// Detection, every K samples (~1.5 kHz control rate):
//   band power = mean of (L^2 + R^2)/2 over the block -> one-pole "RMS window" (tau 1..10 ms, longer
//   for the low bands so 2f ripple of a bass note does not modulate the gain) -> amplitude -> peak-ish
//   follower (attack 4 ms, release = `release`, in the linear domain = constant dB/s release).
//   Spectral reduction (dB) = amount * 12 * clamp ((dryDb - wetDb + 6) / 12, 0, 1)
//      dry 6 dB under the wet: 0 dB; equal: 6 dB * amount; dry 6+ dB over: 12 dB * amount.
//   Gated below -80..-60 dBFS of dry per band (no ducking against the noise floor).
//   Envelope ducking (dB) = envelope * 15 * smoothstep ((dryDb - peakDb + 18) / 12)
//      peak = recent peak of the broadband dry envelope (instant attack, 2.5 s decay): the echo is
//      held down while the source plays near its current level and blooms in the gaps (classic ducked
//      delay that self-adjusts to the material's level). Gated below -65..-45 dBFS.
//   Band gain = dB -> linear, smoothed by a critically damped 2-pole (2 x 1.5 ms: C1-continuous, so a
//   dry onset that slams the clamp from 0 to 12 dB within a millisecond still produces no onset kink),
//   then ramped linearly per sample: no zipper, no click.
// amount and envelope are smoothed (50 ms). With amount = envelope = 0 every gain is exactly 1.0, so
// the output is exactly the allpass sum of the bands.

#include "Common.h"

namespace charm
{
namespace mixready_detail
{
#if (defined(__GNUC__) || defined(__clang__)) && ! defined (CHARM_MIXREADY_SSE_STRUCT)
typedef float F4 __attribute__ ((vector_size (16)));
inline F4 make4 (float a, float b, float c, float d) noexcept { F4 v = { a, b, c, d }; return v; }
#elif defined(__SSE__) || defined(_M_X64) || defined(_M_AMD64) || (defined(_M_IX86_FP) && _M_IX86_FP >= 1)
}} // (namespaces reopened below: the intrinsics header must be included at global scope)
#include <xmmintrin.h>
namespace charm { namespace mixready_detail {
// MSVC (no vector extensions): the same four lanes in one SSE register.
struct alignas (16) F4
{
    union { __m128 m; float v[4]; };   // lane access (supported by MSVC, GCC and Clang)
    float& operator[] (int i) noexcept { return v[i]; }
    float operator[] (int i) const noexcept { return v[i]; }
};
inline F4 make4 (float a, float b, float c, float d) noexcept { return { _mm_setr_ps (a, b, c, d) }; }
inline F4 operator+ (F4 a, F4 b) noexcept { return { _mm_add_ps (a.m, b.m) }; }
inline F4 operator- (F4 a, F4 b) noexcept { return { _mm_sub_ps (a.m, b.m) }; }
inline F4 operator* (F4 a, F4 b) noexcept { return { _mm_mul_ps (a.m, b.m) }; }
inline F4& operator+= (F4& a, F4 b) noexcept { a.m = _mm_add_ps (a.m, b.m); return a; }
#else
struct alignas (16) F4
{
    float v[4];
    float& operator[] (int i) noexcept { return v[i]; }
    float operator[] (int i) const noexcept { return v[i]; }
};
inline F4 make4 (float a, float b, float c, float d) noexcept { F4 r; r.v[0] = a; r.v[1] = b; r.v[2] = c; r.v[3] = d; return r; }
inline F4 operator+ (F4 a, F4 b) noexcept { F4 r; for (int i = 0; i < 4; ++i) r.v[i] = a.v[i] + b.v[i]; return r; }
inline F4 operator- (F4 a, F4 b) noexcept { F4 r; for (int i = 0; i < 4; ++i) r.v[i] = a.v[i] - b.v[i]; return r; }
inline F4 operator* (F4 a, F4 b) noexcept { F4 r; for (int i = 0; i < 4; ++i) r.v[i] = a.v[i] * b.v[i]; return r; }
inline F4& operator+= (F4& a, F4 b) noexcept { a = a + b; return a; }
#endif
inline F4 splat (float x) noexcept { return make4 (x, x, x, x); }
} // namespace mixready_detail

class MixReady
{
public:
    struct Params
    {
        float amount = 0.5f;    // 0..1 spectral ducking depth (0 = off)
        float envelope = 0.3f;  // 0..1 broadband envelope ducking (classic ducked echo)
        float release = 0.25f;  // seconds
    };

    static constexpr int kNumBands = 6;

    void prepare (double sampleRate, int maxBlockSize)
    {
        (void) maxBlockSize;
        sr = (float) std::max (8000.0, sampleRate);
        K = std::max (16, (int) std::lround (32.0 * (double) sr / 48000.0));

        root.set (1000.0f, sr);  s400.set (400.0f, sr);   s150.set (150.0f, sr);
        s2500.set (2500.0f, sr); s6000.set (6000.0f, sr);
        apL2500.set (2500.0f, sr); apL6000.set (6000.0f, sr); apB2.set (150.0f, sr);
        apH150.set (150.0f, sr);   apH400.set (400.0f, sr);   apB3.set (6000.0f, sr);

        // RMS window per band: ~0.7 periods of the band centre, 1..10 ms
        static constexpr float centre[kNumBands] = { 75.0f, 245.0f, 632.0f, 1581.0f, 3873.0f, 9000.0f };
        for (int b = 0; b < kNumBands; ++b)
            kPow[b] = coeff (clampf (0.7f / centre[b], 0.001f, 0.010f));
        kPowBroad = coeff (0.002f);
        kAtt   = coeff (0.004f);
        kGain  = coeff (0.0015f);
        kParam = coeff (0.050f);
        peakDecay = std::exp (-(float) K / (2.5f * sr));
        lastRelease = -1.0f;
        updateRelease();
        prepared = true;
        reset();
    }

    void reset()
    {
        root.reset(); s400.reset(); s150.reset(); s2500.reset(); s6000.reset();
        apL2500.reset(); apL6000.reset(); apB2.reset(); apH150.reset(); apH400.reset(); apB3.reset();
        for (int b = 0; b < kNumBands; ++b)
        {
            powW[b] = powD[b] = envW[b] = envD[b] = 0.0f;
            gain[b] = gainS[b] = gainS1[b] = 1.0f; gainStep[b] = 0.0f;
            acc[b] = mixready_detail::splat (0.0f);
            reductionDb[b] = 0.0f;
        }
        accRaw = mixready_detail::splat (0.0f);
        powB = envB = peakB = 0.0f;
        duckDb = 0.0f;
        amountS = tgt.amount; envelopeS = tgt.envelope;
        counter = K;
        snapNext = true;
    }

    /** Real-time safe setter; amount/envelope are smoothed, release acts on the followers directly. */
    void setParams (const Params& p) noexcept
    {
        tgt.amount   = clampf (std::isfinite (p.amount) ? p.amount : 0.0f, 0.0f, 1.0f);
        tgt.envelope = clampf (std::isfinite (p.envelope) ? p.envelope : 0.0f, 0.0f, 1.0f);
        tgt.release  = clampf (std::isfinite (p.release) ? p.release : 0.25f, 0.02f, 3.0f);
        if (prepared) updateRelease();
    }

    /** Ducks wetL/wetR in place against the dry reference (dry buffers are read only, must not alias wet). */
    void process (float* wetL, float* wetR, const float* dryL, const float* dryR, int n) noexcept
    {
        if (! prepared || n <= 0) return;
        if (snapNext)
        {
            // the first block after reset() starts from the current targets (never from an earlier session's)
            amountS = tgt.amount; envelopeS = tgt.envelope;
            snapNext = false;
        }
        int i = 0;
        while (i < n)
        {
            const int len = std::min (counter, n - i);
            processSpan (wetL + i, wetR + i, dryL + i, dryR + i, len);
            i += len;
            counter -= len;
            if (counter == 0) { controlTick(); counter = K; }
        }
    }

    /** Metering (audio-thread values, not synchronised): current spectral reduction of band b (dB, >= 0)
        and broadband envelope ducking (dB, >= 0). */
    float getBandReductionDb (int band) const noexcept { return reductionDb[std::min (std::max (band, 0), kNumBands - 1)]; }
    float getEnvelopeDuckDb() const noexcept { return duckDb; }

private:
    static constexpr float kSqrt2 = 1.41421356237f;

    using F4 = mixready_detail::F4;

    static float flushLane (float v) noexcept { return std::abs (v) > 1.0e-15f ? v : 0.0f; }   // also catches NaN

    /** 4-lane TPT state-variable filter (Simper), Butterworth damping k = sqrt2. */
    struct Svf4
    {
        F4 a1 {}, a2 {}, a3 {};
        F4 ic1 {}, ic2 {};

        void set (float hz, float sampleRate) noexcept
        {
            // below Nyquist with margin (see the header): a split and its compensating allpasses both pass
            // through here with the same hz, so they stay matched when the clamp engages
            const double fc = std::min ((double) hz, 0.45 * (double) sampleRate);
            const double g = std::tan (3.14159265358979323846 * fc / (double) sampleRate);
            const double k = 1.41421356237309505;
            const double d1 = 1.0 / (1.0 + g * (g + k));
            a1 = mixready_detail::splat ((float) d1);
            a2 = mixready_detail::splat ((float) (g * d1));
            a3 = mixready_detail::splat ((float) (g * g * d1));
        }
        void reset() noexcept { ic1 = ic2 = mixready_detail::splat (0.0f); }
        void flush() noexcept { for (int c = 0; c < 4; ++c) { ic1[c] = flushLane (ic1[c]); ic2[c] = flushLane (ic2[c]); } }
        /** Returns the 2nd-order Butterworth low-pass of x; bp receives the band-pass (v1). */
        inline F4 run (F4 x, F4& bp) noexcept
        {
            const F4 v3 = x - ic2;
            const F4 v1 = a1 * ic1 + a2 * v3;
            const F4 v2 = ic2 + a2 * ic1 + a3 * v3;
            ic1 = (v1 + v1) - ic1;
            ic2 = (v2 + v2) - ic2;
            bp = v1;
            return v2;
        }
    };

    /** LR4 split: lo = LP_bw(LP_bw(x)), hi = AP(x) - lo  with  AP = x - 2k bp1. */
    struct Split
    {
        Svf4 f1, f2;
        void set (float hz, float sampleRate) noexcept { f1.set (hz, sampleRate); f2.set (hz, sampleRate); }
        void reset() noexcept { f1.reset(); f2.reset(); }
        void flush() noexcept { f1.flush(); f2.flush(); }
        inline void run (F4 x, F4& lo, F4& hi) noexcept
        {
            F4 bp1, bp2;
            const F4 lp1 = f1.run (x, bp1);
            lo = f2.run (lp1, bp2);
            hi = (x - mixready_detail::splat (2.0f * kSqrt2) * bp1) - lo;
        }
    };

    /** 2nd-order allpass with the crossover's fc/Q (phase compensation): AP = x - 2k bp. */
    struct Ap
    {
        Svf4 f;
        void set (float hz, float sampleRate) noexcept { f.set (hz, sampleRate); }
        void reset() noexcept { f.reset(); }
        void flush() noexcept { f.flush(); }
        inline F4 run (F4 x) noexcept
        {
            F4 bp;
            f.run (x, bp);
            return x - mixready_detail::splat (2.0f * kSqrt2) * bp;
        }
    };

    float coeff (float seconds) const noexcept { return 1.0f - std::exp (-(float) K / (seconds * sr)); }

    void updateRelease() noexcept
    {
        if (! exactlyEqual (tgt.release, lastRelease)) { lastRelease = tgt.release; kRel = coeff (tgt.release); }
    }

    void processSpan (float* wL, float* wR, const float* dL, const float* dR, int n) noexcept
    {
        using mixready_detail::splat;
        F4 a[kNumBands], aRaw = accRaw;
        for (int b = 0; b < kNumBands; ++b) a[b] = acc[b];
        float g[kNumBands], gs[kNumBands];
        for (int b = 0; b < kNumBands; ++b) { g[b] = gain[b]; gs[b] = gainStep[b]; }

        for (int i = 0; i < n; ++i)
        {
            const F4 x = mixready_detail::make4 (wL[i], wR[i], dL[i], dR[i]);
            aRaw += x * x;

            F4 L, H, LL, band[kNumBands];
            root.run (x, L, H);
            L = apL6000.run (apL2500.run (L));
            s400.run (L, LL, band[2]);
            s150.run (LL, band[0], band[1]);
            band[2] = apB2.run (band[2]);
            H = apH400.run (apH150.run (H));
            F4 HH;
            s2500.run (H, band[3], HH);
            band[3] = apB3.run (band[3]);
            s6000.run (HH, band[4], band[5]);

            F4 out = splat (0.0f);
            for (int b = 0; b < kNumBands; ++b)
            {
                a[b] += band[b] * band[b];
                g[b] += gs[b];
                out += splat (g[b]) * band[b];
            }
            wL[i] = out[0];
            wR[i] = out[1];
        }

        accRaw = aRaw;
        for (int b = 0; b < kNumBands; ++b) { acc[b] = a[b]; gain[b] = g[b]; }
    }

    void controlTick() noexcept
    {
        const float norm = 0.5f / (float) K;   // mean over the block of (L^2 + R^2) / 2

        amountS   = smoothTo (amountS, tgt.amount);
        envelopeS = smoothTo (envelopeS, tgt.envelope);

        // ---- broadband dry envelope and its recent peak
        {
            const float ms = (accRaw[2] + accRaw[3]) * norm;     // lanes 2, 3 = dry L, R
            powB += (ms - powB) * kPowBroad;
            const float a = std::sqrt (std::max (powB, 0.0f));
            envB += (a - envB) * (a > envB ? kAtt : kRel);
            peakB = std::max (envB, peakB * peakDecay);
            float d = 0.0f;
            if (envelopeS > 0.0f && envB > 5.6e-4f)
            {
                const float rel = gainToDb (envB) - gainToDb (peakB);          // <= 0
                const float gate = clampf ((envB - 5.6e-4f) / (5.6e-3f - 5.6e-4f), 0.0f, 1.0f);   // -65..-45 dBFS
                d = envelopeS * 15.0f * smoothstep ((rel + 18.0f) * (1.0f / 12.0f)) * gate;
            }
            duckDb = d;
        }

        // ---- per band
        for (int b = 0; b < kNumBands; ++b)
        {
            const float msW = (acc[b][0] + acc[b][1]) * norm;
            const float msD = (acc[b][2] + acc[b][3]) * norm;
            powW[b] += (msW - powW[b]) * kPow[b];
            powD[b] += (msD - powD[b]) * kPow[b];
            const float aW = std::sqrt (std::max (powW[b], 0.0f)), aD = std::sqrt (std::max (powD[b], 0.0f));
            envW[b] += (aW - envW[b]) * (aW > envW[b] ? kAtt : kRel);
            envD[b] += (aD - envD[b]) * (aD > envD[b] ? kAtt : kRel);

            float red = 0.0f;
            if (amountS > 0.0f && envD[b] > 1.0e-4f)
            {
                const float deltaDb = 20.0f * std::log10 (envD[b] / std::max (envW[b], 1.0e-9f));
                const float gate = clampf ((envD[b] - 1.0e-4f) * (1.0f / 9.0e-4f), 0.0f, 1.0f);   // -80..-60 dBFS
                red = amountS * 12.0f * clampf ((deltaDb + 6.0f) * (1.0f / 12.0f), 0.0f, 1.0f) * gate;
            }
            reductionDb[b] = red;

            const float totalDb = red + duckDb;
            const float target = totalDb > 0.0f ? dbToGain (-totalDb) : 1.0f;
            const float prev = gainS[b];
            gainS1[b] += (target - gainS1[b]) * kGain;
            gainS[b]  += (gainS1[b] - gainS[b]) * kGain;
            if (std::abs (gainS1[b] - target) < 1.0e-7f && std::abs (gainS[b] - target) < 1.0e-7f) gainS1[b] = gainS[b] = target;
            gain[b] = prev;                                        // exact start of the next ramp
            gainStep[b] = (gainS[b] - prev) / (float) K;

            acc[b] = mixready_detail::splat (0.0f);
            powW[b] = flushTiny (powW[b]); powD[b] = flushTiny (powD[b]);
            envW[b] = flushTiny (envW[b]); envD[b] = flushTiny (envD[b]);
        }
        accRaw = mixready_detail::splat (0.0f);
        powB = flushTiny (powB); envB = flushTiny (envB); peakB = flushTiny (peakB);

        // Denormal guard for all filter states: over one control block (<= ~3 ms) no state can decay from
        // 1e-15 to below FLT_MIN (slowest-decaying pole radius here >= 0.55 per sample at 44.1 kHz).
        root.flush(); s400.flush(); s150.flush(); s2500.flush(); s6000.flush();
        apL2500.flush(); apL6000.flush(); apB2.flush(); apH150.flush(); apH400.flush(); apB3.flush();
    }

    float smoothTo (float v, float target) const noexcept
    {
        v += (target - v) * kParam;
        return std::abs (v - target) < 1.0e-6f ? target : v;
    }

    static float flushTiny (float v) noexcept { return (std::isfinite (v) && v > 1.0e-15f) ? v : 0.0f; }

    Params tgt;
    float sr = 48000.0f;
    int K = 32, counter = 32;
    bool prepared = false, snapNext = true;

    Split root, s400, s150, s2500, s6000;
    Ap apL2500, apL6000, apB2, apH150, apH400, apB3;

    float kPow[kNumBands] = {}, kPowBroad = 0, kAtt = 0, kRel = 0, kGain = 0, kParam = 0, peakDecay = 0;
    float lastRelease = -1.0f;

    F4 acc[kNumBands] {}, accRaw {};     // per-block sums of squares: lanes wetL, wetR, dryL, dryR
    float powW[kNumBands] = {}, powD[kNumBands] = {}, envW[kNumBands] = {}, envD[kNumBands] = {};
    float gain[kNumBands] = {}, gainS[kNumBands] = {}, gainS1[kNumBands] = {}, gainStep[kNumBands] = {};
    float reductionDb[kNumBands] = {};
    float powB = 0, envB = 0, peakB = 0, duckDb = 0;
    float amountS = 0, envelopeS = 0;
};
} // namespace charm
