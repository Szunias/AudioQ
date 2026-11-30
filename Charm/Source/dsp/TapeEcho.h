#pragma once

// CHARM - TapeEcho: stereo tape-style echo, wet output only (DESIGN.md section 2).
//
// One channel (both channels run in lock-step, coupled by the feedback rotation):
//
//   in -> [ping-pong input routing] -> (+) -> HP(lowCut) -> LP(highCut, lowered by age) -> +hiss
//                                        ^      -> tape saturation(age) -> DC blocker -> soft limiter -> WRITE
//                                        |                                                     ("record head")
//   feedback rotation (straight..cross) <- diffusion allpasses <- READ at D - SumM + wow   (feedback tap)
//
//   READ at D + wow ("playback head") -> width (M/S) -> out
//
// Design notes
// * The record chain sits in front of the tape, so the first echo is already "taped" (tone + saturation)
//   and every pass through the loop compounds the colour: repeat k has been through HP/LP/saturation k
//   times, so repeats darken and soften progressively, the way a real tape echo does.
// * Every element of the record chain has its impulse-response peak at lag 0 (one-pole LP, Butterworth
//   HP, DC blocker, memoryless shapers), so the first echo of an impulse peaks exactly at `time`.
// * Diffusion lives only in the feedback path: the first echo stays crisp, later repeats melt. A Schroeder
//   allpass with delay M has its energy centroid at exactly M for every gain g:
//       E(0) = g^2, E(kM) = (1 - g^2)^2 g^(2(k-1))   ->   sum_k kM E(kM) = M (1-g^2)^2 / (1-g^2)^2 = M.
//   The feedback tap therefore reads SumM earlier than the playback tap, so broadband repeats keep their
//   spacing D on average however much they are smeared (uncompensated they would drift ~27 ms per
//   repeat). At diffusion 0 (g = 0) the chain is a pure integer delay of SumM: the loop period is exactly D.
// * The feedback is rotated between the channels (orthogonal, see process()): the loop gain is exactly
//   `feedback` for every pingPong value, whatever wow and diffusion do to the inter-channel correlation.
// * Delay-time changes glide like a tape transport: a second-order, overdamped, slew-limited smoother on
//   the delay (in samples) - a position one-pole (tau 150 ms) drives a smoothed speed (tau 35 ms), so the
//   pitch bends smoothly (no pitch steps, no clicks) and never by more than kMaxGlide (-8.8 / +5.8 st).
// * Tape reads split integer/fraction in double precision (a float position at 4e5 samples resolves only
//   1/32 sample, which would add jitter noise under wow).
// * Parameters are one-pole smoothed at control rate (every 16 samples) and linearly ramped per sample;
//   coefficients are only recomputed while something actually moves. That includes the diffusion split
//   (SumM and the allpass delays), which follows the gliding echo time for short echoes: stepped every
//   16 samples it would move the feedback tap by whole samples per tick and zipper in the loop.
// * Real-time safe: all memory is allocated in prepare(); recursive states are flushed against denormals;
//   non-finite input is sanitised before it can reach the loop.

#include "Common.h"

namespace charm
{
class TapeEcho
{
public:
    struct Params
    {
        float timeL = 0.375f, timeR = 0.5f; // seconds (0.01..2.0); changes glide like tape (no clicks)
        float feedback = 0.4f;              // 0..1.05 (soft-limited in loop, can self-oscillate safely)
        float pingPong = 0;                 // 0..1 cross-feedback
        float lowCut = 120, highCut = 6000; // in-loop filters (Hz)
        float age = 0.3f;                   // 0..1 per-repeat saturation + bandwidth loss + subtle hiss
        float wow = 0.2f;                   // 0..1 wow/flutter depth (drift + flutter LFOs)
        float diffusion = 0;                // 0..1 allpass smear inside the loop (repeats melt into reverb)
        float width = 1;                    // 0..1 stereo spread of the outputs
    };

    void prepare (double sampleRate, int maxBlockSize)
    {
        fs = sampleRate > 1000.0 ? sampleRate : 44100.0;
        sr = (float) fs;
        (void) maxBlockSize;   // processing is sample-by-sample: no block-sized buffers needed

        for (int c = 0; c < 2; ++c)
        {
            Channel& k = ch[c];
            k.line.prepare ((int) std::ceil (kTapeSeconds * fs) + 8);
            k.apBaseSum = 0.0f;
            for (int a = 0; a < kNumAp; ++a)
            {
                // integer base delays: at diffusion 0 the feedback chain is an exact (non-interpolated) delay
                k.apBase[a] = std::max (1, (int) std::lround (kApMs[c][a] * 0.001 * fs));
                k.apBaseSum += (float) k.apBase[a];
                k.ap[a].d.prepare (k.apBase[a] + (int) std::ceil (0.002 * fs) + 4);
                k.apInc[a] = kApRateHz[c][a] * (float) kCtrl / sr;
            }
            k.dc.prepare (sr);
        }

        const float ctrlFs = sr / (float) kCtrl;
        const auto ctrlCoef = [ctrlFs] (float tau) { return 1.0f - std::exp (-1.0f / (tau * ctrlFs)); };
        cGain = ctrlCoef (0.025f);
        cTone = ctrlCoef (0.040f);
        cSlow = ctrlCoef (0.080f);
        cWow  = ctrlCoef (0.150f);

        glidePos  = 1.0 / (kGlideTau * fs);
        glideRate = 1.0 - std::exp (-1.0 / (kGlideRateTau * fs));
        envRel    = std::exp (-1.0f / (0.3f * sr));

        wowA.setRate (0.43f, ctrlFs);
        wowB.setRate (0.77f, ctrlFs);
        flutA.setRate (6.3f, ctrlFs);
        flutB.setRate (9.7f, ctrlFs);
        flutAmp.setRate (0.9f, ctrlFs);
        ch[0].drift.setRate (0.61f, ctrlFs);
        ch[1].drift.setRate (0.53f, ctrlFs);

        prepared = true;
        reset();
    }

    /** Registers the delay memory for an incremental clear (see ClearSpans). Call after prepare(). */
    void collectAudioBuffers (ClearSpans& c)
    {
        for (auto& k : ch)
        {
            c.add (k.line.buf);
            for (auto& a : k.ap) c.add (a.d.buf);
        }
    }

    /** clearAudio = false resets every state but leaves the delay memory to be zeroed by the caller
        (ClearSpans); the module must not be processed until that has finished. */
    void reset (bool clearAudio = true)
    {
        if (! prepared) return;
        for (int c = 0; c < 2; ++c)
        {
            Channel& k = ch[c];
            if (clearAudio) k.line.reset(); else k.line.write = 0;
            for (int a = 0; a < kNumAp; ++a)
            {
                if (clearAudio) k.ap[a].d.reset(); else k.ap[a].d.write = 0;
                k.ap[a].delay.reset ((float) k.apBase[a]);
                k.apPhase[a] = 0.17f * (float) (a + 3 * c);
            }
            k.apSum.reset (k.apBaseSum);
            k.hp.reset();
            k.lpZ = 0.0f;
            k.dc.reset();
            k.env = 0.0f;
            k.noise = Rng (0x1234567u + 7919u * (uint32_t) c);
            resetLfo (k.drift, 0xA5A5A5u + 104729u * (uint32_t) c, 0.0f);
            k.mod.reset (0.0f);
        }
        resetLfo (wowA, 0x51ED27u, 0.0f);
        resetLfo (wowB, 0x2F0B3Du, 0.0f);
        resetLfo (flutA, 0x777u, 0.0f);
        resetLfo (flutB, 0x999u, 0.31f);
        resetLfo (flutAmp, 0xBEEFu, 0.0f);
        snapPending = true;
        ctrlLeft = 0;
    }

    void setParams (const Params& p)
    {
        const auto pick = [] (float v, float def, float lo, float hi) { return std::isfinite (v) ? clampf (v, lo, hi) : def; };
        tgt.timeL     = pick (p.timeL, 0.375f, kMinTime, kMaxTime);
        tgt.timeR     = pick (p.timeR, 0.5f, kMinTime, kMaxTime);
        tgt.feedback  = pick (p.feedback, 0.4f, 0.0f, 1.05f);
        tgt.pingPong  = pick (p.pingPong, 0.0f, 0.0f, 1.0f);
        tgt.lowCut    = pick (p.lowCut, 120.0f, 10.0f, 5000.0f);
        tgt.highCut   = pick (p.highCut, 6000.0f, 200.0f, 22000.0f);
        tgt.age       = pick (p.age, 0.3f, 0.0f, 1.0f);
        tgt.wow       = pick (p.wow, 0.2f, 0.0f, 1.0f);
        tgt.diffusion = pick (p.diffusion, 0.0f, 0.0f, 1.0f);
        tgt.width     = pick (p.width, 1.0f, 0.0f, 1.0f);
        logLcT = std::log (tgt.lowCut);
        logHcT = std::log (tgt.highCut);
    }

    /** Wet output only. In-place use (outL == inL, outR == inR) is allowed. */
    void process (const float* inL, const float* inR, float* outL, float* outR, int n)
    {
        if (n <= 0) return;
        if (! prepared)
        {
            std::fill (outL, outL + n, 0.0f);
            std::fill (outR, outR + n, 0.0f);
            return;
        }
        if (snapPending) snapToTargets();

        int i = 0;
        while (i < n)
        {
            if (ctrlLeft == 0) { control(); ctrlLeft = kCtrl; }
            const int todo = std::min (n - i, ctrlLeft);
            for (int j = 0; j < todo; ++j, ++i)
            {
                const float fb = fbRamp.next(), pp = ppRamp.next(), wd = widthRamp.next(), g = apgRamp.next();
                const float rc = rotC.next(), rs = rotS.next();   // chord of the unit circle: |(rc, rs)| <= 1

                float play[2], fbk[2];
                for (int c = 0; c < 2; ++c)
                {
                    Channel& k = ch[c];
                    glide (k);
                    const double d = k.delay + (double) k.mod.next();
                    play[c] = readTape (k.line, d);                          // playback head
                    float v = readTape (k.line, d - (double) k.apSum.next()); // feedback tap (diffusion-compensated)
                    for (auto& a : k.ap) v = a.process (v, g);
                    fbk[c] = v;
                }

                const float xL = sanitize (inL[i]), xR = sanitize (inR[i]);
                // Ping-pong: the input is folded to mono and recorded on the left only, and the feedback is
                // rotated between the channels by theta = pingPong * pi/2:
                //     recL = c fbL - s fbR,   recR = s fbL + c fbR      (c = cos theta, s = sin theta)
                // At 1 this is a swap, so a centred source bounces L, R, L, R ... Being orthogonal, the matrix
                // is lossless for ANY correlation between the channels: the loop gain is exactly `feedback`
                // (decay, runaway behaviour and stereo width do not depend on pingPong). A linear cross-blend
                // [[1-p, p], [p, 1-p]] would instead damp the side signal by |1-2p| per repeat (mono collapse
                // around 0.5) and lose energy whenever wow/diffusion decorrelate the two paths. The price: at 1
                // every second pair of repeats is polarity-inverted (+ + - - ...), inaudible for separate echoes.
                const float mono = 0.5f * (xL + xR);
                const float recL = xL + pp * (mono - xL) + fb * (rc * fbk[0] - rs * fbk[1]);
                const float recR = xR * (1.0f - pp)      + fb * (rs * fbk[0] + rc * fbk[1]);
                record (ch[0], recL);
                record (ch[1], recR);

                const float mid = 0.5f * (play[0] + play[1]);
                const float side = 0.5f * (play[0] - play[1]) * wd;
                outL[i] = mid + side;
                outR[i] = mid - side;
            }
            ctrlLeft -= todo;
        }
    }

private:
    static constexpr int kCtrl = 16;                 // control-rate decimation (samples)
    static constexpr int kNumAp = 3;
    static constexpr float kMinTime = 0.01f, kMaxTime = 2.0f;
    static constexpr double kTapeSeconds = 2.2;      // buffer capacity (2 s max time + wow headroom)
    static constexpr double kGlideTau = 0.15;        // delay-position time constant (s)
    static constexpr double kGlideRateTau = 0.035;   // tape-speed time constant (s): zeta = sqrt(.15/.035)/2 = 1.04
    static constexpr double kMaxGlide = 0.4;         // max |dD/dn|: playback speed 0.6 .. 1.4
    static constexpr float kAgeHfLoss = 0.55f;       // LP cutoff * (1 - 0.55 age)
    static constexpr float kSatDrive = 2.4f;         // tanh drive at age 1
    static constexpr float kSatBias = 0.05f;         // asymmetry at age 1 (a touch of even harmonics)
    static constexpr float kHissAmp = 1.093e-4f;     // uniform-noise peak giving -84 dBFS RMS at age 1
    static constexpr float kHissGate = 0.003f;       // hiss follows the programme: env / (env + gate)
    static constexpr float kWowSec = 0.006f;         // drift depth (s) at wow 1 (~0.7 % peak speed deviation)
    static constexpr float kFlutSec = 0.0001f;       // flutter depth (s) at wow 1 (~0.4 % at 6.3 Hz)
    static constexpr float kApMaxGain = 0.62f;       // allpass gain at diffusion 1
    static constexpr float kApModSec = 0.00025f;     // allpass delay modulation at diffusion 1 (s)
    static constexpr float kApMaxShare = 0.45f;      // SumM never exceeds 45 % of the echo time
    static constexpr float kLimKnee = 0.63f;         // soft limiter: linear below -4 dBFS ...
    static constexpr float kLimCeil = 1.3f;          // ... asymptotic ceiling +2.3 dBFS
    static constexpr float kApMs[2][kNumAp]     = { { 5.3f, 8.9f, 13.1f }, { 5.9f, 9.7f, 12.4f } };
    static constexpr float kApRateHz[2][kNumAp] = { { 0.37f, 0.53f, 0.71f }, { 0.41f, 0.59f, 0.67f } };

    static float flushDenormal (float v) noexcept { return std::abs (v) < 1.0e-20f ? 0.0f : v; }

    /** tanh from its [7/6] Pade approximant, clamped where the approximant reaches +-1 (|x| = 4.9718, so it is
        continuous): within 1.1e-6 of std::tanh for |x| <= 3 and 1e-4 beyond, odd, exact relative accuracy
        near 0 (no cancellation), and ~4x cheaper than tanhf - it runs once per sample per channel. */
    static float tanhPade (float x) noexcept
    {
        if (x >  4.9718f) return  1.0f;
        if (x < -4.9718f) return -1.0f;
        const float x2 = x * x;
        return x * (135135.0f + x2 * (17325.0f + x2 * (378.0f + x2)))
                 / (135135.0f + x2 * (62370.0f + x2 * (3150.0f + 28.0f * x2)));
    }

    /** Cubic Hermite (Catmull-Rom) between b[i] and b[i+1], fraction f in [0, 1). */
    static float hermite (const DelayLine& d, int i, float f) noexcept
    {
        const int m = d.mask;
        const float* b = d.buf.data();
        const float xm1 = b[(i - 1) & m], x0 = b[i & m], x1 = b[(i + 1) & m], x2 = b[(i + 2) & m];
        const float c1 = 0.5f * (x1 - xm1);
        const float c2 = xm1 - 2.5f * x0 + 2.0f * x1 - 0.5f * x2;
        const float c3 = 0.5f * (x2 - xm1) + 1.5f * (x0 - x1);
        return ((c3 * f + c2) * f + c1) * f + x0;
    }

    /** Sample written `delay` samples ago (read before push), integer/fraction split in double precision.
        position = write - di - frac = (write - di - 1) + (1 - frac); an integral delay is an exact read. */
    static float readTape (const DelayLine& d, double delay) noexcept
    {
        const double cap = (double) d.capacity();
        delay = delay < 2.0 ? 2.0 : (delay > cap ? cap : delay);
        const int di = (int) delay;                       // delay > 0: truncation == floor
        const float frac = (float) (delay - (double) di);
        if (frac <= 0.0f) return d.buf[(size_t) ((d.write - di) & d.mask)];
        return hermite (d, d.write - di - 1, 1.0f - frac);
    }

    /** Schroeder allpass y = -g x + (1 - g^2) x[n-M] + g y[n-M], fractional (modulated) M. */
    struct Diffuser
    {
        DelayLine d;
        Ramp delay;                       // samples, ramped per sample toward the control-rate target
        float process (float x, float g) noexcept
        {
            const float dl = std::max (1.0f, delay.next());
            const int di = (int) dl;
            const float frac = dl - (float) di;
            const float v = frac <= 0.0f ? d.buf[(size_t) ((d.write - di) & d.mask)] : hermite (d, d.write - di - 1, 1.0f - frac);
            const float w = flushDenormal (x + g * v);
            d.push (w);
            return v - g * w;
        }
    };

    struct Channel
    {
        DelayLine line;
        Diffuser ap[kNumAp];
        int apBase[kNumAp] {};
        float apBaseSum = 0.0f;
        Ramp apSum;                       // SumM (samples), ramped per sample like the allpass delays
        float apPhase[kNumAp] {}, apInc[kNumAp] {};
        Biquad hp;
        float lpZ = 0.0f;
        DcBlocker dc;
        float env = 0.0f;
        Rng noise;
        Lfo drift;
        Ramp mod;                         // wow + flutter read offset (samples)
        double delay = 0.0, rate = 0.0, target = 0.0;
    };

    static void resetLfo (Lfo& l, uint32_t seed, float phase0) noexcept
    {
        l.setPhase (phase0);
        l.rng = Rng (seed);
        l.randA = 0.0f;
        l.randB = l.rng.nextBipolar();
        l.randPhase = 0.0f;
    }

    static void smooth (float& v, float target, float coef) noexcept
    {
        v += (target - v) * coef;
        if (std::abs (target - v) < 1.0e-6f) v = target;   // land exactly (exact identities at 0 / 1)
    }

    /** Soft limiter: identity up to the knee, then a tanh shoulder toward the ceiling. The slope is 1 at the
        knee (C1-continuous), so it is inaudible until the loop really runs away (feedback > 1). */
    static float softLimit (float x) noexcept
    {
        const float a = std::abs (x);
        if (a <= kLimKnee) return x;
        constexpr float span = kLimCeil - kLimKnee;
        return std::copysign (kLimKnee + span * tanhPade ((a - kLimKnee) / span), x);
    }

    /** Tape transport: the speed (dD/dn) chases a slew-limited one-pole "desired speed". Linearised this is
        D'' + D'/tauR + D/(tauP tauR) = T/(tauP tauR), overdamped (zeta = sqrt(tauP/tauR)/2 > 1): no overshoot,
        and the speed (= pitch) is continuous, so a time change is a smooth tape-like pitch bend. */
    void glide (Channel& k) noexcept
    {
        if (exactlyEqual (k.delay, k.target) && exactlyEqual (k.rate, 0.0)) return;
        double want = (k.target - k.delay) * glidePos;
        want = want > kMaxGlide ? kMaxGlide : (want < -kMaxGlide ? -kMaxGlide : want);
        k.rate += (want - k.rate) * glideRate;
        k.delay += k.rate;
        if (std::abs (k.target - k.delay) < 1.0e-3 && std::abs (k.rate) < 1.0e-5) { k.delay = k.target; k.rate = 0.0; }
    }

    /** Record head: tone, hiss, saturation, DC removal, soft limiting, then write to tape. */
    void record (Channel& k, float s) noexcept
    {
        s = sanitize (s);
        const float a = std::abs (s);
        k.env = a > k.env ? a : flushDenormal (k.env * envRel);

        s = k.hp.process (s);
        k.lpZ = flushDenormal (s + (k.lpZ - s) * lpA);    // one-pole LP: h[n] = (1-a) a^n, peak at n = 0
        s = k.lpZ;

        if (hissAmp > 0.0f) s += hissAmp * (k.env / (k.env + kHissGate)) * k.noise.nextBipolar();

        // y = (tanh(k(x+b)) - tanh(kb)) / (k sech^2(kb)): unity small-signal gain and zero output at x = 0
        // for any drive, so age only changes how loud repeats compress, never their quiet level.
        if (satOn) s = (tanhPade (satK * s + satKB) - satTB) * satNorm;

        s = k.dc.process (s);          // the bias makes DC; keep it off the tape
        s = softLimit (s);
        k.line.push (flushDenormal (s));
    }

    void snapToTargets() noexcept
    {
        fbS = tgt.feedback; ppS = tgt.pingPong; widthS = tgt.width;
        diffS = tgt.diffusion; ageS = tgt.age; wowS = tgt.wow;
        logLc = logLcT; logHc = logHcT;
        fbRamp.reset (fbS); ppRamp.reset (ppS); widthRamp.reset (widthS); apgRamp.reset (kApMaxGain * diffS);
        rotC.reset (std::cos (0.5f * kPi * ppS)); rotS.reset (std::sin (0.5f * kPi * ppS));
        for (int c = 0; c < 2; ++c)
        {
            Channel& k = ch[c];
            k.target = (double) (c == 0 ? tgt.timeL : tgt.timeR) * fs;
            k.delay = k.target;
            k.rate = 0.0;
            k.mod.reset (0.0f);
        }
        cache = Cache {};   // force every derived coefficient to be recomputed
        control();
        for (auto& k : ch)  // start the diffusion split at its targets (no ramp from the reset values)
        {
            k.apSum.reset (k.apSum.target);
            for (auto& a : k.ap) a.delay.reset (a.delay.target);
        }
        ctrlLeft = kCtrl;
        snapPending = false;
    }

    /** Control-rate update (every kCtrl samples). */
    void control() noexcept
    {
        smooth (fbS, tgt.feedback, cGain);
        smooth (ppS, tgt.pingPong, cGain);
        smooth (widthS, tgt.width, cGain);
        smooth (diffS, tgt.diffusion, cSlow);
        smooth (ageS, tgt.age, cSlow);
        smooth (wowS, tgt.wow, cWow);
        smooth (logLc, logLcT, cTone);   // cutoffs glide in the log domain (constant musical speed)
        smooth (logHc, logHcT, cTone);

        fbRamp.setTarget (fbS, kCtrl);
        ppRamp.setTarget (ppS, kCtrl);
        widthRamp.setTarget (widthS, kCtrl);
        apgRamp.setTarget (kApMaxGain * diffS, kCtrl);
        if (! exactlyEqual (ppS, cache.pp))
        {
            cache.pp = ppS;
            rotCT = std::cos (0.5f * kPi * ppS);
            rotST = std::sin (0.5f * kPi * ppS);
        }
        rotC.setTarget (rotCT, kCtrl);
        rotS.setTarget (rotST, kCtrl);

        // ---- in-loop tone (only while the cutoffs or age move)
        if (! exactlyEqual (logLc, cache.logLc) || ! exactlyEqual (logHc, cache.logHc) || ! exactlyEqual (ageS, cache.age))
        {
            cache.logLc = logLc; cache.logHc = logHc;
            const float lc = std::min (std::exp (logLc), 0.25f * sr);
            const float hc = clampf (std::exp (logHc) * (1.0f - kAgeHfLoss * ageS), 100.0f, 0.45f * sr);
            hpDesign.set (Biquad::Type::highpass, lc, 0.70710678f, 0.0f, sr);
            for (auto& k : ch)
            {
                k.hp.b0 = hpDesign.b0; k.hp.b1 = hpDesign.b1; k.hp.b2 = hpDesign.b2;
                k.hp.a1 = hpDesign.a1; k.hp.a2 = hpDesign.a2;
            }
            lpA = std::exp (-kTwoPi * hc / sr);
        }

        // ---- tape saturation and hiss
        if (! exactlyEqual (ageS, cache.age))
        {
            cache.age = ageS;
            satK = kSatDrive * ageS;
            satOn = satK > 1.0e-4f;
            if (satOn)
            {
                satKB = satK * kSatBias * ageS;
                satTB = tanhPade (satKB);
                satNorm = 1.0f / (satK * (1.0f - satTB * satTB));
            }
            hissAmp = kHissAmp * ageS * std::sqrt (ageS);
        }

        ch[0].target = (double) tgt.timeL * fs;
        ch[1].target = (double) tgt.timeR * fs;

        // ---- wow (smooth random drift, mostly shared by both channels as on one tape) and flutter
        // (capstan-like 6.3 Hz + 9.7 Hz with slowly wandering amplitude). Depth curve wow^1.6 keeps the
        // low end of the control subtle; the peak depth is limited to 30 % of the echo time.
        if (! exactlyEqual (wowS, cache.wow))
        {
            cache.wow = wowS;
            wowSec = kWowSec * std::pow (wowS, 1.6f);
            flutSec = kFlutSec * wowS;
        }
        if (wowS > 0.0f)
        {
            const float shared = 0.65f * wowA.drift() + 0.35f * wowB.drift();
            const float flut = (0.75f * flutA.sine() + 0.25f * flutB.sine()) * (0.8f + 0.2f * flutAmp.drift());
            for (auto& k : ch)
            {
                const float wowSig = 0.75f * shared + 0.25f * k.drift.drift();
                const float depth = (wowSec + flutSec) * sr;
                const float maxDepth = 0.3f * (float) k.delay;
                const float scale = depth > maxDepth ? maxDepth / depth : 1.0f;
                k.mod.setTarget ((wowSec * wowSig + flutSec * flut) * sr * scale, kCtrl);
            }
        }
        else
        {
            for (auto& k : ch) k.mod.setTarget (0.0f, kCtrl);
        }

        // ---- diffusion allpasses: shrunk for very short echoes so SumM < 45 % of the echo time, and slowly
        // modulated (de-metallises the smear) in proportion to diffusion
        for (auto& k : ch)
        {
            const float shrink = std::min (1.0f, kApMaxShare * (float) k.delay / k.apBaseSum);
            float sum = 0.0f;
            for (int a = 0; a < kNumAp; ++a)
            {
                const float nominal = (float) k.apBase[a] * shrink;
                sum += nominal;
                float m = 0.0f;
                if (diffS > 0.0f)
                {
                    k.apPhase[a] += k.apInc[a];
                    if (k.apPhase[a] >= 1.0f) k.apPhase[a] -= 1.0f;
                    m = diffS * kApModSec * sr * shrink * std::sin (kTwoPi * k.apPhase[a]);
                }
                k.ap[a].delay.setTarget (nominal + m, kCtrl);
            }
            k.apSum.setTarget (sum, kCtrl);
        }
    }

    // ---- state
    Channel ch[2];
    Params tgt;
    float logLcT = std::log (120.0f), logHcT = std::log (6000.0f);
    double fs = 48000.0;
    float sr = 48000.0f;
    bool prepared = false, snapPending = true;
    int ctrlLeft = 0;

    // smoothed (control-rate) values and per-sample ramps
    float fbS = 0.4f, ppS = 0, widthS = 1, diffS = 0, ageS = 0.3f, wowS = 0.2f;
    float logLc = std::log (120.0f), logHc = std::log (6000.0f);
    Ramp fbRamp, ppRamp, widthRamp, apgRamp, rotC, rotS;
    float rotCT = 1.0f, rotST = 0.0f;
    float cGain = 0, cTone = 0, cSlow = 0, cWow = 0;
    double glidePos = 0, glideRate = 0;
    float envRel = 0;

    // derived coefficients (recomputed only when their inputs change)
    struct Cache { float pp = -1.0f, logLc = -1.0f, logHc = -1.0f, age = -1.0f, wow = -1.0f; } cache;
    Biquad hpDesign;
    float lpA = 0;
    float satK = 0, satKB = 0, satTB = 0, satNorm = 1;
    bool satOn = false;
    float hissAmp = 0;
    float wowSec = 0, flutSec = 0;

    Lfo wowA, wowB, flutA, flutB, flutAmp;
};
} // namespace charm
