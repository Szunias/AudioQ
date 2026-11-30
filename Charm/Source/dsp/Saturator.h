#pragma once

// CHARM Saturator: 4x oversampled analog-style drive with three continuous characters
// (tape -> tube -> fuzz), bias, an emphasis "tone" around the shaper, loudness-tracking auto gain
// and a latency-aligned parallel mix.
//
// Per channel (fs = host rate, everything between the up- and down-samplers runs at 4 fs):
//
//   x ─► P (tilt pre-emphasis) ─► 2x up ─► 2x up ─► shaper (ADAA) ─► tape HF loss ─► oversampled mix
//     ─► 2x down ─► 2x down ─► D = exact inverse of P ─► DC blocker ─► engage crossfade with x ─► out
//
// Design notes (details at each block):
//  * Oversampling: two cascaded polyphase half-band IIR stages (elliptic, two allpass branches), designed
//    in prepare(). Stage 1 (fs <-> 2 fs) is flat to 20 kHz with >= 100 dB stopband; stage 2 (2 fs <-> 4 fs)
//    is a wide-transition design with >= 100 dB stopband. Cascading up and down WITHOUT a nonlinearity in
//    between gives A0(z) A1(z) for each stage: a pure allpass (no ripple, no aliasing).
//  * The dry part of the mix is blended inside the oversampled domain, so it goes through exactly the same
//    filters (and the same P/D pair) as the wet part. Dry and wet are aligned in delay AND phase, so a parallel
//    blend never comb-filters, whatever the filters' group delay (about 5.6 samples at 48 kHz, see
//    getGroupDelaySamples()).
//  * Every shaper is a memoryless curve with a closed-form antiderivative, so first-order antiderivative
//    anti-aliasing (ADAA) runs on top of the 4x oversampling. The ADAA output is the average of the curve
//    over each sample interval. That box filter puts a sinc null at the oversampled rate, which takes
//    another 17..40 dB off the harmonics that would otherwise fold back into the audio band.
//  * drive == 0 (or mix == 0) switches the whole path off with a 20 ms crossfade, and the output is then
//    the input bit for bit. From drive 0 to 0.1 the curve fades in from linear, so the distortion starts
//    smoothly from zero rather than jumping in.
//  * Auto gain = model-predicted makeup + slow measured trim (see updateGain()).
//
// Real-time safety: prepare() does all the set-up work, and process() does no allocation, locking,
// I/O or exceptions. Denormals cannot build up: a -300 dBFS DC offset keeps every recursive state in the
// normal float range, and the few states that can decay to zero are flushed.

#include "Common.h"

namespace charm
{
namespace saturator_detail
{
constexpr double kPiD = 3.14159265358979323846;

// ------------------------------------------------------------------------------------------------
// Polyphase half-band IIR design (elliptic half-band lowpass realised as two allpass branches,
// Valenzuela & Constantinides 1983):
//
//     H(z) = 1/2 [ A0(z^2) + z^-1 A1(z^2) ],   Ai(z) = prod_k (a_k + z^-1) / (1 + a_k z^-1)
//
// The coefficients are sorted in ascending order. Even indices go to A0 and odd indices go to A1.
// tbw is the transition width as a fraction of the HIGH rate: the passband ends at (1/4 - tbw/2) fs
// and the stopband starts at (1/4 + tbw/2) fs.
// ------------------------------------------------------------------------------------------------

/** Elliptic selectivity k = tan^2(wp / 2) of the half-band (since ws = pi - wp), and its nome q.
    q comes from the standard series of the complementary modulus k' = sqrt(1 - k^2):
    e = (1 - sqrt k') / (2 (1 + sqrt k')),  q = e + 2 e^5 + 15 e^9 + 150 e^13. */
inline void halfbandNome (double tbw, double& k, double& q) noexcept
{
    k = std::tan ((1.0 - 2.0 * tbw) * kPiD * 0.25);
    k *= k;
    const double kp = std::pow (1.0 - k * k, 0.25);
    const double e = 0.5 * (1.0 - kp) / (1.0 + kp);
    const double e4 = e * e * e * e;
    q = e * (1.0 + e4 * (2.0 + e4 * (15.0 + 150.0 * e4)));
}

/** Stopband attenuation (dB) of the order n = 2N+1 design. The stopband power gain p satisfies
    p / (1 - p) = 4 q^(n/2). It matches the measured response to 0.1 dB. */
inline double halfbandAttenuationDb (int numCoefs, double tbw) noexcept
{
    double k = 0, q = 0;
    halfbandNome (tbw, k, q);
    const double a = 4.0 * std::pow (q, 0.5 * (double) (2 * numCoefs + 1));
    return -10.0 * std::log10 (a / (1.0 + a));
}

/** Allpass coefficients. The pole frequencies come from the Jacobi elliptic function
    w_i = sqrt(k) sn(2 i K / n, k), written as the ratio of two theta-function series in q:
        w_i = 2 q^(1/4) sum_m (-1)^m q^(m(m+1)) sin((2m+1) i pi / n)
              / (1 + 2 sum_{m>=1} (-1)^m q^(m^2) cos(2 m i pi / n)).
    The bilinear transform then maps them to the branch coefficient a_i = (1 - x) / (1 + x), with
    x = sqrt((1 - w^2 k)(1 - w^2 / k)) / (1 + w^2). */
inline void designHalfband (int numCoefs, double tbw, double* coefs) noexcept
{
    double k = 0, q = 0;
    halfbandNome (tbw, k, q);
    const int order = 2 * numCoefs + 1;
    for (int i = 1; i <= numCoefs; ++i)
    {
        double num = 0.0, den = 0.0;
        for (int m = 0; m < 16; ++m)   // q < 0.2 for any useful design: 16 terms are far below 1e-100
        {
            const double t = std::pow (q, (double) (m * (m + 1))) * std::sin ((double) ((2 * m + 1) * i) * kPiD / order);
            num += (m & 1) ? -t : t;
        }
        for (int m = 1; m < 16; ++m)
        {
            const double t = std::pow (q, (double) (m * m)) * std::cos ((double) (2 * m * i) * kPiD / order);
            den += (m & 1) ? -t : t;
        }
        const double ww = num * std::pow (q, 0.25) / (den + 0.5);
        const double w2 = ww * ww;
        const double x = std::sqrt ((1.0 - w2 * k) * (1.0 - w2 / k)) / (1.0 + w2);
        coefs[i - 1] = (1.0 - x) / (1.0 + x);
    }
}

/** Smallest EVEN coefficient count (equal branch lengths) reaching the attenuation. */
inline int halfbandCoefsFor (double attenuationDb, double tbw, int maxCoefs) noexcept
{
    int n = 2;
    while (n < maxCoefs && halfbandAttenuationDb (n, tbw) < attenuationDb) n += 2;
    return n;
}

/** Low-frequency group delay in HIGH-rate samples. In the passband H ~ A0(z^2), and a first-order
    allpass (a + z^-1)/(1 + a z^-1) has DC group delay (1 - a)/(1 + a) samples. */
inline double halfbandGroupDelay (const double* coefs, int numCoefs) noexcept
{
    double gd = 0.0;
    for (int i = 0; i < numCoefs; i += 2) gd += (1.0 - coefs[i]) / (1.0 + coefs[i]);
    return 2.0 * gd;
}

/** Four-lane polyphase allpass cascade. The lanes are {ch0 branch A0, ch0 branch A1, ch1 A0, ch1 A1},
    so one call runs both branches of both channels, and the fixed 4-wide inner loop vectorises.
      Upsampler   : lanes {x, x, y, y}                -> {x[2m], x[2m+1], y[2m], y[2m+1]}
      Downsampler : lanes {x[2m+1], x[2m], y[2m+1], y[2m]} -> out = (lane0 + lane1) / 2 per channel
    Decimating at the odd phase means each output depends only on the current input pair, and it is
    why up -> down collapses to A0(z) A1(z). */
struct Polyphase4
{
    static constexpr int kMaxSections = 4;     // per branch (8 coefficients)
    int sections = 0;
    float c[kMaxSections][4] {};
    float z[kMaxSections + 1][4] {};           // z[j] = previous input of section j (= output of j-1)

    void setCoefs (const double* coefs, int numCoefs) noexcept
    {
        sections = std::min (numCoefs / 2, kMaxSections);
        for (int j = 0; j < sections; ++j)
        {
            c[j][0] = c[j][2] = (float) coefs[2 * j];
            c[j][1] = c[j][3] = (float) coefs[2 * j + 1];
        }
        reset();
    }
    void reset() noexcept
    {
        for (auto& row : z) for (auto& s : row) s = 0.0f;
    }
    /** In place. Each section is y[n] = a (x[n] - y[n-1]) + x[n-1], i.e. (a + z^-1) / (1 + a z^-1). */
    void process (float* v) noexcept
    {
        for (int j = 0; j < sections; ++j)
            for (int l = 0; l < 4; ++l)
            {
                const float y = c[j][l] * (v[l] - z[j + 1][l]) + z[j][l];
                z[j][l] = v[l];
                v[l] = y;
            }
        for (int l = 0; l < 4; ++l) z[sections][l] = v[l];
    }
};

// ------------------------------------------------------------------------------------------------
// Shaper curves
// ------------------------------------------------------------------------------------------------

/** "Softened tanh": f(v) = v / sqrt(1 + c^2 v^2) with c^2 = 2/3. Its Taylor series v - v^3/3 + ...
    matches tanh for small signals (same onset of the 3rd harmonic), but it approaches its ceiling
    (1/c = 1.22) much more gradually, like tape: no hard wall even at extreme drive. f'(v) = s^-3, and the
    antiderivative is s / c^2 with s = sqrt(1 + c^2 v^2). So the ADAA average is
        (F(v1) - F(v0)) / (v1 - v0) = (v0 + v1) / (s0 + s1)
    exactly. That form never cancels catastrophically, so ADAA needs no ill-conditioned branch here. */
constexpr float kSoftC2 = 2.0f / 3.0f;
inline float softS (float v) noexcept       { return std::sqrt (1.0f + kSoftC2 * v * v); }
inline float softF (float v) noexcept       { return v / softS (v); }
inline float softSlope (float v) noexcept   { const float s = softS (v); return 1.0f / (s * s * s); }

/** One side of the fuzz clipper: a polynomial knee of order p = 6 that leaves zero at slope 1 and reaches
    the ceiling t at x = 2w (2w = 4t/3). Its slope is 1 - h(q) with h = 7 q^6 - 6 q^7 and q = x / 2w: an
    S-shaped step that stays flat at q = 0 and at q = 1. So the curve
        y = 2w (q - q^7 + 3/4 q^8)
    is almost perfectly linear at first (deviation ~ x^7, which keeps the THD continuous and rising from
    zero, with no dead zone). The whole bend sits just below the ceiling, which is why it sounds and
    behaves as a hard clipper, and it joins the flat top with a continuous slope AND curvature (C2), which
    keeps aliasing in check. Antiderivative: K = (2w)^2 (q^2/2 - q^8/8 + q^9/12). Evaluated in double,
    because the ADAA difference quotient (K(x1) - K(x0)) / (x1 - x0) cancels badly in float when the
    input is large. */
struct KneeSide
{
    double t = 1.0, w2 = 4.0 / 3.0, kTop = 0.0;

    void set (double ceiling) noexcept
    {
        t = ceiling;
        w2 = ceiling * 4.0 / 3.0;
        kTop = w2 * w2 * (0.5 - 0.125 + 1.0 / 12.0);
    }
    double f (double x) const noexcept                    // x >= 0
    {
        if (x >= w2) return t;
        const double q = x / w2, q2 = q * q, q6 = q2 * q2 * q2;
        return w2 * q * (1.0 - q6 * (1.0 - 0.75 * q));
    }
    double anti (double x) const noexcept                 // antiderivative, K(0) = 0
    {
        if (x >= w2) return kTop + t * (x - w2);
        const double q = x / w2, q2 = q * q, q6 = q2 * q2 * q2;
        return w2 * w2 * q2 * (0.5 - q6 * (0.125 - q / 12.0));
    }
    double slope (double x) const noexcept
    {
        if (x >= w2) return 0.0;
        const double q = x / w2, q2 = q * q, q6 = q2 * q2 * q2;
        return 1.0 - q6 * (7.0 - 6.0 * q);
    }
};

/** Asymmetric hard-knee clipper. The positive side clips earlier than the negative side, which adds even
    harmonics to the dense odd series of a near-square wave. */
struct FuzzCurve
{
    KneeSide pos, neg;
    FuzzCurve() noexcept { pos.set (0.9); neg.set (1.2); }

    double f (double x) const noexcept     { return x >= 0.0 ? pos.f (x) : -neg.f (-x); }
    double anti (double x) const noexcept  { return x >= 0.0 ? pos.anti (x) : neg.anti (-x); }
    double slope (double x) const noexcept { return x >= 0.0 ? pos.slope (x) : neg.slope (-x); }
    /** First-order ADAA: mean of f over [x0, x1]. Falls back to the midpoint when the interval collapses. */
    double adaa (double x0, double x1) const noexcept
    {
        const double d = x1 - x0;
        if (std::abs (d) < 1.0e-6) return f (0.5 * (x0 + x1));
        return (anti (x1) - anti (x0)) / d;
    }
};
} // namespace saturator_detail

// ====================================================================================================

class Saturator
{
public:
    struct Params
    {
        float drive = 0;      // 0..1  -> 0..+30 dB pre-gain (perceptual curve)
        float character = 0;  // 0..2 continuous: 0 tape (soft, odd-heavy, gentle HF loss),
                              //  1 tube (asymmetric, even harmonics), 2 fuzz (hard, dense)
        float bias = 0;       // -1..1 asymmetry offset (DC removed afterwards)
        float tone = 0;       // -1..1 dark..bright (pre/de-emphasis tilt around the shaper)
        float mix = 1;        // 0..1 parallel blend (latency-aligned)
    };

    /** Pre-gain in dB for a drive value: 30 d (0.6 + 0.4 d). It is nearly linear in dB, with a little
        more resolution at the bottom: 0.25 -> 5.3 dB, 0.5 -> 12 dB, 0.75 -> 20 dB, 1 -> 30 dB. */
    static float driveToDb (float drive) noexcept
    {
        drive = clampf (drive, 0.0f, 1.0f);
        return 30.0f * drive * (0.6f + 0.4f * drive);
    }

    void prepare (double sampleRate, int maxBlockSize)
    {
        (void) maxBlockSize;   // processing is chunked internally (kChunk), so no block-sized buffers
        sr = (float) std::max (8000.0, sampleRate);
        const float osr = 4.0f * sr;

        // Stage 1: flat to 20 kHz where possible (44.1k: 20.0 kHz, 48k: 20.0 kHz), wider above 80 kHz.
        // Stage 2: images of the 2x signal sit above 1.5 fs, so a very wide transition is enough.
        double c1[8], c2[8];
        const double tbw1 = clampf ((float) (2.0 * (0.25 - 20000.0 / (2.0 * sr))), 0.04f, 0.22f);
        const int n1 = saturator_detail::halfbandCoefsFor (100.0, tbw1, 8);
        const int n2 = saturator_detail::halfbandCoefsFor (100.0, 0.22, 8);
        saturator_detail::designHalfband (n1, tbw1, c1);
        saturator_detail::designHalfband (n2, 0.22, c2);
        up1.setCoefs (c1, n1);  down1.setCoefs (c1, n1);
        up2.setCoefs (c2, n2);  down2.setCoefs (c2, n2);
        stopbandDb = (float) std::min (saturator_detail::halfbandAttenuationDb (n1, tbw1),
                                       saturator_detail::halfbandAttenuationDb (n2, 0.22));
        // Up + down per stage (2x and 4x). Odd-phase decimation takes one high-rate sample off each stage
        // (-0.5 - 0.25). ADAA adds half an oversampled sample (+0.125) and the HF compensation FIR one (+0.25).
        groupDelay = (float) (saturator_detail::halfbandGroupDelay (c1, n1)
                              + 0.5 * saturator_detail::halfbandGroupDelay (c2, n2) - 0.375);

        aTilt = std::exp (-kTwoPi * kTiltHz / sr);
        cTilt = 1.0f - aTilt;
        cTapeHf = 1.0f - std::exp (-kTwoPi * kTapeHfHz / osr);
        cMemory = 1.0f - std::exp (-kTwoPi * kMemoryHz / sr);
        engageStep = 1.0f / (kEngageSeconds * sr);
        for (auto& ch : chans) ch.dc.r = std::exp (-kTwoPi * kDcHz / sr);

        for (int j = 0; j < kModelPoints; ++j)
            modelSin[j] = std::sin (kTwoPi * ((float) j + 0.5f) / (float) kModelPoints);

        tubeOff = saturator_detail::softF (kTubeBias);
        tubeSlopeInv = 1.0f / saturator_detail::softSlope (kTubeBias);
        prepared = true;
        reset();
    }

    void reset()
    {
        sDrive = target.drive; sChar = target.character; sBias = target.bias;
        sTone = target.tone; sMix = target.mix;
        resetProcessingState (kBiasRange * sBias);
        engagePos = wantsEngage() ? 1.0f : 0.0f;
        ePreFast = eInSlow = eOutSlow = 0.0f;
        lvlPreDb = -18.0f; levelInit = false;
        trimDb = 0.0f;
        snapPending = true;
        computeDerived (rampEnd);
        updateGain (rampEnd);
        for (int i = 0; i < kNumRamps; ++i) { rampCur[i] = rampEnd[i]; rampStep[i] = 0.0f; }
        flagT = flagB = flagF = false;
    }

    /** Stores the new targets. Smoothing happens in process(). The first call after reset() is applied
        at once (no glide from the defaults). */
    void setParams (const Params& p) noexcept
    {
        target.drive = clampf (p.drive, 0.0f, 1.0f);
        target.character = clampf (p.character, 0.0f, 2.0f);
        target.bias = clampf (p.bias, -1.0f, 1.0f);
        target.tone = clampf (p.tone, -1.0f, 1.0f);
        target.mix = clampf (p.mix, 0.0f, 1.0f);
    }

    /** In place. right may be nullptr (or equal to left) for mono. */
    void process (float* left, float* right, int numSamples) noexcept
    {
        if (! prepared || left == nullptr || numSamples <= 0) return;
        const bool stereo = right != nullptr && right != left;

        if (snapPending)
        {
            snapPending = false;
            sDrive = target.drive; sChar = target.character; sBias = target.bias;
            sTone = target.tone; sMix = target.mix;
            engagePos = wantsEngage() ? 1.0f : 0.0f;
            resetProcessingState (kBiasRange * sBias);
            computeDerived (rampEnd);
            updateGain (rampEnd);
            for (int i = 0; i < kNumRamps; ++i) rampCur[i] = rampEnd[i];
        }

        for (int pos = 0; pos < numSamples;)
        {
            const int len = std::min (kChunk, numSamples - pos);
            processChunk (left + pos, stereo ? right + pos : nullptr, len);
            pos += len;
        }
    }

    // ---- informational ----
    /** Low-frequency group delay (samples at the host rate) of the engaged path. The mix needs no
        compensation for it because dry and wet share the path. The engine reports zero latency: at
        drive 0 the path is bypassed. */
    float getGroupDelaySamples() const noexcept { return groupDelay; }
    /** Worst stopband attenuation of the two half-band stages (dB). */
    float getStopbandDb() const noexcept { return stopbandDb; }
    /** Current wet makeup gain (prediction x trim) in dB. */
    float getMakeupDb() const noexcept { return gainToDb (rampEnd[kGain]); }
    float getTrimDb() const noexcept { return trimDb; }
    bool isEngaged() const noexcept { return engagePos > 0.0f; }

private:
    // ---- constants (tuned by ear and by the tests) ----
    static constexpr int kChunk = 32;            // control-rate period (samples)
    static constexpr int kModelPoints = 16;      // phases of the AGC model sine
    static constexpr float kAntiDenormal = 1.0e-15f;
    static constexpr float kTiltHz = 700.0f;     // tone pivot
    static constexpr float kTiltDb = 6.0f;       // emphasis per tone unit at each end of the tilt
    static constexpr float kTapeTone = -0.4f;    // tape adds HF pre-emphasis (HF saturates first)
    static constexpr float kTapeHfHz = 9000.0f;  // tape gentle HF loss (one-pole blend)
    static constexpr float kTapeHfAmount = 0.35f;
    static constexpr float kMemoryHz = 250.0f;   // tape "memory" low-pass
    static constexpr float kMemoryAmount = -0.25f; // < 0: remanence-like (the field lags the drive)
    static constexpr float kTubeBias = 0.45f;    // tube operating point on the soft curve
    static constexpr float kBiasRange = 0.5f;    // user bias -> offset in shaper units
    static constexpr float kFuzzGain = 2.0f;     // fuzz runs 6 dB hotter at the same drive
    static constexpr float kEngageSeconds = 0.02f;
    static constexpr float kDcHz = 3.0f;         // -0.1 dB at 20 Hz, DC settles with tau = 53 ms
    static constexpr float kSilence = 1.0e-7f;   // -70 dBFS mean square: freeze level tracking below this
    static constexpr float kTrimRangeDb = 6.0f;

    enum Ramp { kG, kInvG, kK, kWT, kWB, kWF, kB, kOff, kSlopeInv, kOffT, kSlopeInvT,
                kMix, kGain, kGH, kDL, kInvDen, kHTape, kNumRamps };

    struct Chan
    {
        float lpP = 0, lpD = 0, lpH = 0;          // tilt pre/de-emphasis and tape HF one-pole states
        float fir1 = 0, fir2 = 0;                 // HF compensation FIR history (oversampled)
        float uPrev = 0;                          // previous oversampled shaper input (u domain)
        float vtPrev = 0, stPrev = 1;             // tape ADAA state (input, sqrt term)
        float vbPrev = 0, sbPrev = 1;             // tube ADAA state
        double wPrev = 0;                         // fuzz ADAA state
        float m = 0, mPrev = 0;                   // tape memory (base rate; interpolated at 4x)
        DcBlocker dc;
    };

    // ------------------------------------------------------------------------------------------
    bool wantsEngage() const noexcept
    {
        return (target.drive > 1.0e-5f || sDrive > 1.0e-3f) && (target.mix > 1.0e-5f || sMix > 1.0e-3f);
    }

    /** Clears all filter / shaper states. The ADAA "previous input" states are primed to the silent
        operating point u = b, so a non-zero bias does not produce a start-up step. */
    void resetProcessingState (float b) noexcept
    {
        up1.reset(); up2.reset(); down2.reset(); down1.reset();
        for (auto& ch : chans)
        {
            const float r = ch.dc.r;
            ch = Chan();
            ch.dc.r = r;
            ch.uPrev = ch.vtPrev = b;
            ch.stPrev = saturator_detail::softS (b);
            ch.vbPrev = b + kTubeBias;
            ch.sbPrev = saturator_detail::softS (ch.vbPrev);
            ch.wPrev = (double) (kFuzzGain * b - b);
        }
    }

    static float chunkCoef (float seconds, float rate, int len) noexcept
    {
        return 1.0f - std::exp (-(float) len / (seconds * rate));
    }

    /** Derived control values from the smoothed parameters (all but kGain). */
    void computeDerived (float* d) const noexcept
    {
        using namespace saturator_detail;
        const float drive = sDrive;
        const float G = dbToGain (driveToDb (drive));
        d[kG] = G;
        d[kInvG] = 1.0f / G;
        d[kK] = smoothstep (drive * 10.0f);               // curve fades in from linear over drive 0..0.1

        // Linear crossfade between neighbouring shapers. They are all driven by the same signal and so
        // strongly correlated, which means a linear (not equal-power) blend keeps the level steady.
        const float c = sChar;
        const float wT = std::max (0.0f, 1.0f - c), wF = std::max (0.0f, c - 1.0f);
        d[kWT] = wT; d[kWF] = wF; d[kWB] = 1.0f - wT - wF;

        const float b = kBiasRange * sBias;
        d[kB] = b;
        // Each curve is normalised at its operating point u = b: subtract its value there (so silence
        // stays silent) and divide by its slope there (unity small-signal gain).
        const float offT = softF (b), slT = softSlope (b);
        const float offB = (softF (b + kTubeBias) - tubeOff) * tubeSlopeInv;
        const float slB = softSlope (b + kTubeBias) * tubeSlopeInv;
        const float offF = 0.5f * (float) fuzz.f ((double) b);     // fuzz sees w = kFuzzGain u - b
        const float slF = (float) fuzz.slope ((double) b);
        d[kOff] = wT * offT + d[kWB] * offB + wF * offF;
        d[kSlopeInv] = 1.0f / std::max (0.2f, wT * slT + d[kWB] * slB + wF * slF);
        d[kOffT] = offT;
        d[kSlopeInvT] = 1.0f / slT;

        d[kMix] = sMix;

        // Tone: first-order tilt about 700 Hz, T = gH + (gL - gH) LP. Bright (tone > 0) boosts the LOWS
        // into the shaper, and D boosts the highs back afterwards. The bass then saturates harder and
        // its harmonics land in the boosted top, which makes the distortion brighter and edgier. Dark
        // does the opposite (tape-like HF compression and smooth harmonics). P and D cancel exactly on
        // the linear part, so the tone colours the distortion and leaves the clean signal alone.
        const float toneEff = sTone + kTapeTone * wT;
        const float gL = dbToGain (kTiltDb * toneEff), gH = dbToGain (-kTiltDb * toneEff);
        d[kGH] = gH;
        d[kDL] = gL - gH;
        d[kInvDen] = 1.0f / (gH * aTilt + gL * cTilt);    // denominator of the exact inverse
        d[kHTape] = kTapeHfAmount * wT * d[kK];
    }

    /** Static curve (no ADAA, no memory) in signal units, for the gain model. */
    float modelCurve (float lin, const float* d) const noexcept
    {
        using namespace saturator_detail;
        const float b = d[kB], u = lin + b;
        float y = 0.0f;
        if (d[kWT] > 0.0f) y += d[kWT] * softF (u);
        if (d[kWB] > 0.0f) y += d[kWB] * (softF (u + kTubeBias) - tubeOff) * tubeSlopeInv;
        if (d[kWF] > 0.0f) y += d[kWF] * 0.5f * (float) fuzz.f ((double) (kFuzzGain * u - b));
        const float yn = (y - d[kOff]) * d[kSlopeInv];
        return (lin + d[kK] * (yn - lin)) * d[kInvG];
    }

    /** Auto gain = prediction x trim.
        Prediction: evaluate the current static curve on a sine whose RMS is the slow (300 ms, dB-domain)
        RMS of the pre-emphasised input, which is the signal the shaper actually sees. The makeup that
        restores that RMS (DC removed, as the DC blocker will do) follows drive, character, bias and tone
        changes with no lag, so automation never pumps.
        Trim: an integrator on the measured 300 ms RMS of input vs. output corrects whatever the sine
        model misses (crest factor, emphasis, memory, HF loss), clamped to +-6 dB and frozen in silence. */
    void updateGain (float* d) const noexcept
    {
        const float r = dbToGain (lvlPreDb);
        const float A = 1.41421356f * r;
        double s1 = 0.0, s2 = 0.0;
        for (int j = 0; j < kModelPoints; ++j)
        {
            const double o = (double) modelCurve (d[kG] * A * modelSin[j], d);
            s1 += o; s2 += o * o;
        }
        const double mean = s1 / kModelPoints;
        const double var = std::max (0.0, s2 / kModelPoints - mean * mean);
        float predDb = 0.0f;
        if (var > 1.0e-24) predDb = clampf (gainToDb ((float) ((double) r / std::sqrt (var))), -12.0f, 36.0f);
        d[kGain] = dbToGain (clampf (predDb + trimDb, -18.0f, 36.0f));
    }

    void processChunk (float* left, float* right, int len) noexcept
    {
        // ---- parameter smoothing (one-pole per parameter, evaluated at the chunk end) ----
        sDrive += (target.drive - sDrive) * chunkCoef (0.03f, sr, len);
        sChar  += (target.character - sChar) * chunkCoef (0.05f, sr, len);
        sBias  += (target.bias - sBias) * chunkCoef (0.03f, sr, len);
        sTone  += (target.tone - sTone) * chunkCoef (0.03f, sr, len);
        sMix   += (target.mix - sMix) * chunkCoef (0.02f, sr, len);

        const bool on = wantsEngage();
        if (on && engagePos <= 0.0f)
        {
            // (Re)start from clean states. Their start-up transient is hidden: the crossfade weight is
            // still ~0 while it rings out.
            resetProcessingState (kBiasRange * sBias);
            trimDb = 0.0f;
            eOutSlow = eInSlow;
            flagT = flagB = flagF = false;
        }

        float d[kNumRamps];
        computeDerived (d);
        updateGain (d);
        const float invLen = 1.0f / (float) len;
        for (int i = 0; i < kNumRamps; ++i)
        {
            rampCur[i] = rampEnd[i];
            rampStep[i] = (d[i] - rampEnd[i]) * invLen;
            rampEnd[i] = d[i];
        }

        if (! on && engagePos <= 0.0f)
        {
            // Fully bypassed: output == input. Keep tracking the input level so the auto gain is
            // ready when the drive comes back.
            double e = 0.0;
            for (int n = 0; n < len; ++n)
            {
                e += (double) left[n] * left[n];
                if (right != nullptr) e += (double) right[n] * right[n];
            }
            const float ms = (float) (e * invLen / (right != nullptr ? 2.0 : 1.0));
            trackLevels (ms, ms, ms, len, false);
            return;
        }

        // ---- shaper activity for this chunk (re-prime the ADAA states of a curve that comes back) ----
        const bool useT = std::max (rampCur[kWT], d[kWT]) > 0.0f;
        const bool useB = std::max (rampCur[kWB], d[kWB]) > 0.0f;
        const bool useF = std::max (rampCur[kWF], d[kWF]) > 0.0f;
        for (auto& ch : chans)
        {
            if (useT && ! flagT) { ch.m = ch.mPrev = 0.0f; ch.vtPrev = ch.uPrev; ch.stPrev = saturator_detail::softS (ch.vtPrev); }
            if (useB && ! flagB) { ch.vbPrev = ch.uPrev + kTubeBias; ch.sbPrev = saturator_detail::softS (ch.vbPrev); }
            if (useF && ! flagF) { ch.wPrev = (double) (kFuzzGain * ch.uPrev - rampCur[kB]); }
        }
        flagT = useT; flagB = useB; flagF = useF;

        const float dir = on ? engageStep : -engageStep;
        const bool fullyOn = on && engagePos >= 1.0f;
        double eIn = 0.0, ePre = 0.0, eOut = 0.0;

        for (int n = 0; n < len; ++n)
        {
            for (int i = 0; i < kNumRamps; ++i) rampCur[i] += rampStep[i];
            engagePos = clampf (engagePos + dir, 0.0f, 1.0f);
            const float eng = smoothstep (engagePos);

            const float xL = left[n];
            const float xR = right != nullptr ? right[n] : xL;

            // ---- pre-emphasis P (base rate): e = gH x + (gL - gH) LP(x) ----
            const float gH = rampCur[kGH], dL = rampCur[kDL];
            Chan& cl = chans[0];
            Chan& cr = chans[1];
            const float inL = xL + kAntiDenormal, inR = xR + kAntiDenormal;
            cl.lpP += cTilt * (inL - cl.lpP);
            cr.lpP += cTilt * (inR - cr.lpP);
            const float eL = gH * inL + dL * cl.lpP;
            const float eR = gH * inR + dL * cr.lpP;

            // ---- 4x up: stage 1 gives two 2x samples per channel, stage 2 four 4x samples ----
            float v[4] = { eL, eL, eR, eR };
            up1.process (v);
            float qa[4] = { v[0], v[0], v[2], v[2] };
            float qb[4] = { v[1], v[1], v[3], v[3] };
            up2.process (qa);
            up2.process (qb);
            float osL[4] = { qa[0], qa[1], qb[0], qb[1] };
            float osR[4] = { qa[2], qa[3], qb[2], qb[3] };

            shape4 (cl, osL, useT, useB, useF);
            shape4 (cr, osR, useT, useB, useF);

            // ---- 4x down (odd-phase decimation: newer sample -> branch A0) ----
            float da[4] = { osL[1], osL[0], osR[1], osR[0] };
            float db[4] = { osL[3], osL[2], osR[3], osR[2] };
            down2.process (da);
            down2.process (db);
            float dc[4] = { 0.5f * (db[0] + db[1]), 0.5f * (da[0] + da[1]),
                            0.5f * (db[2] + db[3]), 0.5f * (da[2] + da[3]) };
            down1.process (dc);
            const float wL = 0.5f * (dc[0] + dc[1]);
            const float wR = 0.5f * (dc[2] + dc[3]);

            // ---- de-emphasis D = 1/P, solved sample by sample from e = gH x + dL ((1-a) x + a lp[n-1]) ----
            const float invDen = rampCur[kInvDen];
            const float xdL = (wL - dL * aTilt * cl.lpD) * invDen;
            const float xdR = (wR - dL * aTilt * cr.lpD) * invDen;
            cl.lpD = cTilt * xdL + aTilt * cl.lpD;
            cr.lpD = cTilt * xdR + aTilt * cr.lpD;
            const float yL = cl.dc.process (xdL);
            const float yR = cr.dc.process (xdR);

            eIn += (double) xL * xL + (double) xR * xR;
            ePre += (double) eL * eL + (double) eR * eR;
            eOut += (double) yL * yL + (double) yR * yR;

            left[n] = xL + eng * (yL - xL);
            if (right != nullptr) right[n] = xR + eng * (yR - xR);
        }

        for (int i = 0; i < kNumRamps; ++i) rampCur[i] = rampEnd[i];

        if (! std::isfinite (eOut) || ! std::isfinite (ePre))
        {
            // Non-finite input reached the filters: recover instead of staying NaN forever.
            resetProcessingState (rampEnd[kB]);
            flagT = flagB = flagF = false;
            return;
        }
        const double norm = 0.5 * invLen;
        trackLevels ((float) (eIn * norm), (float) (ePre * norm), (float) (eOut * norm), len, fullyOn);
    }

    /** Shapes one base-rate sample worth of 4 oversampled values in place, then does the oversampled-domain
        mix and level normalisation. Works in the "u domain", u = G e + b (shaper units). */
    void shape4 (Chan& ch, float* v, bool useT, bool useB, bool useF) noexcept
    {
        using namespace saturator_detail;
        const float G = rampCur[kG], invG = rampCur[kInvG], k = rampCur[kK], b = rampCur[kB];
        const float wT = rampCur[kWT], wB = rampCur[kWB], wF = rampCur[kWF];
        const float off = rampCur[kOff], slopeInv = rampCur[kSlopeInv];
        const float mix = rampCur[kMix], gain = rampCur[kGain], hT = rampCur[kHTape];
        const float m0 = ch.mPrev, dm = 0.25f * (ch.m - ch.mPrev);
        float ytLast = 0.0f, vtMidLast = 0.0f;

        for (int i = 0; i < 4; ++i)
        {
            // ADAA returns the mean over one oversampled interval, and so does the aligned linear part.
            // For the linear part that is the 2-tap average (1 + z^-1)/2, |H| = cos(w/2): -0.47 dB at
            // 20 kHz (fs 48k). The symmetric FIR [-1/8, 5/4, -1/8] gives 1 + (1 - cos w)/4 ~ 1 + w^2/8,
            // the series of 1/cos(w/2). Together they stay flat within 0.04 dB up to 20 kHz.
            const float e = 1.25f * ch.fir1 - 0.125f * (v[i] + ch.fir2);
            ch.fir2 = ch.fir1; ch.fir1 = v[i];
            const float u = G * e + b;
            const float lin = 0.5f * (u + ch.uPrev) - b;   // half-sample aligned with the ADAA output
            float y = 0.0f;
            if (useT)
            {
                const float vt = u + kMemoryAmount * (m0 + dm * (float) (i + 1));
                const float st = softS (vt);
                const float yt = (vt + ch.vtPrev) / (st + ch.stPrev);
                vtMidLast = 0.5f * (vt + ch.vtPrev);
                ytLast = yt;
                ch.vtPrev = vt; ch.stPrev = st;
                y += wT * yt;
            }
            if (useB)
            {
                const float vb = u + kTubeBias;
                const float sb = softS (vb);
                y += wB * ((vb + ch.vbPrev) / (sb + ch.sbPrev) - tubeOff) * tubeSlopeInv;
                ch.vbPrev = vb; ch.sbPrev = sb;
            }
            if (useF)
            {
                const double w = (double) (kFuzzGain * u - b);
                y += wF * 0.5f * (float) fuzz.adaa (ch.wPrev, w);
                ch.wPrev = w;
            }
            ch.uPrev = u;

            const float yn = (y - off) * slopeInv;
            float wet = lin + k * (yn - lin);
            ch.lpH += cTapeHf * (wet - ch.lpH);           // tape: gentle HF loss (blend with a 9 kHz LP)
            wet += hT * (ch.lpH - wet);
            v[i] = (lin + mix * (gain * wet - lin)) * invG; // dry/wet blend, both through the same filters
        }

        // ---- tape memory: low-passed, soft-limited saturation error fed back into the tape input ----
        // e = (normalised tape output) - (its linear part). It is zero while the curve is linear, so the
        // clean signal is untouched. Under saturation it acts like remanence: recent large excursions
        // bend the operating point slightly. The result is level-dependent low-mid thickening and the
        // phase lag of a hysteresis loop.
        ch.mPrev = ch.m;
        if (useT)
        {
            const float err = (ytLast - rampCur[kOffT]) * rampCur[kSlopeInvT] - (vtMidLast - b);
            const float el = err / (1.0f + std::abs (err));
            ch.m += cMemory * (el - ch.m);
            if (std::abs (ch.m) < 1.0e-20f) ch.m = 0.0f;
        }
    }

    /** Level envelopes for the auto gain (stereo-linked mean squares of input, pre-emphasised input and output). */
    void trackLevels (float msIn, float msPre, float msOut, int len, bool fullyOn) noexcept
    {
        const float cSlow = chunkCoef (0.3f, sr, len);
        if (! levelInit && msPre > kSilence)
        {
            // first audible signal after reset: start the slow trackers from it instead of from nothing
            levelInit = true;
            ePreFast = msPre;
            lvlPreDb = 10.0f * std::log10 (msPre);
        }
        ePreFast = sanitize (ePreFast + (msPre - ePreFast) * chunkCoef (0.05f, sr, len));
        eInSlow = sanitize (eInSlow + (msIn - eInSlow) * cSlow);
        eOutSlow = fullyOn ? sanitize (eOutSlow + (msOut - eOutSlow) * cSlow) : eInSlow;

        if (ePreFast > kSilence && eInSlow > kSilence)
        {
            lvlPreDb += (10.0f * std::log10 (ePreFast) - lvlPreDb) * cSlow;   // 300 ms, in dB
            if (fullyOn && eOutSlow > 1.0e-12f)
            {
                const float errDb = 10.0f * std::log10 (eInSlow / eOutSlow);
                trimDb = clampf (trimDb + errDb * chunkCoef (1.0f, sr, len), -kTrimRangeDb, kTrimRangeDb);
            }
        }
    }

    // ---- state ----
    float sr = 48000.0f;
    bool prepared = false, snapPending = true;
    saturator_detail::Polyphase4 up1, up2, down2, down1;
    saturator_detail::FuzzCurve fuzz;
    float groupDelay = 0.0f, stopbandDb = 0.0f;
    float aTilt = 0.9f, cTilt = 0.1f, cTapeHf = 0.25f, cMemory = 0.03f, engageStep = 0.001f;
    float tubeOff = 0.0f, tubeSlopeInv = 1.0f;
    float modelSin[kModelPoints] {};

    Params target;
    float sDrive = 0, sChar = 0, sBias = 0, sTone = 0, sMix = 1;
    float rampCur[kNumRamps] {}, rampStep[kNumRamps] {}, rampEnd[kNumRamps] {};
    bool flagT = false, flagB = false, flagF = false;
    float engagePos = 0.0f;

    float ePreFast = 0.0f, eInSlow = 0.0f, eOutSlow = 0.0f, lvlPreDb = -18.0f, trimDb = 0.0f;
    bool levelInit = false;

    Chan chans[2];
};
} // namespace charm
