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

#if defined (__SSE2__) || defined (_M_X64) || defined (_M_AMD64) || (defined (_M_IX86_FP) && _M_IX86_FP >= 2)
 #include <emmintrin.h>
 #define CHARM_SAT_SSE 1
#elif defined (__aarch64__) || defined (_M_ARM64)
 #include <arm_neon.h>
 #define CHARM_SAT_NEON 1
#endif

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
        switch (sections)
        {
            case 4:  run<4> (v); break;
            case 3:  run<3> (v); break;
            case 2:  run<2> (v); break;
            default: run<1> (v); break;
        }
    }

private:
    template <int S> void run (float* v) noexcept   // fixed trip count: fully unrolled, 4-wide SIMD
    {
        for (int j = 0; j < S; ++j)
            for (int l = 0; l < 4; ++l)
            {
                const float y = c[j][l] * (v[l] - z[j + 1][l]) + z[j][l];
                z[j][l] = v[l];
                v[l] = y;
            }
        for (int l = 0; l < 4; ++l) z[S][l] = v[l];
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

/** In-place sqrt of 4 floats, packed when the target has SIMD. A plain std::sqrt loop does not vectorise
    under the default math-errno semantics of GCC / Clang, and these sqrts are the shaper's main cost. */
inline void sqrt4 (float* x) noexcept
{
#if defined (CHARM_SAT_SSE)
    _mm_storeu_ps (x, _mm_sqrt_ps (_mm_loadu_ps (x)));
#elif defined (CHARM_SAT_NEON)
    vst1q_f32 (x, vsqrtq_f32 (vld1q_f32 (x)));
#else
    for (int i = 0; i < 4; ++i) x[i] = std::sqrt (x[i]);
#endif
}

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
    /** First-order ADAA: mean of f over [x0, x1]. If both ends lie on the same flat top the mean is that
        ceiling, which is exact and skips the division (the common case in deep clipping). Falls back to
        the midpoint when the interval collapses. */
    double adaa (double x0, double x1) const noexcept
    {
        if (x0 >= pos.w2 && x1 >= pos.w2) return pos.t;
        if (x0 <= -neg.w2 && x1 <= -neg.w2) return -neg.t;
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
        (void) maxBlockSize;   // processing runs in fixed control periods (kPeriod), so no block buffers
        sr = (float) std::max (8000.0, sampleRate);
        const float osr = 4.0f * sr;

        // Stage 1: flat to 20 kHz (44.1k and 48k), wider transition above 80 kHz.
        // Stage 2: the 2x signal only has content below fs/2 + transition, so its images sit above
        // 1.5 fs and a very wide transition (0.22) is enough.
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
        cTapeHf = 1.0f - std::exp (-kTwoPi * std::min (kTapeHfHz, 0.4f * sr) / sr);
        cMemory = 1.0f - std::exp (-kTwoPi * kMemoryHz / sr);
        engageStep = 1.0f / (kEngageSeconds * sr);
        dcR = std::exp (-kTwoPi * kDcHz / sr);

        // one-pole coefficients per control period
        cDrive = periodCoef (0.03f); cChar = periodCoef (0.05f); cBias = periodCoef (0.03f);
        cTone = periodCoef (0.03f);  cMix = periodCoef (0.02f);
        cFast = periodCoef (0.05f);  cSlow = periodCoef (0.3f);  cTrim = periodCoef (1.0f);
        initPeriods = std::max (1, (int) std::lround (0.01f * sr / (float) kPeriod));

        for (int j = 0; j < kModelPoints; ++j)
            modelSin[j] = std::sin (kTwoPi * ((float) j + 0.5f) / (float) kModelPoints);

        tubeOff = saturator_detail::softF (kTubeBias);
        tubeSlopeInv = 1.0f / saturator_detail::softSlope (kTubeBias);
        prepared = true;
        reset();
    }

    void reset()
    {
        snapToTargets();
        ePreFast = eInSlow = eOutSlow = 0.0f;
        lvlPreDb = kNominalDb;
        levelInit = false; initCount = 0; initAccum = 0.0;
        trimDb = 0.0f;
        periodLeft = 0;
        accIn = accPre = accOut = 0.0;
        snapPending = true;
    }

    /** Stores new targets (any thread-safe point between process() calls). Smoothing happens at the
        control rate inside process(). The first call after reset() is applied at once (no glide from
        the defaults). */
    void setParams (const Params& p) noexcept
    {
        target.drive = clampf (p.drive, 0.0f, 1.0f);
        target.character = clampf (p.character, 0.0f, 2.0f);
        target.bias = clampf (p.bias, -1.0f, 1.0f);
        target.tone = clampf (p.tone, -1.0f, 1.0f);
        target.mix = clampf (p.mix, 0.0f, 1.0f);
    }

    /** In place. right may be nullptr (or equal to left) for mono. The result does not depend on how the
        host splits the stream into blocks: control updates happen every kPeriod samples of the stream. */
    void process (float* left, float* right, int numSamples) noexcept
    {
        if (! prepared || left == nullptr || numSamples <= 0) return;
        if (right == left) right = nullptr;
        if (snapPending) { snapPending = false; snapToTargets(); }

        for (int pos = 0; pos < numSamples;)
        {
            if (periodLeft == 0) beginPeriod();
            const int len = std::min (periodLeft, numSamples - pos);
            if (periodBypassed) bypassSamples (left + pos, right != nullptr ? right + pos : nullptr, len);
            else processSamples (left + pos, right != nullptr ? right + pos : nullptr, len);
            pos += len;
            periodLeft -= len;
            if (periodLeft == 0) endPeriod();
        }
    }

    // ---- informational ----
    /** Low-frequency group delay of the engaged path, in samples at the host rate (5.1 at 48 kHz). The mix
        needs no compensation because dry and wet share the path. The engine reports zero latency: at
        drive 0 the path is bypassed. */
    float getGroupDelaySamples() const noexcept { return groupDelay; }
    /** Worst stopband attenuation of the two half-band stages (dB). */
    float getStopbandDb() const noexcept { return stopbandDb; }
    /** Current wet makeup gain (prediction x trim) in dB. */
    float getMakeupDb() const noexcept { return gainToDb (rampEnd[kGain]); }
    /** Measured-trim part of the makeup (dB, +-6). */
    float getTrimDb() const noexcept { return trimDb; }
    bool isEngaged() const noexcept { return engagePos > 0.0f; }

private:
    // ---- constants (tuned by ear and by the tests) ----
    static constexpr int kPeriod = 32;           // control period (samples)
    static constexpr int kModelPoints = 16;      // phases of the AGC model sine
    static constexpr float kAntiDenormal = 1.0e-15f; // -300 dBFS DC: keeps recursive states out of denormals
    static constexpr float kTiltHz = 700.0f;     // tone pivot
    static constexpr float kTiltDb = 6.0f;       // emphasis per tone unit at each end of the tilt
    static constexpr float kTapeTone = -0.4f;    // tape adds HF pre-emphasis (HF saturates first)
    static constexpr float kTapeHfHz = 9000.0f;  // tape gentle HF loss (one-pole blend)
    static constexpr float kTapeHfAmount = 0.22f; // -1.5 dB @ 20 kHz, -1 dB @ 10 kHz at full tape drive
    static constexpr float kMemoryHz = 250.0f;   // tape "memory" low-pass
    static constexpr float kMemoryAmount = -0.25f; // < 0: remanence-like (the field lags the drive)
    static constexpr float kTubeBias = 0.45f;    // tube operating point on the soft curve
    static constexpr float kBiasRange = 0.5f;    // user bias -> offset in shaper units
    static constexpr float kFuzzGain = 2.0f;     // fuzz runs 6 dB hotter at the same drive
    static constexpr float kEngageSeconds = 0.02f;
    static constexpr float kDcHz = 3.0f;         // -0.1 dB at 20 Hz, DC settles with tau = 53 ms
    static constexpr float kSilence = 1.0e-7f;   // -70 dBFS mean square: freeze level tracking below this
    static constexpr float kTrimRangeDb = 6.0f;
    static constexpr float kNominalDb = -18.0f;  // assumed level before the first audible signal

    enum Ramp { kG, kInvG, kK, kWT, kWB, kWF, kB, kOff, kSlopeInv, kOffT, kSlopeInvT,
                kMix, kGain, kGH, kDL, kInvDen, kHTape, kPad0, kPad1, kPad2,
                kNumRamps };   // padded to a multiple of 4 so the per-sample ramp update vectorises

    struct Chan
    {
        float lpP = 0, lpD = 0, lpH = 0;          // tilt pre/de-emphasis and tape HF one-pole states (base rate)
        float fir1 = 0, fir2 = 0;                 // HF compensation FIR history (oversampled)
        float uPrev = 0;                          // previous oversampled shaper input (u domain)
        float vtPrev = 0, stPrev = 1;             // tape ADAA state (input incl. memory, sqrt term)
        float sbPrev = 1;                         // tube ADAA state (sqrt term at uPrev + kTubeBias)
        double wPrev = 0;                         // fuzz ADAA state
        float m = 0, mPrev = 0;                   // tape memory (base rate; interpolated at 4x)
        float dcX = 0, dcY = 0;                   // DC blocker
    };

    float periodCoef (float seconds) const noexcept { return 1.0f - std::exp (-(float) kPeriod / (seconds * sr)); }

    bool wantsEngage() const noexcept
    {
        return (target.drive > 1.0e-5f || sDrive > 1.0e-3f) && (target.mix > 1.0e-5f || sMix > 1.0e-3f);
    }

    void snapToTargets() noexcept
    {
        sDrive = target.drive; sChar = target.character; sBias = target.bias;
        sTone = target.tone; sMix = target.mix;
        engagePos = wantsEngage() ? 1.0f : 0.0f;
        resetProcessingState (kBiasRange * sBias);
        computeDerived (rampEnd);
        updateGain (rampEnd);
        for (int i = 0; i < kNumRamps; ++i) { rampCur[i] = rampEnd[i]; rampStep[i] = 0.0f; }
    }

    /** Clears all filter / shaper states. The ADAA "previous input" states are primed to the silent
        operating point u = b, so a non-zero bias does not produce a start-up step. */
    void resetProcessingState (float b) noexcept
    {
        up1.reset(); up2.reset(); down2.reset(); down1.reset();
        for (auto& ch : chans)
        {
            ch = Chan();
            ch.uPrev = ch.vtPrev = b;
            ch.stPrev = saturator_detail::softS (b);
            ch.sbPrev = saturator_detail::softS (b + kTubeBias);
            ch.wPrev = (double) (kFuzzGain * b - b);
        }
        flagT = flagB = flagF = false;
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
        d[kHTape] = kTapeHfAmount * wT * std::sqrt (drive) * d[kK] * sMix;   // grows with the tape drive
        d[kPad0] = d[kPad1] = d[kPad2] = 0.0f;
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

    // ------------------------------------------------------------------------------------------
    void beginPeriod() noexcept
    {
        periodLeft = kPeriod;
        accIn = accPre = accOut = 0.0;

        // parameter smoothing: one-pole per parameter, evaluated at the period end
        sDrive += (target.drive - sDrive) * cDrive;
        sChar  += (target.character - sChar) * cChar;
        sBias  += (target.bias - sBias) * cBias;
        sTone  += (target.tone - sTone) * cTone;
        sMix   += (target.mix - sMix) * cMix;

        periodOn = wantsEngage();
        if (periodOn && engagePos <= 0.0f)
        {
            // (Re)start from clean states. Their start-up transient is hidden: the crossfade weight is
            // still ~0 while it rings out.
            resetProcessingState (kBiasRange * sBias);
            trimDb = 0.0f;
            eOutSlow = eInSlow;
        }
        periodBypassed = ! periodOn && engagePos <= 0.0f;
        periodFullyOn = periodOn && engagePos >= 1.0f;

        float d[kNumRamps];
        computeDerived (d);
        updateGain (d);
        for (int i = 0; i < kNumRamps; ++i)
        {
            rampCur[i] = rampEnd[i];
            rampStep[i] = (d[i] - rampEnd[i]) * (1.0f / (float) kPeriod);
            rampEnd[i] = d[i];
        }
        if (periodBypassed) return;

        // Shaper activity for this period. A curve that comes back has its ADAA history re-primed from the
        // current input, so it fades in (its weight ramps from 0) without a step.
        useT = std::max (rampCur[kWT], d[kWT]) > 0.0f;
        useB = std::max (rampCur[kWB], d[kWB]) > 0.0f;
        useF = std::max (rampCur[kWF], d[kWF]) > 0.0f;
        for (auto& ch : chans)
        {
            if (useT && ! flagT)
            {
                ch.m = ch.mPrev = 0.0f;
                ch.vtPrev = ch.uPrev; ch.stPrev = saturator_detail::softS (ch.vtPrev);
            }
            if (useB && ! flagB) ch.sbPrev = saturator_detail::softS (ch.uPrev + kTubeBias);
            if (useF && ! flagF) ch.wPrev = (double) (kFuzzGain * ch.uPrev - rampCur[kB]);
        }
        flagT = useT; flagB = useB; flagF = useF;
    }

    void endPeriod() noexcept
    {
        for (int i = 0; i < kNumRamps; ++i) rampCur[i] = rampEnd[i];   // no drift between periods
        if (! std::isfinite (accOut) || ! std::isfinite (accPre))
        {
            // Non-finite input reached the filters: recover instead of staying NaN forever.
            resetProcessingState (rampEnd[kB]);
            return;
        }
        const double norm = 0.5 / (double) kPeriod;
        trackLevels ((float) (accIn * norm), (float) (accPre * norm), (float) (accOut * norm));
    }

    void bypassSamples (const float* left, const float* right, int len) noexcept
    {
        // Output == input (in place: nothing to write). Keep tracking the input level so the auto gain
        // is ready when the drive comes back.
        double e = 0.0;
        for (int n = 0; n < len; ++n)
        {
            const double l = left[n], r = right != nullptr ? right[n] : left[n];
            e += l * l + r * r;
        }
        accIn += e; accPre += e; accOut += e;
    }

    void processSamples (float* left, float* right, int len) noexcept
    {
        const float dir = periodOn ? engageStep : -engageStep;
        Chan& cl = chans[0];
        Chan& cr = chans[1];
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

            shape4 (cl, osL);
            shape4 (cr, osR);

            // ---- 4x down (odd-phase decimation: the newer sample of each pair goes to branch A0) ----
            float da[4] = { osL[1], osL[0], osR[1], osR[0] };
            float db[4] = { osL[3], osL[2], osR[3], osR[2] };
            down2.process (da);
            down2.process (db);
            float dc[4] = { 0.5f * (db[0] + db[1]), 0.5f * (da[0] + da[1]),
                            0.5f * (db[2] + db[3]), 0.5f * (da[2] + da[3]) };
            down1.process (dc);
            const float wL = 0.5f * (dc[0] + dc[1]);
            const float wR = 0.5f * (dc[2] + dc[3]);

            // ---- de-emphasis D = 1/P, solved per sample from e = gH x + dL ((1-a) x + a lp[n-1]) ----
            const float invDen = rampCur[kInvDen];
            const float xdL = (wL - dL * aTilt * cl.lpD) * invDen;
            const float xdR = (wR - dL * aTilt * cr.lpD) * invDen;
            cl.lpD = cTilt * xdL + aTilt * cl.lpD;
            cr.lpD = cTilt * xdR + aTilt * cr.lpD;

            // ---- tape: gentle HF loss, x + h (LP9k(x) - x), with h = tape share x drive x mix. Applied
            //      to the blend, it equals "wet through the loss, dry untouched" on everything but the
            //      distortion residual: (1-m) d + m (w + h (LP-1) w) vs. the blend + m h (LP-1) blend ----
            const float hT = rampCur[kHTape];
            cl.lpH += cTapeHf * (xdL - cl.lpH);
            cr.lpH += cTapeHf * (xdR - cr.lpH);
            const float xhL = xdL + hT * (cl.lpH - xdL);
            const float xhR = xdR + hT * (cr.lpH - xdR);

            // ---- DC blocker (one zero at DC, pole at 3 Hz). The input carries the -300 dBFS offset, so
            //      only the output state can decay towards zero: flush it ----
            const float yL = xhL - cl.dcX + dcR * cl.dcY;
            const float yR = xhR - cr.dcX + dcR * cr.dcY;
            cl.dcX = xhL; cr.dcX = xhR;
            cl.dcY = std::abs (yL) < 1.0e-20f ? 0.0f : yL;
            cr.dcY = std::abs (yR) < 1.0e-20f ? 0.0f : yR;

            eIn += (double) xL * xL + (double) xR * xR;
            ePre += (double) eL * eL + (double) eR * eR;
            eOut += (double) yL * yL + (double) yR * yR;

            left[n] = xL + eng * (yL - xL);
            if (right != nullptr) right[n] = xR + eng * (yR - xR);
        }
        accIn += eIn; accPre += ePre; accOut += eOut;
    }

    /** Shapes one base-rate sample worth of 4 oversampled values in place, then does the oversampled-domain
        mix and level normalisation. Works in the "u domain", u = G e + b (shaper units). Every step is a
        fixed 4-wide loop over the sub-samples, with "previous" values in shifted copies, so the
        arithmetic, the divides and (via sqrt4) the square roots all run as packed SIMD. */
    void shape4 (Chan& ch, float* v) noexcept
    {
        using namespace saturator_detail;
        const float G = rampCur[kG], invG = rampCur[kInvG], k = rampCur[kK], b = rampCur[kB];
        const float wT = rampCur[kWT], wB = rampCur[kWB], wF = rampCur[kWF];
        const float off = rampCur[kOff], slopeInv = rampCur[kSlopeInv];
        const float mix = rampCur[kMix], gain = rampCur[kGain];
        // ADAA returns the mean over one oversampled interval, and so does the aligned linear part.
        // For the linear part that is the 2-tap average (1 + z^-1)/2, |H| = cos(w/2): -0.47 dB at
        // 20 kHz (fs 48k). The symmetric FIR [-1/8, 5/4, -1/8] gives 1 + (1 - cos w)/4 ~ 1 + w^2/8,
        // the series of 1/cos(w/2). Together they stay flat within 0.04 dB up to 20 kHz.
        const float x1[4] = { ch.fir1, v[0], v[1], v[2] };      // x[n-1]
        const float x2[4] = { ch.fir2, ch.fir1, v[0], v[1] };   // x[n-2]
        float u[4];
        for (int i = 0; i < 4; ++i) u[i] = G * (1.25f * x1[i] - 0.125f * (v[i] + x2[i])) + b;
        ch.fir2 = v[2]; ch.fir1 = v[3];
        const float uP[4] = { ch.uPrev, u[0], u[1], u[2] };
        ch.uPrev = u[3];

        float lin[4], y[4];
        for (int i = 0; i < 4; ++i) { lin[i] = 0.5f * (u[i] + uP[i]) - b; y[i] = 0.0f; }   // half-sample aligned

        if (useT)
        {
            // tape: soft curve on u + memory (memory interpolated linearly across the 4 sub-samples)
            const float m0 = kMemoryAmount * ch.mPrev, dm = 0.25f * kMemoryAmount * (ch.m - ch.mPrev);
            float vt[4], st[4];
            for (int i = 0; i < 4; ++i) vt[i] = u[i] + m0 + dm * (float) (i + 1);
            for (int i = 0; i < 4; ++i) st[i] = 1.0f + kSoftC2 * vt[i] * vt[i];
            sqrt4 (st);
            const float vtP[4] = { ch.vtPrev, vt[0], vt[1], vt[2] };
            const float stP[4] = { ch.stPrev, st[0], st[1], st[2] };
            float yt[4];
            for (int i = 0; i < 4; ++i) yt[i] = (vt[i] + vtP[i]) / (st[i] + stP[i]);
            for (int i = 0; i < 4; ++i) y[i] += wT * yt[i];
            ch.vtPrev = vt[3]; ch.stPrev = st[3];

            // Tape memory: low-passed, soft-limited saturation error, fed back into the tape input.
            // e = (normalised tape output) - (its linear part). It is zero while the curve is linear, so
            // the clean signal is untouched. Under saturation it acts like remanence: recent large
            // excursions bend the operating point slightly. The result is level-dependent low-mid
            // thickening and the phase lag of a hysteresis loop.
            const float err = (yt[3] - rampCur[kOffT]) * rampCur[kSlopeInvT] - (0.5f * (vt[3] + vt[2]) - b);
            const float el = err / (1.0f + std::abs (err));
            ch.mPrev = ch.m;
            ch.m += cMemory * (el - ch.m);
            if (std::abs (ch.m) < 1.0e-20f) ch.m = 0.0f;
        }
        if (useB)
        {
            // tube: the same soft curve, biased to an asymmetric operating point
            float vb[4], sb[4];
            for (int i = 0; i < 4; ++i) { vb[i] = u[i] + kTubeBias; sb[i] = 1.0f + kSoftC2 * vb[i] * vb[i]; }
            sqrt4 (sb);
            const float vbP[4] = { uP[0] + kTubeBias, vb[0], vb[1], vb[2] };
            const float sbP[4] = { ch.sbPrev, sb[0], sb[1], sb[2] };
            for (int i = 0; i < 4; ++i) y[i] += wB * ((vb[i] + vbP[i]) / (sb[i] + sbP[i]) - tubeOff) * tubeSlopeInv;
            ch.sbPrev = sb[3];
        }
        if (useF)
        {
            double w = ch.wPrev;
            for (int i = 0; i < 4; ++i)
            {
                const double wn = (double) (kFuzzGain * u[i] - b);
                y[i] += wF * 0.5f * (float) fuzz.adaa (w, wn);
                w = wn;
            }
            ch.wPrev = w;
        }

        // dry/wet blend in the oversampled domain: both go through the same filters (and P / D)
        for (int i = 0; i < 4; ++i)
        {
            const float wet = lin[i] + k * ((y[i] - off) * slopeInv - lin[i]);
            v[i] = (lin[i] + mix * (gain * wet - lin[i])) * invG + kAntiDenormal;
        }
    }

    /** Level envelopes for the auto gain (stereo-linked mean squares of input, pre-emphasised input and
        output, one value per control period). */
    void trackLevels (float msIn, float msPre, float msOut) noexcept
    {
        if (! levelInit && (initCount > 0 || msPre > kSilence))
        {
            // first audible signal after reset: average its first 10 ms and start the slow trackers there
            initAccum += msPre;
            if (++initCount >= initPeriods)
            {
                levelInit = true;
                ePreFast = (float) (initAccum / initCount);
                if (ePreFast > kSilence) lvlPreDb = 10.0f * std::log10 (ePreFast);
            }
        }
        ePreFast = sanitize (ePreFast + (msPre - ePreFast) * cFast);
        eInSlow = sanitize (eInSlow + (msIn - eInSlow) * cSlow);
        eOutSlow = periodFullyOn ? sanitize (eOutSlow + (msOut - eOutSlow) * cSlow) : eInSlow;

        if (levelInit && ePreFast > kSilence && eInSlow > kSilence)
        {
            lvlPreDb += (10.0f * std::log10 (ePreFast) - lvlPreDb) * cSlow;   // 300 ms, in dB
            if (periodFullyOn && eOutSlow > 1.0e-12f)
            {
                const float errDb = 10.0f * std::log10 (eInSlow / eOutSlow);
                trimDb = clampf (trimDb + errDb * cTrim, -kTrimRangeDb, kTrimRangeDb);
            }
        }
    }

    // ---- configuration ----
    float sr = 48000.0f;
    bool prepared = false;
    saturator_detail::Polyphase4 up1, up2, down2, down1;
    saturator_detail::FuzzCurve fuzz;
    float groupDelay = 0.0f, stopbandDb = 0.0f;
    float aTilt = 0.9f, cTilt = 0.1f, cTapeHf = 0.25f, cMemory = 0.03f, engageStep = 0.001f, dcR = 0.9996f;
    float cDrive = 0.1f, cChar = 0.1f, cBias = 0.1f, cTone = 0.1f, cMix = 0.1f, cFast = 0.01f, cSlow = 0.002f, cTrim = 0.001f;
    int initPeriods = 15;
    float tubeOff = 0.0f, tubeSlopeInv = 1.0f;
    float modelSin[kModelPoints] {};

    // ---- parameters / control ----
    Params target;
    bool snapPending = true;
    float sDrive = 0, sChar = 0, sBias = 0, sTone = 0, sMix = 1;
    float rampCur[kNumRamps] {}, rampStep[kNumRamps] {}, rampEnd[kNumRamps] {};
    int periodLeft = 0;
    bool periodOn = false, periodBypassed = true, periodFullyOn = false;
    bool useT = false, useB = false, useF = false, flagT = false, flagB = false, flagF = false;
    float engagePos = 0.0f;

    // ---- auto gain ----
    double accIn = 0.0, accPre = 0.0, accOut = 0.0, initAccum = 0.0;
    int initCount = 0;
    float ePreFast = 0.0f, eInSlow = 0.0f, eOutSlow = 0.0f, lvlPreDb = kNominalDb, trimDb = 0.0f;
    bool levelInit = false;

    Chan chans[2];
};
} // namespace charm
