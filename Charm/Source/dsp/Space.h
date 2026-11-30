#pragma once

// CHARM - Space: 8-line feedback delay network reverb with shimmer (wet output only).
//
//   in -> lowCut HP -> pre-delay (crossfaded integer taps) -> (+ shimmer return) -> 4 allpass diffusers / channel
//      -> FDN: 8 modulated delay lines (cubic Hermite reads) -> per-line damping one-pole (Jot) -> permuted
//         Householder matrix -> back into the lines
//      -> stereo taps (orthogonal +-1 sign vectors) -> level normalisation -> M/S width -> out
//   shimmer: FDN output -> anti-alias LP -> 2-head Hann granular pitch shifter -> 300 Hz HP -> gain
//            -> soft limiter -> added to the diffuser input (so each pass is shifted again: the octave cascade).
//
// Pure C++17, header-only, no allocation / locks / IO in process(). All parameters are smoothed.

#include "Common.h"

namespace charm
{
class Space
{
public:
    struct Params
    {
        float size = 0.5f;            // 0..1 (room .. hall .. cathedral), scales delay lengths
        float decay = 2.5f;           // RT60 seconds 0.2..20
        float damping = 0.5f;         // 0..1 HF decay faster (frequency-dependent RT)
        float preDelay = 0.02f;       // seconds 0..0.25
        float diffusion = 0.7f;       // 0..1 input diffusion (allpass cascade)
        float modulation = 0.3f;      // 0..1 chorusing of the tail (kills metallic ringing)
        float shimmer = 0.0f;         // 0..1 pitch-shifted feedback amount
        float shimmerInterval = 12.0f;// semitones (+12, +7, +19, -12 ...), fractional allowed, clamped to +-24
        float lowCut = 150.0f;        // Hz on the input (20..2000)
        float width = 1.0f;           // 0..1
    };

    static constexpr int kLines = 8;

    //==================================================================================================
    /** Fractional delay line, power-of-two ring, cubic Hermite read. The delay is passed as a double so the
        fractional part keeps full precision even for long lines at 192 kHz (a float delay of ~20000
        samples only resolves 1/512 sample, which would turn slow modulation into stair-steps). */
    struct FracDelay
    {
        std::vector<float> buf;
        int size = 0, mask = 0, write = 0;

        void prepare (int maxDelay)
        {
            size = 1;
            while (size < maxDelay + 8) size <<= 1;
            buf.assign ((size_t) size, 0.0f);
            mask = size - 1;
            write = 0;
        }
        void reset() noexcept { std::fill (buf.begin(), buf.end(), 0.0f); write = 0; }
        double maxDelay() const noexcept { return (double) (size - 4); }
        void push (float x) noexcept { buf[(size_t) write] = x; write = (write + 1) & mask; }

        /** Sample pushed `d` pushes ago (the latest push is d == 1). d >= 2 so all 4 taps are written. */
        float read (double d) const noexcept
        {
            d = d < 2.0 ? 2.0 : (d > maxDelay() ? maxDelay() : d);
            const int di = (int) d;                            // d > 0: truncation == floor
            const float f = 1.0f - (float) (d - (double) di);  // position = (write-di-1) + f, f in (0, 1]
            const int i0 = write - di - 1 + size;              // + size keeps the index positive
            const float xm1 = buf[(size_t) ((i0 - 1) & mask)];
            const float x0  = buf[(size_t) (i0 & mask)];
            const float x1  = buf[(size_t) ((i0 + 1) & mask)];
            const float x2  = buf[(size_t) ((i0 + 2) & mask)];
            // Catmull-Rom / cubic Hermite (same kernel as charm::DelayLine)
            const float c1 = 0.5f * (x1 - xm1);
            const float c2 = xm1 - 2.5f * x0 + 2.0f * x1 - 0.5f * x2;
            const float c3 = 0.5f * (x2 - xm1) + 1.5f * (x0 - x1);
            return ((c3 * f + c2) * f + c1) * f + x0;
        }
        float readInt (int d) const noexcept { return buf[(size_t) ((write - d + size) & mask)]; }
    };

    //==================================================================================================
    /** Granular pitch shifter: two read heads sweep a delay buffer with slope (1 - ratio) samples per
        sample, so each head plays the input back at `ratio` times its speed. Each head restarts every grain
        (80 ms) and is faded by a Hann window; the two heads are half a grain apart, and since
        sin^2(pi p) + sin^2(pi (p + 1/2)) == 1 the crossfade has exactly constant gain.
        Public so the shimmer path can be measured on its own (tests). */
    class GrainShifter
    {
    public:
        static constexpr double kMinRatio = 0.25, kMaxRatio = 4.0;   // -24 .. +24 semitones

        void prepare (double sampleRate, double grainSeconds = 0.08)
        {
            grain = std::max (16.0, grainSeconds * sampleRate);
            inc = 1.0 / grain;
            buf.prepare ((int) std::ceil (grain * (kMaxRatio - 1.0) + kMargin + 8.0));
            reset();
        }
        /** Clears the buffer; `phase` (0..1) offsets the grain clock (used to decorrelate L and R). */
        void reset (double phase = 0.0) noexcept { buf.reset(); p = phase - std::floor (phase); }
        void push (float x) noexcept { buf.push (x); }

        float process (float x, float ratio) noexcept
        {
            buf.push (x);
            const double r = ratio < kMinRatio ? kMinRatio : (ratio > kMaxRatio ? kMaxRatio : (double) ratio);
            // Head delay d(p) = base + span * p, p rising 0 -> 1 over one grain (grain samples):
            //   dd/dn = span / grain = 1 - r  -> read pointer advances r samples per output sample.
            // base keeps d >= kMargin for r > 1 (d falls from margin + grain (r-1) down to the margin).
            const double base = kMargin + grain * (r > 1.0 ? r - 1.0 : 0.0);
            const double span = grain * (1.0 - r);
            double p2 = p + 0.5;
            if (p2 >= 1.0) p2 -= 1.0;
            const float y1 = buf.read (base + span * p);
            const float y2 = buf.read (base + span * p2);
            const float w1 = hann (p);       // head 2 window is 1 - w1 (see class comment)
            p += inc;
            if (p >= 1.0) p -= 1.0;
            return y2 + w1 * (y1 - y2);
        }

        double grainSamples() const noexcept { return grain; }

    private:
        static constexpr double kMargin = 3.0;
        /** sin^2(pi p) with Bhaskara's sine approximation: exact 0 at p = 0 and exact 1 at p = 1/2, zero slope
            at the grain boundary (0.16 % max error, irrelevant since the complementary window is 1 - w). */
        static float hann (double p) noexcept
        {
            const float q = (float) (p * (1.0 - p));
            const float s = 16.0f * q / (5.0f - 4.0f * q);
            return s * s;
        }
        FracDelay buf;
        double grain = 3840.0, inc = 1.0 / 3840.0, p = 0.0;
    };

    //==================================================================================================
    void prepare (double sampleRate, int maxBlockSize)
    {
        (void) maxBlockSize;   // process() handles any block length
        sr = (float) std::max (8000.0, sampleRate);
        srScale = sr / 48000.0f;

        const float maxLen = kBaseLen[kLines - 1] * kMaxScale * srScale + kModDepth * srScale + 16.0f;
        for (auto& l : lines) l.prepare ((int) std::ceil (maxLen));

        for (int i = 0; i < kLines; ++i) loopAp[i].prepare (std::max (2, (int) std::lround (kLoopApMs[i] * 0.001f * sr)));
        preL.prepare ((int) std::ceil (0.25f * sr) + 4);
        preR.prepare ((int) std::ceil (0.25f * sr) + 4);

        for (int s = 0; s < kDiffStages; ++s)
        {
            apL[s].prepare (std::max (2, (int) std::lround (kApMsL[s] * 0.001f * sr)));
            apR[s].prepare (std::max (2, (int) std::lround (kApMsR[s] * 0.001f * sr)));
        }

        shiftL.prepare (sr);
        shiftR.prepare (sr);
        shHpL.set (Biquad::Type::highpass, 300.0f, 0.7071f, 0.0f, sr);
        shHpR = shHpL;

        // control-rate one-pole smoothing coefficients (per kCtrl-sample tick)
        const float tickRate = sr / (float) kCtrl;
        auto coef = [tickRate] (float tau) { return 1.0f - std::exp (-1.0f / (tau * tickRate)); };
        cFast = coef (0.03f);
        cMed  = coef (0.06f);
        cSize = coef (0.12f);
        cPitch = coef (0.08f);
        cosRef = std::cos (kTwoPi * std::min (kDampRefHz, 0.45f * sr) / sr);
        shAtk = std::exp (-1.0f / (0.002f * sr));
        shRel = std::exp (-1.0f / (0.300f * sr));
        xfadeInc = 1.0f / std::max (1.0f, kPreXfadeSec * sr);

        prepared = true;
        reset();
    }

    /** Clears all audio state and snaps every smoothed parameter to the current target on the next block. */
    void reset() noexcept
    {
        if (! prepared) return;
        for (auto& l : lines) l.reset();
        for (auto& a : loopAp) a.reset();
        preL.reset(); preR.reset();
        for (int s = 0; s < kDiffStages; ++s) { apL[s].reset(); apR[s].reset(); }
        hpL.reset(); hpR.reset();
        shiftL.reset (0.0); shiftR.reset (0.25);
        shLpL.reset(); shLpR.reset(); shHpL.reset(); shHpR.reset();
        shimRetL = shimRetR = 0.0f; shEnv = 0.0f;
        for (int i = 0; i < kLines; ++i)
        {
            lp[i] = 0.0f;
            sinLfo[i] = Lfo(); driftLfo[i] = Lfo();
            sinLfo[i].setRate (kModHz[i], sr / (float) kCtrl);
            sinLfo[i].setPhase ((float) i / (float) kLines);
            driftLfo[i].setRate (kDriftHz[i], sr / (float) kCtrl);
            driftLfo[i].rng = Rng (0x51ED270Bu + 7919u * (uint32_t) i);
        }
        pdFading = false; pdMix = 0.0f;
        ctrlLeft = 0;
        needsSnap = true;
    }

    /** Stores the targets (audio-thread safe, no allocation). Values are clamped; NaN falls back to defaults. */
    void setParams (const Params& p) noexcept
    {
        const Params d;
        target.size            = safe (p.size, 0.0f, 1.0f, d.size);
        target.decay           = safe (p.decay, 0.2f, 20.0f, d.decay);
        target.damping         = safe (p.damping, 0.0f, 1.0f, d.damping);
        target.preDelay        = safe (p.preDelay, 0.0f, 0.25f, d.preDelay);
        target.diffusion       = safe (p.diffusion, 0.0f, 1.0f, d.diffusion);
        target.modulation      = safe (p.modulation, 0.0f, 1.0f, d.modulation);
        target.shimmer         = safe (p.shimmer, 0.0f, 1.0f, d.shimmer);
        target.shimmerInterval = safe (p.shimmerInterval, -24.0f, 24.0f, d.shimmerInterval);
        target.lowCut          = safe (p.lowCut, 20.0f, 2000.0f, d.lowCut);
        target.width           = safe (p.width, 0.0f, 1.0f, d.width);
    }
    const Params& getParams() const noexcept { return target; }

    void process (const float* inL, const float* inR, float* outL, float* outR, int numSamples) noexcept
    {
        if (! prepared)
        {
            for (int i = 0; i < numSamples; ++i) outL[i] = outR[i] = 0.0f;
            return;
        }
        int done = 0;
        while (done < numSamples)
        {
            if (ctrlLeft == 0) { updateControl(); ctrlLeft = kCtrl; }
            const int m = std::min (numSamples - done, ctrlLeft);
            render (inL + done, inR + done, outL + done, outR + done, m);
            ctrlLeft -= m;
            done += m;
        }
    }

    /** Shimmer interval in semitones -> playback ratio. */
    static float semitonesToRatio (float semitones) noexcept { return std::exp2 (semitones / 12.0f); }

    /** Delay-line length of line i (samples, without modulation) for a given size and rate (introspection). */
    static float lineLength (int i, float size, float sampleRate) noexcept
    {
        return kBaseLen[std::min (std::max (i, 0), kLines - 1)] * sizeToScale (size) * sampleRate / 48000.0f;
    }

private:
    //==================================================================================================
    /** Schroeder allpass with an integer delay (diffusers are not modulated, so no interpolation cost). */
    struct IntAllpass
    {
        std::vector<float> buf;
        int size = 0, mask = 0, write = 0, delay = 2;
        void prepare (int d)
        {
            delay = d;
            size = 1;
            while (size < d + 2) size <<= 1;
            buf.assign ((size_t) size, 0.0f);
            mask = size - 1;
            write = 0;
        }
        void reset() noexcept { std::fill (buf.begin(), buf.end(), 0.0f); write = 0; }
        float process (float x, float g) noexcept
        {
            const float v = buf[(size_t) ((write - delay + size) & mask)];
            const float w = sanitize (x + g * v);
            buf[(size_t) write] = w;
            write = (write + 1) & mask;
            return v - g * w;     // H(z) = (z^-D - g) / (1 - g z^-D), |H| == 1
        }
    };

    static float safe (float v, float lo, float hi, float def) noexcept
    {
        return std::isfinite (v) ? clampf (v, lo, hi) : def;
    }

    /** Size 0..1 -> delay-length scale 0.42 .. 1 .. 2.38 (exponential, so equal knob steps sound equal). */
    static float sizeToScale (float size) noexcept { return std::exp2 (2.5f * (clampf (size, 0.0f, 1.0f) - 0.5f)); }

    //==================================================================================================
    void updateControl() noexcept
    {
        const bool snap = needsSnap;
        needsSnap = false;
        auto smooth = [snap] (float& v, float t, float c) { v = snap ? t : v + (t - v) * c; };

        smooth (sm.size, target.size, cSize);
        smooth (sm.logDecay, std::log (target.decay), cFast);
        smooth (sm.damping, target.damping, cMed);
        smooth (sm.diffusion, target.diffusion, cMed);
        smooth (sm.modulation, target.modulation, cMed);
        smooth (sm.shimmer, target.shimmer, cMed);
        smooth (sm.interval, target.shimmerInterval, cPitch);
        smooth (sm.logLowCut, std::log (target.lowCut), cMed);
        smooth (sm.width, target.width, cMed);

        const float K = (float) kCtrl;
        const float invK = 1.0f / K;

        // ---- size: smoothed, then slew-limited in log domain so the longest line never changes its length
        // faster than kMaxSlew samples/sample (bounds the Doppler pitch bend of a size sweep to ~2 %).
        const float logScaleTarget = std::log (sizeToScale (sm.size));
        if (snap) logScale = logScaleTarget;
        else
        {
            const float longest = kBaseLen[kLines - 1] * std::exp (logScale) * srScale;
            const float maxStep = kMaxSlew * K / longest;
            logScale += clampf (logScaleTarget - logScale, -maxStep, maxStep);
        }
        const float scale = std::exp (logScale);

        // ---- per-line delay, attenuation and damping
        const float T60 = std::exp (sm.logDecay);
        const float depth = sm.modulation * kModDepth * srScale;
        // Damping: RT60 at the reference frequency = T60 * hfRatio (low/mid RT60 stays at T60).
        const float hfRatio = 1.0f / (1.0f + 6.0f * sm.damping * std::sqrt (sm.damping));
        const float hfExtra = 1.0f / hfRatio - 1.0f;   // (1/T_hf - 1/T0) * T0
        float meanLen = 0.0f;

        for (int i = 0; i < kLines; ++i)
        {
            const float len = kBaseLen[i] * scale * srScale;
            meanLen += len;

            // slow modulation of the read position: mostly sine (incommensurate rates 0.1..1.2 Hz), a little
            // smoothed random drift so the pattern never repeats exactly.
            const float mod = depth * (0.75f * sinLfo[i].sine() + 0.25f * driftLfo[i].drift());
            const double dNew = (double) len + (double) mod;

            // Per-pass amplitude for RT60: g = 10^(-3 len / (sr T60)) = exp(-ln(1000) len / (sr T60)).
            const float loopLen = len + (float) loopAp[i].delay;   // the allpass adds its mean group delay
            const float g = std::exp (-6.907755f * loopLen / (sr * T60));

            // Jot damping: H_i(z) = g (1 - b) / (1 - b z^-1). DC gain g realises T60 exactly; b is chosen so the
            // extra power loss per pass at w_ref is L = 10^(-6 len hfExtra / (sr T60)), i.e. RT(w_ref) = T60 hfRatio
            // for every line regardless of its length.  |H/g|^2 = (1-b)^2 / (1 - 2 b cos w + b^2) = L
            //   ->  b^2 - 2 A b + 1 = 0,  A = (1 - L cos w) / (1 - L),  b = A - sqrt(A^2 - 1)  (root inside |b|<1).
            float b = 0.0f;
            if (hfExtra > 1.0e-5f)
            {
                const float L = std::max (std::pow (10.0f, -0.6f * loopLen * hfExtra / (sr * T60)), kMinHfLoss);
                if (L < 0.9999999f)
                {
                    const float A = (1.0f - L * cosRef) / (1.0f - L);
                    b = A - std::sqrt (std::max (0.0f, A * A - 1.0f));
                    b = clampf (b, 0.0f, 0.97f);
                }
            }
            const float ga = g * (1.0f - b);

            if (snap) { dCur[i] = dNew; gaCur[i] = ga; bCur[i] = b; dInc[i] = 0.0; gaInc[i] = bInc[i] = 0.0f; }
            else
            {
                dCur[i] = dTgt[i]; gaCur[i] = gaTgt[i]; bCur[i] = bTgt[i];   // land exactly on the last target
                dInc[i] = (dNew - dCur[i]) / (double) kCtrl;
                gaInc[i] = (ga - gaCur[i]) * invK;
                bInc[i] = (b - bCur[i]) * invK;
            }
            dTgt[i] = dNew; gaTgt[i] = ga; bTgt[i] = b;
        }
        meanLen /= (float) kLines;

        // ---- wet level normalisation. Steady-state energy gain of the tank ~ 1 / (1 - g^2) (g of the mean line).
        // We compensate half of it in dB: long decays still sound bigger, but the level range from 0.2 s to 20 s
        // shrinks from ~20 dB to ~8 dB, which keeps MAGIC sweeps and the loudness matcher well-behaved.
        const float gm2 = std::exp (-2.0f * 6.907755f * meanLen / (sr * T60));
        const float outGain = kOutCal * std::sqrt (std::sqrt (1.0f - gm2));

        // ---- width (M/S) with power compensation for a decorrelated tail: |L|^2 = (1 + w^2)/2 * P
        const float comp = std::sqrt (2.0f / (1.0f + sm.width * sm.width));
        const float diffG = sm.diffusion;
        const float shimG = sm.shimmer * kShimmerFeedback;
        const float ratio = semitonesToRatio (sm.interval);

        setRamp (ogCur, ogInc, ogTgt, outGain, snap);
        setRamp (mgCur, mgInc, mgTgt, comp, snap);
        setRamp (sgCur, sgInc, sgTgt, comp * sm.width, snap);
        setRamp (dgCur, dgInc, dgTgt, diffG, snap);
        setRamp (shgCur, shgInc, shgTgt, shimG, snap);
        shimOn = shgTgt > 0.0f || shgCur > 0.0f;
        setRamp (ratioCur, ratioInc, ratioTgt, ratio, snap || ! shimOn);

        // ---- input low cut (2nd-order Butterworth HP), recomputed only while it moves
        const float lowCut = std::exp (sm.logLowCut);
        if (snap || std::abs (lowCut - hpHz) > 0.0005f * hpHz)
        {
            hpHz = lowCut;
            hpL.set (Biquad::Type::highpass, lowCut, 0.7071f, 0.0f, sr);
            hpR.b0 = hpL.b0; hpR.b1 = hpL.b1; hpR.b2 = hpL.b2; hpR.a1 = hpL.a1; hpR.a2 = hpL.a2;
        }

        // ---- shimmer anti-alias LP before the shifter: keep r * f below ~0.42 sr (and the cascade under 10 kHz)
        const float lpHz = std::min (10000.0f, 0.42f * sr / std::max (ratio, 1.0f));
        if (snap || std::abs (lpHz - shLpHz) > 0.002f * shLpHz)
        {
            shLpHz = lpHz;
            shLpL.set (Biquad::Type::lowpass, lpHz, 0.7071f, 0.0f, sr);
            shLpR.b0 = shLpL.b0; shLpR.b1 = shLpL.b1; shLpR.b2 = shLpL.b2; shLpR.a1 = shLpL.a1; shLpR.a2 = shLpL.a2;
        }

        // ---- pre-delay: integer taps; a change starts a short crossfade (no Doppler, no click)
        const int pdTarget = (int) std::lround (target.preDelay * sr);
        if (snap) { pdCur = pdTarget; pdFading = false; }
        else if (! pdFading && pdTarget != pdCur) { pdNext = pdTarget; pdFading = true; pdMix = 0.0f; }
    }

    static void setRamp (float& cur, float& inc, float& tgt, float value, bool snap) noexcept
    {
        if (snap) { cur = tgt = value; inc = 0.0f; return; }
        cur = tgt;
        inc = (value - cur) / (float) kCtrl;
        tgt = value;
    }

    //==================================================================================================
    void render (const float* inL, const float* inR, float* outL, float* outR, int m) noexcept
    {
        for (int k = 0; k < m; ++k)
        {
            // ---- input conditioning
            float xl = hpL.process (sanitize (inL[k]));
            float xr = hpR.process (sanitize (inR[k]));

            // ---- pre-delay (readInt(d + 1) is the sample pushed d samples before the latest)
            preL.push (xl);
            preR.push (xr);
            float ul = preL.readInt (pdCur + 1), ur = preR.readInt (pdCur + 1);
            if (pdFading)
            {
                pdMix += xfadeInc;
                const float w = smoothstep (pdMix);
                ul += w * (preL.readInt (pdNext + 1) - ul);
                ur += w * (preR.readInt (pdNext + 1) - ur);
                if (pdMix >= 1.0f) { pdCur = pdNext; pdFading = false; }
            }

            // ---- shimmer return (computed from the previous output sample) and input diffusion
            ul += shimRetL;
            ur += shimRetR;
            dgCur += dgInc;
            for (int s = 0; s < kDiffStages; ++s)
            {
                ul = apL[s].process (ul, dgCur * kApG[s]);
                ur = apR[s].process (ur, dgCur * kApG[s]);
            }

            // ---- FDN: read the modulated taps, damp, mix, write back
            float y[kLines];
            float sum = 0.0f;
            for (int i = 0; i < kLines; ++i)
            {
                dCur[i] += dInc[i];
                gaCur[i] += gaInc[i];
                bCur[i] += bInc[i];
                y[i] = lines[i].read (dCur[i]);
                lp[i] = sanitize (gaCur[i] * y[i] + bCur[i] * lp[i]);
                sum += lp[i];
            }
            // Feedback matrix A = P H, H = I - (2/N) 1 1^T (Householder), P a cyclic 8-permutation (i -> i+3).
            // A is orthogonal (lossless; all decay comes from g_i), costs O(N), and the permutation moves H's
            // 0.75 "self" path to another line, so no line recirculates into itself (no flutter combs).
            const float q = (2.0f / (float) kLines) * sum;
            const float ia = ul * kInNorm, ib = ur * kInNorm;
#ifndef SPACE_MIX
#define SPACE_MIX 3
#endif
#if SPACE_MIX == 100
            { // H4 (x) butterfly
              float a0 = lp[0], a1 = lp[1], a2 = lp[2], a3 = lp[3], b0 = lp[4], b1 = lp[5], b2 = lp[6], b3 = lp[7];
              const float qa = 0.5f * (a0 + a1 + a2 + a3), qb = 0.5f * (b0 + b1 + b2 + b3);
              a0 -= qa; a1 -= qa; a2 -= qa; a3 -= qa; b0 -= qb; b1 -= qb; b2 -= qb; b3 -= qb;
              const float r = 0.70710678f;
              float m[8] = { r*(a0+b0), r*(a0-b0), r*(a1+b1), r*(a1-b1), r*(a2+b2), r*(a2-b2), r*(a3+b3), r*(a3-b3) };
              for (int i = 0; i < kLines; ++i) lines[i].push (m[(i + 3) & 7] + kInA[i] * ia + kInB[i] * ib);
            }
            (void) q;
#else
            for (int i = 0; i < kLines; ++i)
                lines[i].push (loopAp[i].process (lp[(i + SPACE_MIX) & (kLines - 1)] - q + kInA[i] * ia + kInB[i] * ib, kLoopApG));
#endif

            // ---- stereo output. Main taps: line outputs with two orthogonal sign vectors (Hadamard rows 3, 4).
            // Extra taps inside each line (at a different fraction of its length for L and R): 3x the echo
            // density, an earlier onset, and the line-length periodicity that a single-tap FDN shows in its
            // autocorrelation is spread over many more lags (no audible flutter).
            float wl = 0.0f, wr = 0.0f;
            for (int i = 0; i < kLines; ++i)
            {
                wl += kOutA[i] * y[i] + kTapSignL[i] * lines[i].read (kTapFracL[i] * dCur[i]);
                wr += kOutB[i] * y[i] + kTapSignR[i] * lines[i].read (kTapFracR[i] * dCur[i]);
            }
            ogCur += ogInc;
            const float og = ogCur * kOutNorm;
            wl *= og;
            wr *= og;

            // ---- shimmer: shift the wet output and feed it back into the tank input
            const float sl = shLpL.process (wl), sr2 = shLpR.process (wr);
            if (shimOn)
            {
                ratioCur += ratioInc;
                shgCur += shgInc;
                const float zl = shHpL.process (shiftL.process (sl, ratioCur)) * shgCur;
                const float zr = shHpR.process (shiftR.process (sr2, ratioCur)) * shgCur;
                // soft limiter on the return: peak envelope (2 ms attack, 300 ms release) -> gain <= threshold,
                // then a tanh-style clip as a backstop. Keeps shimmer 1 + decay 20 s (loop gain > 1) bounded.
                const float pk = std::max (std::abs (zl), std::abs (zr));
                shEnv = sanitize (pk > shEnv ? pk + (shEnv - pk) * shAtk : pk + (shEnv - pk) * shRel);
                const float lim = shEnv > kShimmerThreshold ? kShimmerThreshold / shEnv : 1.0f;
                shimRetL = kShimmerClip * fastTanh (zl * lim * (1.0f / kShimmerClip));
                shimRetR = kShimmerClip * fastTanh (zr * lim * (1.0f / kShimmerClip));
            }
            else
            {
                shiftL.push (sl);
                shiftR.push (sr2);
                shimRetL = shimRetR = 0.0f;
            }

            // ---- width (M/S)
            mgCur += mgInc;
            sgCur += sgInc;
            const float mid = 0.5f * (wl + wr), side = 0.5f * (wl - wr);
            outL[k] = mgCur * mid + sgCur * side;
            outR[k] = mgCur * mid - sgCur * side;
        }
    }

    //==================================================================================================
    static constexpr int kCtrl = 32;            // control-rate period (samples); everything is ramped per sample
    static constexpr int kDiffStages = 4;
    // Line lengths at 48 kHz for size 0.5: primes spaced geometrically over ~1.1 octaves (23 .. 51 ms).
#ifdef SPACE_BASELEN_MUTABLE
    static inline float kBaseLen[kLines] = { 1103.0f, 1231.0f, 1381.0f, 1549.0f, 1733.0f, 1949.0f, 2179.0f, 2441.0f };
#else
    static constexpr float kBaseLen[kLines] = { 1103.0f, 1231.0f, 1381.0f, 1549.0f, 1733.0f, 1949.0f, 2179.0f, 2441.0f };
#endif
    static constexpr float kMaxScale = 2.3784142f;    // sizeToScale (1)
    static constexpr float kModDepth = 8.0f;          // samples at 48 kHz for modulation 1
    static constexpr float kModHz[kLines]   = { 0.11f, 0.17f, 0.23f, 0.31f, 0.43f, 0.59f, 0.83f, 1.13f };
    static constexpr float kDriftHz[kLines] = { 0.37f, 0.29f, 0.53f, 0.41f, 0.67f, 0.47f, 0.61f, 0.33f };
    static constexpr float kMaxSlew = 0.02f;          // samples/sample length change of the longest line
    // Diffusers (Dattorro-style gains, scaled by diffusion); L/R lengths differ so a mono input decorrelates.
    static constexpr float kApMsL[kDiffStages] = { 3.53f, 5.27f, 8.11f, 12.43f };
    static constexpr float kApMsR[kDiffStages] = { 3.89f, 5.71f, 7.63f, 13.37f };
    static constexpr float kApG[kDiffStages]   = { 0.75f, 0.75f, 0.625f, 0.625f };
    // Input/output sign vectors: Hadamard rows 1..4 (mutually orthogonal and orthogonal to the all-ones
    // eigenvector of the Householder matrix).
    static constexpr float kInA[kLines]  = { 1, -1,  1, -1,  1, -1,  1, -1 };
    static constexpr float kInB[kLines]  = { 1,  1, -1, -1,  1,  1, -1, -1 };
    static constexpr float kOutA[kLines] = { 1, -1, -1,  1,  1, -1, -1,  1 };
    static constexpr float kOutB[kLines] = { 1,  1,  1,  1, -1, -1, -1, -1 };
    // Internal output taps (fraction of the line length) and their signs (Hadamard rows 5 and 6).
    static constexpr double kTapFracL[kLines] = { 0.53, 0.29, 0.71, 0.41, 0.17, 0.63, 0.37, 0.83 };
    static constexpr double kTapFracR[kLines] = { 0.31, 0.67, 0.23, 0.79, 0.47, 0.19, 0.59, 0.43 };
    static constexpr float kTapSignL[kLines] = { 1, -1,  1, -1, -1,  1, -1,  1 };
    static constexpr float kTapSignR[kLines] = { 1,  1, -1, -1, -1, -1,  1,  1 };
    static constexpr float kInNorm = 0.35355339f;     // 1/sqrt(8)
    static constexpr float kOutNorm = 0.25f;          // 1/sqrt(16 taps per channel)
    static constexpr float kOutCal = 1.0f;
    static constexpr float kDampRefHz = 6000.0f;
    static constexpr float kMinHfLoss = 0.0158f;      // at most -18 dB extra HF loss per pass
    static constexpr float kShimmerFeedback = 0.6f;
    static constexpr float kShimmerThreshold = 0.25f;
    static constexpr float kShimmerClip = 0.6f;
    static constexpr float kPreXfadeSec = 0.04f;

    struct Smoothed
    {
        float size = 0.5f, logDecay = 0.9163f, damping = 0.5f, diffusion = 0.7f, modulation = 0.3f;
        float shimmer = 0.0f, interval = 12.0f, logLowCut = 5.01f, width = 1.0f;
    };

    Params target;
    Smoothed sm;
    float sr = 48000.0f, srScale = 1.0f;
    float cFast = 0.1f, cMed = 0.1f, cSize = 0.1f, cPitch = 0.1f, cosRef = 0.7f;
    bool prepared = false, needsSnap = true;
    int ctrlLeft = 0;

    std::array<FracDelay, kLines> lines;
    double dCur[kLines] {}, dInc[kLines] {}, dTgt[kLines] {};
    float gaCur[kLines] {}, gaInc[kLines] {}, gaTgt[kLines] {};
    float bCur[kLines] {}, bInc[kLines] {}, bTgt[kLines] {};
    float lp[kLines] {};
    Lfo sinLfo[kLines], driftLfo[kLines];
    float logScale = 0.0f;

    FracDelay preL, preR;
    int pdCur = 0, pdNext = 0;
    bool pdFading = false;
    float pdMix = 0.0f, xfadeInc = 0.01f;

    IntAllpass apL[kDiffStages], apR[kDiffStages];
    IntAllpass loopAp[kLines];
#ifndef SPACE_LOOPG
#define SPACE_LOOPG 0.5f
#endif
    static constexpr float kLoopApG = SPACE_LOOPG;
    static constexpr float kLoopApMs[kLines] = { 2.11f, 3.07f, 1.63f, 3.71f, 2.53f, 4.19f, 1.87f, 2.89f };
    Biquad hpL, hpR;
    float hpHz = 150.0f;

    GrainShifter shiftL, shiftR;
    Biquad shLpL, shLpR, shHpL, shHpR;
    float shLpHz = 10000.0f;
    float shimRetL = 0.0f, shimRetR = 0.0f, shEnv = 0.0f, shAtk = 0.9f, shRel = 0.999f;
    bool shimOn = false;

    float ogCur = 1, ogInc = 0, ogTgt = 1;
    float mgCur = 1, mgInc = 0, mgTgt = 1;
    float sgCur = 1, sgInc = 0, sgTgt = 1;
    float dgCur = 0.7f, dgInc = 0, dgTgt = 0.7f;
    float shgCur = 0, shgInc = 0, shgTgt = 0;
    float ratioCur = 2, ratioInc = 0, ratioTgt = 2;
};
} // namespace charm
