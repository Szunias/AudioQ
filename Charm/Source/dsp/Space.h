#pragma once

// CHARM - Space: 8-line feedback delay network reverb with shimmer (wet output only).
//
//   in -> lowCut HP -> pre-delay (crossfaded integer taps) -> (+ shimmer return) -> 4 allpass diffusers / channel
//      -> FDN: 8 modulated delay lines (cubic Hermite reads) -> per-line damping one-pole (Jot) -> permuted
//         Householder matrix -> per-line in-loop allpass -> back into the lines
//      -> stereo taps (main + one internal tap per line, orthogonal sign vectors) -> level normalisation
//      -> M/S width -> out
//   shimmer: wet output -> anti-alias LP -> 2-head Hann granular pitch shifter -> 300 Hz HP -> gain
//            -> soft limiter -> added to the diffuser input (each pass is shifted again: the octave cascade).
//
// Pure C++17, header-only, no allocation / locks / IO in process(). Every parameter is smoothed.

#include "Common.h"

namespace charm
{
class Space
{
public:
    struct Params
    {
        float size = 0.5f;             // 0..1 (room .. hall .. cathedral), scales delay lengths
        float decay = 2.5f;            // RT60 seconds 0.2..20
        float damping = 0.5f;          // 0..1 HF decay faster (frequency-dependent RT)
        float preDelay = 0.02f;        // seconds 0..0.25
        float diffusion = 0.7f;        // 0..1 input diffusion (allpass cascade)
        float modulation = 0.3f;       // 0..1 chorusing of the tail (kills metallic ringing)
        float shimmer = 0.0f;          // 0..1 pitch-shifted feedback amount
        float shimmerInterval = 12.0f; // semitones (+12, +7, +19, -12 ...), fractional allowed, clamped to +-24
        float lowCut = 150.0f;         // Hz on the input (clamped 20..2000)
        float width = 1.0f;            // 0..1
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

        /** Sample pushed `d` pushes ago (the latest push is d == 1). Clamped to d >= 2 so all 4 taps exist.
            For an integer d the result is exactly that sample (no interpolation error). */
        float read (double d) const noexcept
        {
            d = d < 2.0 ? 2.0 : (d > maxDelay() ? maxDelay() : d);
            const int di = (int) d;                            // d > 0: truncation == floor
            const float f = 1.0f - (float) (d - (double) di);  // position = (write - di - 1) + f, f in (0, 1]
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
        (80 ms) under a Hann window; the heads are half a grain apart and, because
        sin^2(pi p) + sin^2(pi (p + 1/2)) == 1, the crossfade has exactly constant gain.

        Splice alignment (WSOLA-style): when a head restarts (its window is exactly 0, so this is click-free)
        its start position may move back by up to 12 ms; the offset with the highest normalised
        cross-correlation against what the other (full-volume) head is playing is chosen. Periodic material
        then crossfades in phase: a sine comes out as one clean line at ratio * f instead of a comb of
        lines spaced by the grain rate around it (the classic "rough" granular shimmer).
        Public so the shimmer path can be measured on its own (tests). */
    class GrainShifter
    {
    public:
        static constexpr double kMinRatio = 0.25, kMaxRatio = 4.0;   // -24 .. +24 semitones

        void prepare (double sampleRate, double grainSeconds = 0.08)
        {
            grain = std::max (16.0, grainSeconds * sampleRate);
            inc = 1.0 / grain;
            searchMax = std::max (1, (int) std::lround (0.012 * sampleRate));
            win = std::max (8, (int) std::lround (0.005 * sampleRate));
            step = std::max (1, (int) std::lround (sampleRate / 12000.0));
            ref.assign ((size_t) win, 0.0f);
            lin.assign ((size_t) (searchMax + win + 1), 0.0f);
            buf.prepare ((int) std::ceil (grain * (kMaxRatio - 1.0) + kMargin + win + searchMax + 8.0));
            reset();
        }
        /** Clears the buffer; `phase` (0..1) offsets the grain clock (used to decorrelate L and R). */
        void reset (double phase = 0.0, bool clearAudio = true) noexcept
        {
            if (clearAudio) buf.reset(); else buf.write = 0;
            p = phase - std::floor (phase);
            off[0] = off[1] = 0.0;
            restart[0] = restart[1] = false;
        }
        void push (float x) noexcept { buf.push (x); }
        void collectAudioBuffers (ClearSpans& c) { c.add (buf.buf); c.add (ref); c.add (lin); }

        float process (float x, float ratio) noexcept
        {
            buf.push (x);
            const double r = ratio < kMinRatio ? kMinRatio : (ratio > kMaxRatio ? kMaxRatio : (double) ratio);
            // Head delay d(p) = base + offset + span * p with p rising 0 -> 1 over one grain (`grain` samples):
            //   dd/dn = span / grain = 1 - r  -> the read pointer advances r samples per output sample.
            // For r > 1 the delay falls by grain (r - 1) over the grain; for r < 1 it rises by grain (1 - r).
            // `base` keeps every read (and the alignment window behind it) inside the written buffer.
            const double base = kMargin + (double) win + grain * (r > 1.0 ? r - 1.0 : 0.0);
            const double span = grain * (1.0 - r);
            double p2 = p + 0.5;
            if (p2 >= 1.0) p2 -= 1.0;
            if (restart[0]) { off[0] = align (base + span * p, base + off[1] + span * p2, span); restart[0] = false; }
            if (restart[1]) { off[1] = align (base + span * p2, base + off[0] + span * p, span); restart[1] = false; }
            const float y1 = buf.read (base + off[0] + span * p);
            const float y2 = buf.read (base + off[1] + span * p2);
            const float w1 = hann (p);       // head 2's window is 1 - w1 (see class comment)
            const double pOld = p;
            p += inc;
            if (p >= 1.0) { p -= 1.0; restart[0] = true; }               // head 1 window reached 0
            if (pOld < 0.5 && p >= 0.5) restart[1] = true;               // head 2 window reached 0
            return y2 + w1 * (y1 - y2);
        }

        double grainSamples() const noexcept { return grain; }
        /** At ratio 1 the output is the input delayed by this many samples (alignment is off at unison). */
        int unityLatency() const noexcept { return (int) kMargin + win - 1; }

    private:
        /** Offset o in [0, searchMax] (samples, further into the past) for a head starting at delay `startDelay`,
            maximising sum x_other[m] x_new[m] / sqrt(sum x_new[m]^2) over a 5 ms window of the input that both
            heads will read next. Coarse search on a ~12 kHz grid, then refined at full resolution. With r ~ 1
            the splice drift |span| is tiny, so the range shrinks to it (ratio 1 stays perfectly transparent).
            Runs twice per grain and channel (~10k multiply-adds each). */
        double align (double startDelay, double otherDelay, double span) noexcept
        {
            const int range = std::min (searchMax, (int) std::abs (span));
            if (range < step) return 0.0;
            const int d0 = (int) std::lround (startDelay), dOther = (int) std::lround (otherDelay);
            // Linearise: lin[j] is the sample at delay d0 + range - j, so candidate o, tap m sits at lin[range - o + m].
            for (int j = 0; j < range + win; ++j) lin[(size_t) j] = buf.readInt (d0 + range - j);
            float refEnergy = 0.0f;
            for (int m = 0; m < win; ++m)
            {
                ref[(size_t) m] = buf.readInt (dOther - m);
                refEnergy += ref[(size_t) m] * ref[(size_t) m];
            }
            if (refEnergy < 1.0e-12f) return 0.0;
            auto score = [this, range] (int o, int mStep)
            {
                const float* c = lin.data() + (range - o);
                const float* r0 = ref.data();
                float xc0 = 0, xc1 = 0, e0 = 1.0e-12f, e1 = 0;   // two independent chains (latency hiding)
                int m = 0;
                for (; m + mStep < win; m += 2 * mStep)
                {
                    xc0 += c[m] * r0[m];                 e0 += c[m] * c[m];
                    xc1 += c[m + mStep] * r0[m + mStep]; e1 += c[m + mStep] * c[m + mStep];
                }
                for (; m < win; m += mStep) { xc0 += c[m] * r0[m]; e0 += c[m] * c[m]; }
                return (xc0 + xc1) / std::sqrt (e0 + e1);
            };
            int best = 0;
            float bestScore = -1.0e30f;
            for (int o = 0; o <= range; o += step)
            {
                const float sc = score (o, step);
                if (sc > bestScore) { bestScore = sc; best = o; }
            }
            const int fineStep = std::max (1, step / 4);
            const int lo = std::max (0, best - step + 1), hi = std::min (range, best + step - 1);
            bestScore = -1.0e30f;
            int fine = best;
            for (int o = lo; o <= hi; ++o)
            {
                const float sc = score (o, fineStep);
                if (sc > bestScore) { bestScore = sc; fine = o; }
            }
            return (double) fine;
        }

        static constexpr double kMargin = 3.0;
        /** sin^2(pi p) via Bhaskara's sine approximation: exactly 0 at p = 0, exactly 1 at p = 1/2, zero slope
            at the grain boundary; 0.16 % max error, harmless because the partner window is exactly 1 - w. */
        static float hann (double p) noexcept
        {
            const float q = (float) (p * (1.0 - p));
            if (q < 1.0e-9f) return 0.0f;   // (s^2 would underflow into a denormal just after a grain wraps)
            const float s = 16.0f * q / (5.0f - 4.0f * q);
            return s * s;
        }
        FracDelay buf;
        std::vector<float> ref, lin;
        double grain = 3840.0, inc = 1.0 / 3840.0, p = 0.0;
        double off[2] { 0.0, 0.0 };
        bool restart[2] { false, false };
        int searchMax = 576, win = 240, step = 4;
    };

    //==================================================================================================
    void prepare (double sampleRate, int maxBlockSize)
    {
        (void) maxBlockSize;   // process() handles any block length
        sr = (float) std::max (8000.0, sampleRate);
        srScale = sr / 48000.0f;

        const float maxLen = kBaseLen[kLines - 1] * kMaxScale * srScale + kModDepth * srScale + 16.0f;
        for (auto& l : lines) l.prepare ((int) std::ceil (maxLen));
        for (int i = 0; i < kLines; ++i)
            loopAp[i].prepare (std::max (2, (int) std::lround (kLoopApMs[i] * 0.001f * sr)));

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

        // control-rate one-pole smoothing coefficients (one step per kCtrl-sample tick)
        const float tickRate = sr / (float) kCtrl;
        auto coef = [tickRate] (float tau) { return 1.0f - std::exp (-1.0f / (tau * tickRate)); };
        cDecay = coef (0.05f);
        cMed   = coef (0.06f);
        cSize  = coef (0.12f);
        cPitch = coef (0.08f);
        cosRef = std::cos (kTwoPi * std::min (kDampRefHz, 0.45f * sr) / sr);
        shAtk = std::exp (-1.0f / (0.002f * sr));
        outAtk = std::exp (-1.0f / (0.005f * sr));
        outRel = std::exp (-1.0f / (0.400f * sr));
        guardDown = 1.0f / (0.010f * sr);
        guardUp = 1.0f / (0.300f * sr);
        shRel = std::exp (-1.0f / (0.300f * sr));
        xfadeInc = 1.0f / std::max (1.0f, kPreXfadeSec * sr);

        prepared = true;
        reset();
    }

    /** Registers the delay memory for an incremental clear (see ClearSpans). Call after prepare(). */
    void collectAudioBuffers (ClearSpans& c)
    {
        for (auto& l : lines) c.add (l.buf);
        for (auto& a : loopAp) c.add (a.buf);
        c.add (preL.buf); c.add (preR.buf);
        for (int s = 0; s < kDiffStages; ++s) { c.add (apL[s].buf); c.add (apR[s].buf); }
        shiftL.collectAudioBuffers (c); shiftR.collectAudioBuffers (c);
    }

    /** Clears all audio state; every smoothed parameter snaps to its current target on the next block.
        clearAudio = false leaves the delay memory to the caller's ClearSpans (process only after it finished). */
    void reset (bool clearAudio = true) noexcept
    {
        if (! prepared) return;
        auto clr = [clearAudio] (auto& d) { if (clearAudio) d.reset(); else d.write = 0; };
        for (auto& l : lines) clr (l);
        for (auto& a : loopAp) clr (a);
        clr (preL); clr (preR);
        for (int s = 0; s < kDiffStages; ++s) { clr (apL[s]); clr (apR[s]); }
        hpL.reset(); hpR.reset();
        shiftL.reset (0.0, clearAudio); shiftR.reset (0.25, clearAudio);
        shLpL.reset(); shLpR.reset(); shHpL.reset(); shHpR.reset();
        shimRetL = shimRetR = 0.0f;
        shEnv = outEnv = 0.0f;
        guard = 1.0f;
        for (int i = 0; i < kLines; ++i)
        {
            lp[i] = 0.0f;
            sinLfo[i] = Lfo();
            driftLfo[i] = Lfo();
            sinLfo[i].setRate (kModHz[i], sr / (float) kCtrl);
            sinLfo[i].setPhase ((float) i / (float) kLines);
            driftLfo[i].setRate (kDriftHz[i], sr / (float) kCtrl);
            driftLfo[i].rng = Rng (0x51ED270Bu + 7919u * (uint32_t) i);
        }
        pdFading = false;
        pdMix = 0.0f;
        ctrlLeft = 0;
        needsSnap = true;
    }

    /** Stores the targets (audio-thread safe, no allocation). Values are clamped; NaN/inf fall back to defaults. */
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
        targetLogDecay  = std::log (target.decay);
        targetLogLowCut = std::log (target.lowCut);
    }
    const Params& getParams() const noexcept { return target; }

    /** Wet output only. outL/outR may alias inL/inR. */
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

    /** Nominal length of FDN line i in samples (without modulation / in-loop allpass) for a size and rate. */
    static float lineLength (int i, float size, float sampleRate) noexcept
    {
        return kBaseLen[std::min (std::max (i, 0), kLines - 1)] * sizeToScale (size) * sampleRate / 48000.0f;
    }

private:
    //==================================================================================================
    /** Schroeder allpass with an integer delay (not modulated, so no interpolation cost). */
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
            const float w = flush (x + g * v);
            buf[(size_t) write] = w;
            write = (write + 1) & mask;
            return v - g * w;     // H(z) = (z^-D - g) / (1 - g z^-D), |H| == 1, mean group delay D
        }
    };

    /** Cheaper sanitize for recursive states fed by already-sanitised input: flushes |v| < 1e-25 (denormal
        guard) and NaN (comparison is false) to 0 with a branch-free compare. */
    static float flush (float v) noexcept { return std::abs (v) > 1.0e-25f ? v : 0.0f; }
    /** Coarser flush (|v| < 1e-15, i.e. -300 dBFS) for the shimmer path. A fading tail reaches it at 1e-20 ..
        1e-27, and the grain windows, the interpolators and the limiter's tanh multiply such values by small
        weights or by themselves: products below FLT_MIN (denormals, ~100x slower on x86) on every sample. */
    static float flushTiny (float v) noexcept { return std::abs (v) > 1.0e-15f ? v : 0.0f; }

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
        // One-pole smoothing at control rate; lands exactly on the target once within 1e-6 (so "static"
        // can be detected and the per-line coefficient maths skipped).
        auto smooth = [snap] (float& v, float t, float c)
        {
            v = (snap || std::abs (t - v) <= 1.0e-6f * std::max (1.0f, std::abs (t))) ? t : v + (t - v) * c;
        };

        smooth (sm.size, target.size, cSize);
        smooth (sm.logDecay, targetLogDecay, cDecay);
        smooth (sm.damping, target.damping, cMed);
        smooth (sm.diffusion, target.diffusion, cMed);
        smooth (sm.modulation, target.modulation, cMed);
        smooth (sm.shimmer, target.shimmer, cMed);
        smooth (sm.interval, target.shimmerInterval, cPitch);
        smooth (sm.logLowCut, targetLogLowCut, cMed);
        smooth (sm.width, target.width, cMed);

        const float invK = 1.0f / (float) kCtrl;

        // ---- size: smoothed, then slew-limited in the log domain so the longest line never changes length
        // faster than kMaxSlew samples/sample: a size sweep bends the tail's pitch by at most ~3 % (tape-like),
        // instead of the big Doppler warble an unlimited glide gives.
        const float logScaleTarget = 2.5f * 0.6931472f * (sm.size - 0.5f);    // log (sizeToScale (size))
        if (snap) logScale = logScaleTarget;
        else if (! exactlyEqual (logScale, logScaleTarget))
        {
            const float longest = kBaseLen[kLines - 1] * std::exp (logScale) * srScale;
            const float maxStep = kMaxSlew * (float) kCtrl / longest;
            logScale += clampf (logScaleTarget - logScale, -maxStep, maxStep);
        }

        // ---- per-line length, attenuation and damping: only recomputed while size / decay / damping move
        const bool coefsMoving = snap || ! exactlyEqual (logScale, cLogScale) || ! exactlyEqual (sm.logDecay, cLogDecay) || ! exactlyEqual (sm.damping, cDamping);
        if (coefsMoving)
        {
            cLogScale = logScale; cLogDecay = sm.logDecay; cDamping = sm.damping;
            const float scale = std::exp (logScale);
            const float T60 = std::exp (sm.logDecay);
            // Damping: RT60 at the reference frequency = T60 * hfRatio, while the low/mid RT60 stays at T60.
            const float hfRatio = 1.0f / (1.0f + 6.0f * sm.damping * std::sqrt (sm.damping));
            const float hfExtra = 1.0f / hfRatio - 1.0f;   // T0 * (1/T_hf - 1/T0)
            float meanLoop = 0.0f;

            for (int i = 0; i < kLines; ++i)
            {
                const float len = kBaseLen[i] * scale * srScale;
                lineLen[i] = len;

                // Per-pass amplitude for RT60 over the whole loop (line + mean group delay of its allpass):
                //   g = 10^(-3 loop / (sr T60)) = exp(-ln(1000) loop / (sr T60)).
                const float loopLen = len + (float) loopAp[i].delay;
                meanLoop += loopLen;
                const float g = std::exp (-6.907755f * loopLen / (sr * T60));

                // Jot damping: H_i(z) = g (1 - b) / (1 - b z^-1). The DC gain g realises T60 exactly; b is chosen
                // so the extra power loss per pass at w_ref is L = 10^(-6 loop hfExtra / (sr T60)), i.e.
                // RT(w_ref) = T60 * hfRatio on every line regardless of its length:
                //   |H/g|^2 = (1-b)^2 / (1 - 2 b cos w + b^2) = L -> b^2 - 2 A b + 1 = 0, A = (1 - L cos w) / (1 - L)
                //   ->  b = A - sqrt(A^2 - 1)   (the root inside the unit circle; A >= 1 so 0 <= b < 1).
                float b = 0.0f;
                if (hfExtra > 1.0e-5f)
                {
                    const float L = std::max (std::pow (10.0f, -6.0f * loopLen * hfExtra / (sr * T60)), kMinHfLoss);
                    if (L < 0.9999999f)
                    {
                        const float A = (1.0f - L * cosRef) / (1.0f - L);
                        b = clampf (A - std::sqrt (std::max (0.0f, A * A - 1.0f)), 0.0f, 0.97f);
                    }
                }
                lineGa[i] = g * (1.0f - b);
                lineB[i] = b;
            }
            meanLoop /= (float) kLines;

            // ---- wet level normalisation. The tank's steady-state energy gain is ~ 1 / (1 - g^2) (g of the
            // mean loop). Half of it (in dB) is compensated: long decays still sound bigger, but the level
            // range from 0.2 s to 20 s shrinks from ~20 dB to ~8 dB (keeps MAGIC sweeps and auto-gain calm).
            const float gm2 = std::exp (-2.0f * 6.907755f * meanLoop / (sr * T60));
            outGainTarget = kOutCal * std::sqrt (std::sqrt (1.0f - gm2));
        }

        const float depth = sm.modulation * kModDepth * srScale;
        bool tapsMoving = false;
        for (int i = 0; i < kLines; ++i)
        {
            // Slow modulation of the read position: mostly sine (incommensurate rates 0.11..1.13 Hz) plus a
            // little smoothed random drift, so the pattern never repeats. +-8 samples at 48 kHz for modulation 1
            // (max pitch deviation ~2 cents): enough to smear modal ringing, far from audible chorus.
            const float mod = depth * (0.75f * sinLfo[i].sine() + 0.25f * driftLfo[i].drift());
            const double dNew = (double) lineLen[i] + (double) mod;

            // Internal output taps sit at integer positions (exact reads, no interpolation cost); while size
            // moves they glide sample by sample with cubic reads, so there is no zipper.
            const int tl = std::max (2, (int) std::lround (kTapFracL[i] * lineLen[i]));
            const int tr = std::max (2, (int) std::lround (kTapFracR[i] * lineLen[i]));

            if (snap)
            {
                dCur[i] = dNew; dInc[i] = 0.0;
                gaCur[i] = lineGa[i]; bCur[i] = lineB[i]; gaInc[i] = bInc[i] = 0.0f;
                tapLCur[i] = tl; tapRCur[i] = tr; tapLInc[i] = tapRInc[i] = 0.0;
            }
            else
            {
                dCur[i] = dTgt[i]; gaCur[i] = gaTgt[i]; bCur[i] = bTgt[i];   // land exactly on the last target
                dInc[i] = (dNew - dCur[i]) / (double) kCtrl;
                gaInc[i] = (lineGa[i] - gaCur[i]) * invK;
                bInc[i] = (lineB[i] - bCur[i]) * invK;
                tapLCur[i] = tapLTgt[i]; tapRCur[i] = tapRTgt[i];
                tapLInc[i] = (double) (tl - tapLTgt[i]) / (double) kCtrl;
                tapRInc[i] = (double) (tr - tapRTgt[i]) / (double) kCtrl;
                tapsMoving = tapsMoving || tl != tapLTgt[i] || tr != tapRTgt[i];
            }
            dTgt[i] = dNew; gaTgt[i] = lineGa[i]; bTgt[i] = lineB[i];
            tapLTgt[i] = tl; tapRTgt[i] = tr;
        }
        tapsGliding = tapsMoving;
        const float outGain = outGainTarget;

        // ---- width (M/S) with power compensation for a decorrelated tail: |L|^2 = (1 + w^2) / 2 * P
        const float comp = std::sqrt (2.0f / (1.0f + sm.width * sm.width));
        const float ratio = semitonesToRatio (sm.interval);

        setRamp (ogCur, ogInc, ogTgt, outGain, snap);
        setRamp (mgCur, mgInc, mgTgt, comp, snap);
        setRamp (sgCur, sgInc, sgTgt, comp * sm.width, snap);
        setRamp (dgCur, dgInc, dgTgt, sm.diffusion, snap);
        setRamp (shgCur, shgInc, shgTgt, sm.shimmer * kShimmerFeedback, snap);
        shimOn = shgTgt > 0.0f || shgCur > 0.0f;
        setRamp (ratioCur, ratioInc, ratioTgt, ratio, snap || ! shimOn);

        // ---- input low cut (2nd-order Butterworth HP), recomputed only while it moves
        const float lowCut = std::exp (sm.logLowCut);
        if (snap || std::abs (lowCut - hpHz) > 0.0005f * hpHz)
        {
            hpHz = lowCut;
            hpL.set (Biquad::Type::highpass, lowCut, 0.7071f, 0.0f, sr);
            copyCoefs (hpL, hpR);
        }

        // ---- shimmer anti-alias LP before the shifter: keeps r * f below ~0.42 sr (and the cascade < 10 kHz)
        const float lpHz = std::min (10000.0f, 0.42f * sr / std::max (ratio, 1.0f));
        if (snap || std::abs (lpHz - shLpHz) > 0.002f * shLpHz)
        {
            shLpHz = lpHz;
            shLpL.set (Biquad::Type::lowpass, lpHz, 0.7071f, 0.0f, sr);
            copyCoefs (shLpL, shLpR);
        }

        // ---- pre-delay: integer taps; a change starts a short crossfade to the new tap (no Doppler, no click)
        const int pdTarget = (int) std::lround (target.preDelay * sr);
        if (snap) { pdCur = pdTarget; pdFading = false; }
        else if (! pdFading && pdTarget != pdCur) { pdNext = pdTarget; pdFading = true; pdMix = 0.0f; }
    }

    static void copyCoefs (const Biquad& from, Biquad& to) noexcept
    {
        to.b0 = from.b0; to.b1 = from.b1; to.b2 = from.b2; to.a1 = from.a1; to.a2 = from.a2;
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
            const float xl = hpL.process (sanitize (inL[k]));
            const float xr = hpR.process (sanitize (inR[k]));

            // ---- pre-delay (readInt (d + 1) is the sample pushed d samples before the latest one)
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

            // ---- FDN: read the modulated taps, damp, mix, diffuse, write back
            float y[kLines];
            float sum = 0.0f;
            for (int i = 0; i < kLines; ++i)
            {
                dCur[i] += dInc[i];
                gaCur[i] += gaInc[i];
                bCur[i] += bInc[i];
                y[i] = lines[(size_t) i].read (dCur[i]);
                lp[i] = flush (gaCur[i] * y[i] + bCur[i] * lp[i]);
                sum += lp[i];
            }
            // Feedback matrix A = P H with H = I - (2/N) 1 1^T (Householder) and P the cyclic permutation
            // i <- i + 3. A is orthogonal (lossless: all decay comes from the g_i), costs O(N), and P moves
            // H's 0.75 "self" path onto another line, so no line recirculates mostly into itself.
            // Each line then passes a short in-loop allpass (|H| = 1, so the RT is untouched): every pass
            // smears the echoes again, so the tail reaches full density quickly and stays free of flutter.
            const float q = (2.0f / (float) kLines) * sum;
            const float ia = ul * kInNorm, ib = ur * kInNorm;
            for (int i = 0; i < kLines; ++i)
            {
                const float f = lp[(i + 3) & (kLines - 1)] - q + kInA[i] * ia + kInB[i] * ib;
                lines[(size_t) i].push (loopAp[i].process (f, kLoopApG));
            }

            // ---- stereo output. Main taps: line outputs with two orthogonal sign vectors. One internal tap
            // per line (at a different fraction of the line for L and R) triples the early echo density,
            // brings the onset forward, and spreads the line-length periodicity over many more lags.
            float wl = 0.0f, wr = 0.0f;
            for (int i = 0; i < kLines; ++i) { wl += kOutA[i] * y[i]; wr += kOutB[i] * y[i]; }
            if (tapsGliding)
            {
                for (int i = 0; i < kLines; ++i)
                {
                    tapLCur[i] += tapLInc[i];
                    tapRCur[i] += tapRInc[i];
                    wl += kTapSignL[i] * lines[(size_t) i].read (tapLCur[i]);
                    wr += kTapSignR[i] * lines[(size_t) i].read (tapRCur[i]);
                }
            }
            else
            {
                for (int i = 0; i < kLines; ++i)
                {
                    wl += kTapSignL[i] * lines[(size_t) i].readInt (tapLTgt[i]);
                    wr += kTapSignR[i] * lines[(size_t) i].readInt (tapRTgt[i]);
                }
            }
            ogCur += ogInc;
            const float og = ogCur * kOutNorm;
            wl *= og;
            wr *= og;

            // ---- shimmer: pitch-shift the wet output and feed it back into the tank input
            const float sl = flushTiny (shLpL.process (wl)), sr2 = flushTiny (shLpR.process (wr));
            if (shimOn)
            {
                ratioCur += ratioInc;
                shgCur += shgInc;
                // Loop-gain guard (integrating AGC): while the wet output's peak envelope (5 ms attack, 400 ms
                // release) is above kShimmerCeiling the feedback gain is pulled down (time constant 10 ms per
                // unit of overshoot), below it recovers in ~300 ms. A proportional limiter is not enough here:
                // at unison the shimmer loop can lock onto a tank mode whose gain is in the hundreds, so only an
                // integrator drives the loop back to unity gain at a bounded level. Normal program never
                // reaches the ceiling, so the guard is inaudible unless the loop runs away.
                const float opk = std::max (std::abs (wl), std::abs (wr));
                outEnv = sanitize (opk > outEnv ? opk + (outEnv - opk) * outAtk : opk + (outEnv - opk) * outRel);
                const float over = outEnv * (1.0f / kShimmerCeiling) - 1.0f;
                if (over > 0.0f) guard = std::max (0.0f, guard - guard * std::min (1.0f, over * guardDown));
                else             guard += (1.0f - guard) * guardUp;
                const float zl = flushTiny (shHpL.process (shiftL.process (sl, ratioCur)) * (shgCur * guard));
                const float zr = flushTiny (shHpR.process (shiftR.process (sr2, ratioCur)) * (shgCur * guard));
                // Soft limiter on the return: peak envelope (2 ms attack, 300 ms release) holds the return
                // under kShimmerThreshold, a tanh-shaped clip catches attack overshoots.
                const float pk = std::max (std::abs (zl), std::abs (zr));
                shEnv = sanitize (pk > shEnv ? pk + (shEnv - pk) * shAtk : pk + (shEnv - pk) * shRel);
                const float lim = shEnv > kShimmerThreshold ? kShimmerThreshold / shEnv : 1.0f;
                shimRetL = kShimmerClip * fastTanh (zl * lim * (1.0f / kShimmerClip));
                shimRetR = kShimmerClip * fastTanh (zr * lim * (1.0f / kShimmerClip));
            }
            else
            {
                shiftL.push (sl);    // keep the grain buffers current so shimmer can fade in at any time
                shiftR.push (sr2);
                shimRetL = shimRetR = 0.0f;
                shEnv = outEnv = 0.0f;   // gain is exactly 0 here, so restarting the guards is inaudible
                guard = 1.0f;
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
    // Line lengths at 48 kHz for size 0.5 (22..49 ms): primes, spread roughly geometrically, picked by a search
    // that minimised the tail's autocorrelation (no pair near 2:1, which would reinforce a flutter period).
    static constexpr float kBaseLen[kLines] = { 1069.0f, 1217.0f, 1361.0f, 1523.0f, 1709.0f, 1871.0f, 2053.0f, 2371.0f };
    static constexpr float kMaxScale = 2.3784142f;    // sizeToScale (1)
    static constexpr float kModDepth = 8.0f;          // samples at 48 kHz for modulation 1
    static constexpr float kModHz[kLines]   = { 0.11f, 0.17f, 0.23f, 0.31f, 0.43f, 0.59f, 0.83f, 1.13f };
    static constexpr float kDriftHz[kLines] = { 0.37f, 0.29f, 0.53f, 0.41f, 0.67f, 0.47f, 0.61f, 0.33f };
    static constexpr float kMaxSlew = 0.03f;          // samples/sample length change of the longest line
    // In-loop allpasses (1.6..4.2 ms, g 0.6).
    static constexpr float kLoopApMs[kLines] = { 2.11f, 3.07f, 1.63f, 3.71f, 2.53f, 4.19f, 1.87f, 2.89f };
    static constexpr float kLoopApG = 0.6f;
    // Input diffusers (Dattorro-style gains scaled by diffusion); L/R lengths differ so mono input decorrelates.
    static constexpr float kApMsL[kDiffStages] = { 3.53f, 5.27f, 8.11f, 12.43f };
    static constexpr float kApMsR[kDiffStages] = { 3.89f, 5.71f, 7.63f, 13.37f };
    static constexpr float kApG[kDiffStages]   = { 0.75f, 0.75f, 0.625f, 0.625f };
    // Input / output sign vectors: Hadamard rows (mutually orthogonal and orthogonal to the all-ones
    // eigenvector of the Householder matrix).
    static constexpr float kInA[kLines]      = { 1, -1,  1, -1,  1, -1,  1, -1 };
    static constexpr float kInB[kLines]      = { 1,  1, -1, -1,  1,  1, -1, -1 };
    static constexpr float kOutA[kLines]     = { 1, -1, -1,  1,  1, -1, -1,  1 };
    static constexpr float kOutB[kLines]     = { 1,  1,  1,  1, -1, -1, -1, -1 };
    static constexpr float kTapSignL[kLines] = { 1, -1,  1, -1, -1,  1, -1,  1 };
    static constexpr float kTapSignR[kLines] = { 1,  1, -1, -1, -1, -1,  1,  1 };
    // Internal output taps as a fraction of each line's length.
    static constexpr float kTapFracL[kLines] = { 0.53f, 0.29f, 0.71f, 0.41f, 0.17f, 0.63f, 0.37f, 0.83f };
    static constexpr float kTapFracR[kLines] = { 0.31f, 0.67f, 0.23f, 0.79f, 0.47f, 0.19f, 0.59f, 0.43f };
    static constexpr float kInNorm = 0.35355339f;     // 1/sqrt(8)
    static constexpr float kOutNorm = 0.25f;          // 1/sqrt(16 taps per channel)
    static constexpr float kOutCal = 1.9f;            // ~ -1.5 dB noise gain at the defaults
    static constexpr float kDampRefHz = 6000.0f;
    static constexpr float kMinHfLoss = 0.0158f;      // at most -18 dB extra HF loss per pass
    static constexpr float kShimmerFeedback = 0.6f;
    static constexpr float kShimmerThreshold = 0.25f;
    static constexpr float kShimmerClip = 0.6f;
    static constexpr float kShimmerCeiling = 1.5f;    // wet peak level above which shimmer feedback backs off
    static constexpr float kPreXfadeSec = 0.04f;

    struct Smoothed
    {
        float size = 0.5f, logDecay = 0.9163f, damping = 0.5f, diffusion = 0.7f, modulation = 0.3f;
        float shimmer = 0.0f, interval = 12.0f, logLowCut = 5.01f, width = 1.0f;
    };

    Params target;
    Smoothed sm;
    float sr = 48000.0f, srScale = 1.0f;
    float cDecay = 0.1f, cMed = 0.1f, cSize = 0.1f, cPitch = 0.1f, cosRef = 0.7f;
    float targetLogDecay = 0.9162907f, targetLogLowCut = 5.0106353f;
    float cLogScale = 0.0f, cLogDecay = 0.0f, cDamping = 0.0f, outGainTarget = 1.0f;
    float lineLen[kLines] {}, lineGa[kLines] {}, lineB[kLines] {};
    bool prepared = false, needsSnap = true;
    int ctrlLeft = 0;

    std::array<FracDelay, kLines> lines;
    IntAllpass loopAp[kLines];
    double dCur[kLines] {}, dInc[kLines] {}, dTgt[kLines] {};
    float gaCur[kLines] {}, gaInc[kLines] {}, gaTgt[kLines] {};
    float bCur[kLines] {}, bInc[kLines] {}, bTgt[kLines] {};
    float lp[kLines] {};
    double tapLCur[kLines] {}, tapLInc[kLines] {}, tapRCur[kLines] {}, tapRInc[kLines] {};
    int tapLTgt[kLines] {}, tapRTgt[kLines] {};
    bool tapsGliding = false;
    Lfo sinLfo[kLines], driftLfo[kLines];
    float logScale = 0.0f;

    FracDelay preL, preR;
    int pdCur = 0, pdNext = 0;
    bool pdFading = false;
    float pdMix = 0.0f, xfadeInc = 0.01f;

    IntAllpass apL[kDiffStages], apR[kDiffStages];
    Biquad hpL, hpR;
    float hpHz = 150.0f;

    GrainShifter shiftL, shiftR;
    Biquad shLpL, shLpR, shHpL, shHpR;
    float shLpHz = 10000.0f;
    float shimRetL = 0.0f, shimRetR = 0.0f, shEnv = 0.0f, shAtk = 0.9f, shRel = 0.999f;
    float outEnv = 0.0f, outAtk = 0.99f, outRel = 0.9999f, guard = 1.0f, guardDown = 0.002f, guardUp = 0.0001f;
    bool shimOn = false;

    float ogCur = 1, ogInc = 0, ogTgt = 1;
    float mgCur = 1, mgInc = 0, mgTgt = 1;
    float sgCur = 1, sgInc = 0, sgTgt = 1;
    float dgCur = 0.7f, dgInc = 0, dgTgt = 0.7f;
    float shgCur = 0, shgInc = 0, shgTgt = 0;
    float ratioCur = 2, ratioInc = 0, ratioTgt = 2;
};
} // namespace charm
