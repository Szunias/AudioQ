#pragma once

// CHARM - Motion: tempo-locked movement for the wet bus (in place, stereo).
//
//   wet -> [filter sweep] -> [ensemble chorus] -> [tremolo x auto-pan] -> wet
//
// One musical clock drives everything: the LFO period is `rateBeats` beats at `bpm`, optionally
// phase-locked to the host song position via setTransportBeats(). Each stage has its own depth and is
// an exact (bit-identical) passthrough when that depth is 0, so the engine can leave Motion in the
// chain permanently.
//
// Design notes
// - Control rate. LFO maths (trig, tanh, tan, exp2) runs every `ctl` samples (~3 kHz control rate,
//   16 samples at 48 kHz, scaled with the sample rate); every derived quantity (pan gains, tremolo gain,
//   SVF g/k, filter blend, chorus delay times, chorus gains) is then linearly ramped per sample. A 3 kHz
//   control rate is >200x faster than the fastest musical LFO (1/16 note at 190 BPM = 12.7 Hz), so the
//   ramps reproduce the waveform exactly for practical purposes at a fraction of per-sample trig cost.
// - De-clicking. The shaped LFO values go through a critically damped 2-pole smoother (two 1.5 ms
//   one-poles) before use. That bounds slew AND slope of every modulator (soft-square edges, transport
//   jumps on loop points, rate changes while synced): the trajectory is C1-continuous, so not even a
//   kink (which a single one-pole leaves at the onset of a jump) reaches the gains or the cutoff. The
//   smoother's group delay (2 a/(1-a) control ticks) is compensated by evaluating the LFO that far
//   ahead, so the modulation stays exactly on the grid.
// - Transport lock is a PLL, not a phase overwrite. The LFO phase is  base + offset, where `base`
//   free-runs at the tempo and `offset` is a critically damped 2-pole (2 x 8 ms) smoothed copy of the
//   offset the transport asks for. Steady playback has zero error (exact lock). A loop/locate jump, a
//   rate change while synced, or a host tempo that disagrees with `bpm` only moves the offset target;
//   the phase then bends there C1-continuously (~50 ms), so the modulators never step or kink (a phase
//   jump through even the 2-pole modulator smoother would leave a curvature step = an HF tick).
//   Exception: the first transport message after reset() snaps exactly (no audio history to protect),
//   so an offline bounce is on the grid from sample 0.
// - Depths/shape/phase are smoothed with a 40 ms one-pole at control rate (snapped when within 1e-6).
// - Waveform. shape morphs sine -> soft square with  y = tanh(k sin x) / tanh(k),  k = 9 shape^1.5.
//   k -> 0 is exactly the sine, so the morph is continuous; at k = 9 the edges still take ~8 % of the
//   period (plus the 2-pole smoothing), i.e. a rounded "chop", never a hard gate.
// - Reference phase: tremolo and filter use cos (loud/bright ON the beat, dip on the off-beat); pan uses
//   sin (centre on the beat, hard right a quarter period later). Pan extremes therefore coincide with
//   the tremolo mid-point on both sides, so the combined motion is L/R symmetric.
// - Auto-pan: equal-power balance law normalised to unity at centre,
//      theta = (1 + p) pi/4,  gL = sqrt2 cos theta,  gR = sqrt2 sin theta,   gL^2 + gR^2 = 2 (constant).
//   Constant power for correlated (mono) and uncorrelated (wide) wet content alike.
// - Filter: TPT state-variable low-pass (Zavalishin/Simper trapezoidal integrators; unconditionally
//   stable under per-sample modulation). Cutoff in log2 domain:
//      log2 fc = (1-d) log2 fOpen + d log2 1200 + 3 d u        (u = shaped LFO in [-1, 1])
//   so at depth 1 it sweeps +-3 octaves around 1.2 kHz (150 Hz .. 9.6 kHz); at low depth the sweep is
//   small and sits high (subtle "air" motion) instead of a static dull low-pass. Q = 0.707 + 0.6 d
//   (max ~1.3, +3 dB peak: resonant but tame; a TPT SVF with k = 1/Q > 0 cannot self-oscillate).
//   Below depth 0.15 the filter is cross-faded (smoothstep) with the dry signal down to exact bypass.
// - Chorus: three modulated taps per side (centres 9.0/12.4/16.3 ms left, 10.1/13.7/17.4 ms right,
//   +-0.4..1.6 ms excursion), slow incommensurate rates (0.31/0.47/0.63 Hz) plus a slower secondary sine
//   for organic, non-periodic motion; right taps use the opposite LFO phase. Cubic Hermite reads. Equal
//   power mix: dry cos(c pi/4), each tap sin(c pi/4)/sqrt3; the tap sum is gently low-passed (9 kHz) to
//   take the zing off the moving comb. Peak pitch deviation ~11 cents (fastest tap, full depth).

#include "Common.h"

namespace charm
{
class Motion
{
public:
    struct Params
    {
        float bpm = 120;
        float rateBeats = 1;    // LFO period in beats, clamped to 1/16 .. 32 (0.25 = a 1/16 note, 32 = 8 bars)
        float pan = 0;          // 0..1 auto-pan depth
        float tremolo = 0;      // 0..1 amplitude modulation depth
        float filter = 0;       // 0..1 tempo-synced filter sweep depth (SVF, resonant but tame)
        float chorus = 0;       // 0..1 stereo ensemble (modulated short delays, width)
        float shape = 0;        // 0 sine .. 1 smoothed square
        float phase = 0;        // 0..1 transport phase offset
    };

    void prepare (double sampleRate, int maxBlockSize)
    {
        (void) maxBlockSize;
        sr = (float) std::max (8000.0, sampleRate);
        ctl = std::max (8, (int) std::lround (16.0 * (double) sr / 48000.0));

        const int maxDelay = (int) std::ceil ((kTapCentreMs[5] + kModMaxMs + 1.0f) * 0.001f * sr) + 8;
        for (auto& d : line) d.prepare (maxDelay);

        aParam = std::exp (-(float) ctl / (0.040f * sr));
        aMod   = std::exp (-(float) ctl / (0.0015f * sr));
        aLead = std::exp (-(float) ctl / (0.020f * sr));
        aOff = std::exp (-(double) ctl / (0.008 * (double) sr));
        modLeadSamples = 2.0 * (double) ctl * (double) aMod / (1.0 - (double) aMod);
        voiceLpA = std::exp (-kTwoPi * std::min (9000.0f, 0.4f * sr) / sr);
        fOpen = std::min (20000.0f, 0.45f * sr);
        log2Open = std::log2 (fOpen);
        prepared = true;
        reset();
    }

    /** Registers the delay memory for an incremental clear (see ClearSpans). Call after prepare(). */
    void collectAudioBuffers (ClearSpans& c) { for (auto& d : line) c.add (d.buf); }

    /** clearAudio = false leaves the delay memory to the caller's ClearSpans (process only after it finished). */
    void reset (bool clearAudio = true)
    {
        for (auto& d : line) { if (clearAudio) d.reset(); else d.write = 0; }
        ic1[0] = ic1[1] = ic2[0] = ic2[1] = 0.0f;
        vlp[0] = vlp[1] = 0.0f;

        dPan = tgt.pan; dTrem = tgt.tremolo; dFilt = tgt.filter; dChor = tgt.chorus;
        shapeS = tgt.shape; phaseOff = tgt.phase;
        lfoPhase = 0.0;
        offTarget = offS1 = offS = 0.0;
        for (int v = 0; v < 3; ++v) { cPh[v] = kTapPhase0[v]; sPh[v] = kSlowPhase0[v]; }

        ctlCounter = 0;
        primeModulators();
        startDepths();
        fActive = cActive = gActive = false;
        freshAfterReset = true;
    }

    /** Thread-safe-from-audio-thread setter (no allocation); everything is smoothed internally. */
    void setParams (const Params& p) noexcept
    {
        tgt.bpm = clampf (sanitizeParam (p.bpm, 120.0f), 20.0f, 400.0f);
        tgt.rateBeats = clampf (sanitizeParam (p.rateBeats, 1.0f), 1.0f / 16.0f, 32.0f);
        tgt.pan = clampf (sanitizeParam (p.pan, 0.0f), 0.0f, 1.0f);
        tgt.tremolo = clampf (sanitizeParam (p.tremolo, 0.0f), 0.0f, 1.0f);
        tgt.filter = clampf (sanitizeParam (p.filter, 0.0f), 0.0f, 1.0f);
        tgt.chorus = clampf (sanitizeParam (p.chorus, 0.0f), 0.0f, 1.0f);
        tgt.shape = clampf (sanitizeParam (p.shape, 0.0f), 0.0f, 1.0f);
        const float ph = sanitizeParam (p.phase, 0.0f);
        tgt.phase = ph - std::floor (ph);
    }

    /** Optional host sync: song position (in beats, PPQ) at the first sample of the next process() call.
        The LFO is then phase-locked: phase = fmod (beatPosition / rateBeats + phase, 1). */
    void setTransportBeats (double beatPosition) noexcept
    {
        if (std::isfinite (beatPosition)) { transportBeats = beatPosition; transportPending = true; }
    }

    void process (float* left, float* right, int numSamples) noexcept
    {
        if (! prepared || numSamples <= 0) return;

        if (freshAfterReset)
        {
            // reset() ran with whatever targets the previous session left; the first block after it starts
            // from the current targets, so the output after a reset never depends on earlier use
            dPan = tgt.pan; dTrem = tgt.tremolo; dFilt = tgt.filter; dChor = tgt.chorus;
            shapeS = tgt.shape; phaseOff = tgt.phase;
            startDepths();
            primeModulators();
        }

        if (transportPending)
        {
            transportPending = false;
            // Transport phase at the next control tick (ctlCounter samples from now), compared with where
            // the PLL is heading (base + offset target); only the offset target moves.
            const double ph = transportBeats / (double) tgt.rateBeats + (double) ctlCounter * increment();
            double err = ph - (lfoPhase + offTarget);
            err -= std::round (err);
            offTarget += err;
            if (freshAfterReset) { offS1 = offS = offTarget; primeModulators(); }   // nothing played yet: snap
        }
        freshAfterReset = false;

        int i = 0;
        while (i < numSamples)
        {
            if (ctlCounter == 0) { controlTick(); ctlCounter = ctl; }
            const int len = std::min (ctlCounter, numSamples - i);
            processSpan (left + i, right + i, len);
            i += len;
            ctlCounter -= len;
        }
    }

    /** LFO phase in [0, 1) without the phase offset (UI pulsing; audio-thread value, not synchronised). */
    double getPhase() const noexcept { const double p = lfoPhase + offS; return p - std::floor (p); }

private:
    static constexpr double kPiD = 3.14159265358979323846;
    static constexpr float kSqrt2 = 1.41421356237f;
    static constexpr float kModMinMs = 0.4f, kModMaxMs = 1.6f;
    // tap centres (ms): 0..2 left, 3..5 right (sorted so [5] is the longest)
    static constexpr float kTapCentreMs[6] = { 9.0f, 12.4f, 16.3f, 10.1f, 13.7f, 17.4f };
    static constexpr float kTapRate[3]     = { 0.31f, 0.47f, 0.63f };   // Hz, incommensurate
    static constexpr float kSlowRate[3]    = { 0.071f, 0.113f, 0.089f };
    static constexpr float kTapPhase0[3]   = { 0.0f, 0.37f, 0.71f };
    static constexpr float kSlowPhase0[3]  = { 0.13f, 0.52f, 0.86f };

    struct Values   // every per-sample ramped quantity
    {
        float gL = 1, gR = 1, gT = 1;           // pan gains, tremolo gain
        float fg = 1, fk = kSqrt2, fw = 0;       // SVF g = tan(pi fc / fs), k = 1/Q, wet blend
        float dly[6] = {};                       // chorus tap delays (samples)
        float cd = 1, cw = 0;                    // chorus dry gain, per-tap gain
    };

    static Values zeroValues() noexcept
    {
        Values v;
        v.gL = v.gR = v.gT = v.fg = v.fk = v.fw = v.cd = v.cw = 0.0f;
        for (auto& x : v.dly) x = 0.0f;
        return v;
    }

    static float sanitizeParam (float v, float fallback) noexcept { return std::isfinite (v) ? v : fallback; }

    /** Puts the de-click smoothers and all ramps exactly on the waveform at the current phase (only valid
        at a control tick boundary, i.e. right after reset()). */
    void primeModulators() noexcept
    {
        leadPhase = modLeadSamples * increment();
        const double ph = lfoPhase + offS + leadPhase + (double) phaseOff;
        const double w = 2.0 * kPiD * (ph - std::floor (ph));
        const float k = shapeK (shapeS);
        uPan = uPan1 = shaped ((float) std::sin (w), k);
        uCos = uCos1 = shaped ((float) std::cos (w), k);
        computeTargets (cur);
        next = cur;
        step = zeroValues();
    }

    static float shapeK (float shape) noexcept { return 9.0f * shape * std::sqrt (shape); }
    static float shaped (float x, float k) noexcept
    {
        // tanh (k x) / tanh (k): continuous from the pure sine (k -> 0) to a rounded square.
        return k < 1.0e-3f ? x : std::tanh (k * x) / std::tanh (k);
    }

    double increment() const noexcept   // LFO phase increment per sample
    {
        return (double) tgt.bpm / (60.0 * (double) tgt.rateBeats * (double) sr);
    }

    float smoothTo (float cur0, float target) const noexcept
    {
        const float v = target + (cur0 - target) * aParam;
        return std::abs (v - target) < 1.0e-6f ? target : v;
    }

    void startDepths() noexcept { prevPan = dPan; prevTrem = dTrem; prevFilt = dFilt; prevChor = dChor; }

    /** Targets for the end of the coming span, from the smoothed depths and modulator states. */
    void computeTargets (Values& t) const noexcept
    {
        // --- auto-pan (equal power, unity at centre; exact unity when the depth is 0)
        if (dPan > 0.0f)
        {
            const float theta = (1.0f + dPan * uPan) * (0.25f * kPi);
            t.gL = kSqrt2 * std::cos (theta);
            t.gR = kSqrt2 * std::sin (theta);
        }
        else t.gL = t.gR = 1.0f;

        // --- tremolo: gain dips from 1 to (1 - depth) at the off-beat
        t.gT = 1.0f - dTrem * 0.5f * (1.0f - uCos);

        // --- filter sweep (computed even when idle so g/k are valid when it fades in)
        {
            const float l2 = (1.0f - dFilt) * log2Open + dFilt * kLog2Centre + 3.0f * dFilt * uCos;
            const float fc = clampf (std::exp2 (l2), 20.0f, 0.45f * sr);
            t.fg = std::tan (kPi * fc / sr);
            t.fk = 1.0f / (0.70710678f + 0.6f * dFilt);
            t.fw = dFilt > 0.0f ? smoothstep (dFilt * (1.0f / 0.15f)) : 0.0f;
        }

        // --- chorus taps: right taps run in the opposite LFO phase
        {
            const float excursion = (kModMinMs + (kModMaxMs - kModMinMs) * dChor) * 0.001f * sr;
            for (int v = 0; v < 3; ++v)
            {
                const float m = 0.8f * std::sin (kTwoPi * cPh[v]) + 0.2f * std::sin (kTwoPi * sPh[v]);
                t.dly[v]     = kTapCentreMs[v]     * 0.001f * sr + excursion * m;
                t.dly[v + 3] = kTapCentreMs[v + 3] * 0.001f * sr - excursion * m;
            }
            if (dChor > 0.0f)
            {
                t.cd = std::cos (dChor * 0.25f * kPi);
                t.cw = std::sin (dChor * 0.25f * kPi) * 0.57735027f;   // 1/sqrt(3 taps): equal power
            }
            else { t.cd = 1.0f; t.cw = 0.0f; }
        }
    }

    void controlTick() noexcept
    {
        cur = next;                      // the previous span has completed: snap ramps to exact targets
        startDepths();

        dPan  = smoothTo (dPan,  tgt.pan);
        dTrem = smoothTo (dTrem, tgt.tremolo);
        dFilt = smoothTo (dFilt, tgt.filter);
        dChor = smoothTo (dChor, tgt.chorus);
        shapeS = smoothTo (shapeS, tgt.shape);
        {   // phase offset: shortest way round the circle
            float d = tgt.phase - phaseOff;
            d -= std::round (d);
            phaseOff = std::abs (d) < 1.0e-6f ? tgt.phase : phaseOff + d * (1.0f - aParam);
            phaseOff -= std::floor (phaseOff);
        }

        const double inc = increment();
        const double baseEnd = lfoPhase + inc * (double) ctl;      // free-running phase at the end of this span
        lfoPhase = baseEnd - std::floor (baseEnd);
        offS1 = offTarget + (offS1 - offTarget) * aOff;            // PLL offset: critically damped 2-pole
        offS  = offS1 + (offS - offS1) * aOff;
        {   // keep the offset bounded (shift all three by whole cycles: no audible effect)
            const double k = std::floor (offTarget);
            offTarget -= k; offS1 -= k; offS -= k;
        }
        const double phaseEnd = baseEnd + offS;

        const float dt = (float) ctl / sr;
        for (int v = 0; v < 3; ++v)
        {
            cPh[v] += kTapRate[v] * dt;  cPh[v] -= std::floor (cPh[v]);
            sPh[v] += kSlowRate[v] * dt; sPh[v] -= std::floor (sPh[v]);
        }

        // Evaluate ahead by the de-click smoother's group delay so the result lands on the grid. The lead
        // (in cycles) scales with the rate, so it is itself smoothed (20 ms): a rate change then bends
        // the phase instead of stepping it.
        leadPhase = modLeadSamples * inc + (leadPhase - modLeadSamples * inc) * (double) aLead;
        const double ph = phaseEnd + leadPhase + (double) phaseOff;
        const double w = 2.0 * kPiD * (ph - std::floor (ph));
        const float k = shapeK (shapeS);
        const float s = shaped ((float) std::sin (w), k);
        const float c = shaped ((float) std::cos (w), k);
        uPan1 = s + (uPan1 - s) * aMod;   uPan = uPan1 + (uPan - uPan1) * aMod;
        uCos1 = c + (uCos1 - c) * aMod;   uCos = uCos1 + (uCos - uCos1) * aMod;

        computeTargets (next);

        const float inv = 1.0f / (float) ctl;
        step.gL = (next.gL - cur.gL) * inv;  step.gR = (next.gR - cur.gR) * inv;  step.gT = (next.gT - cur.gT) * inv;
        step.fg = (next.fg - cur.fg) * inv;  step.fk = (next.fk - cur.fk) * inv;  step.fw = (next.fw - cur.fw) * inv;
        for (int v = 0; v < 6; ++v) step.dly[v] = (next.dly[v] - cur.dly[v]) * inv;
        step.cd = (next.cd - cur.cd) * inv;  step.cw = (next.cw - cur.cw) * inv;

        fActive = prevFilt > 0.0f || dFilt > 0.0f;
        cActive = prevChor > 0.0f || dChor > 0.0f;
        gActive = prevPan > 0.0f || dPan > 0.0f || prevTrem > 0.0f || dTrem > 0.0f;

        // Idle stages restart from silence (their blend starts at 0, so re-entry is click free).
        if (! fActive) ic1[0] = ic1[1] = ic2[0] = ic2[1] = 0.0f;
        if (! cActive) vlp[0] = vlp[1] = 0.0f;

        // Denormal guard for the recursive states (decay over one span stays far above FLT_MIN).
        for (int ch = 0; ch < 2; ++ch)
        {
            ic1[ch] = flushTiny (ic1[ch]); ic2[ch] = flushTiny (ic2[ch]); vlp[ch] = flushTiny (vlp[ch]);
        }
    }

    static float flushTiny (float v) noexcept { return (std::isfinite (v) && std::abs (v) > 1.0e-15f) ? v : 0.0f; }

    /** Cubic Hermite read without the generic clamp/floor (delay is always in [1, capacity]). */
    static float readHermite (const DelayLine& d, float delay) noexcept
    {
        const int di = (int) delay;                 // delay > 0: truncation == floor
        const float f = 1.0f - (delay - (float) di); // position = (write - di - 1) + f
        const int i = d.write - di - 1;
        const float* b = d.buf.data();
        const float xm1 = b[(i - 1) & d.mask], x0 = b[i & d.mask], x1 = b[(i + 1) & d.mask], x2 = b[(i + 2) & d.mask];
        const float c1 = 0.5f * (x1 - xm1);
        const float c2 = xm1 - 2.5f * x0 + 2.0f * x1 - 0.5f * x2;
        const float c3 = 0.5f * (x2 - xm1) + 1.5f * (x0 - x1);
        return ((c3 * f + c2) * f + c1) * f + x0;
    }

    void processSpan (float* L, float* R, int n) noexcept
    {
        // ---------------- filter sweep (TPT SVF low-pass, blended with dry)
        if (fActive)
        {
            float g = cur.fg, k = cur.fk, w = cur.fw;
            float s1L = ic1[0], s2L = ic2[0], s1R = ic1[1], s2R = ic2[1];
            for (int i = 0; i < n; ++i)
            {
                g += step.fg; k += step.fk; w += step.fw;
                const float a1 = 1.0f / (1.0f + g * (g + k));
                const float a2 = g * a1, a3 = g * a2;

                const float xL = L[i];
                const float v3L = xL - s2L;
                const float v1L = a1 * s1L + a2 * v3L;
                const float v2L = s2L + a2 * s1L + a3 * v3L;
                s1L = 2.0f * v1L - s1L; s2L = 2.0f * v2L - s2L;
                L[i] = xL + w * (v2L - xL);

                const float xR = R[i];
                const float v3R = xR - s2R;
                const float v1R = a1 * s1R + a2 * v3R;
                const float v2R = s2R + a2 * s1R + a3 * v3R;
                s1R = 2.0f * v1R - s1R; s2R = 2.0f * v2R - s2R;
                R[i] = xR + w * (v2R - xR);
            }
            ic1[0] = s1L; ic2[0] = s2L; ic1[1] = s1R; ic2[1] = s2R;
            cur.fg = g; cur.fk = k; cur.fw = w;
        }

        // ---------------- ensemble chorus (the delay lines always run so a fade-in never reads stale audio)
        if (cActive)
        {
            float d[6];
            for (int v = 0; v < 6; ++v) d[v] = cur.dly[v];
            float cd = cur.cd, cw = cur.cw, lpL = vlp[0], lpR = vlp[1];
            for (int i = 0; i < n; ++i)
            {
                line[0].push (L[i]);
                line[1].push (R[i]);
                for (int v = 0; v < 6; ++v) d[v] += step.dly[v];
                const float sL = readHermite (line[0], d[0]) + readHermite (line[0], d[1]) + readHermite (line[0], d[2]);
                const float sR = readHermite (line[1], d[3]) + readHermite (line[1], d[4]) + readHermite (line[1], d[5]);
                lpL = sL + (lpL - sL) * voiceLpA;
                lpR = sR + (lpR - sR) * voiceLpA;
                cd += step.cd; cw += step.cw;
                L[i] = cd * L[i] + cw * lpL;
                R[i] = cd * R[i] + cw * lpR;
            }
            for (int v = 0; v < 6; ++v) cur.dly[v] = d[v];
            cur.cd = cd; cur.cw = cw; vlp[0] = lpL; vlp[1] = lpR;
        }
        else
        {
            for (int i = 0; i < n; ++i) { line[0].push (L[i]); line[1].push (R[i]); }
        }

        // ---------------- tremolo x auto-pan (one gain per channel)
        if (gActive)
        {
            float gL = cur.gL, gR = cur.gR, gT = cur.gT;
            for (int i = 0; i < n; ++i)
            {
                gL += step.gL; gR += step.gR; gT += step.gT;
                L[i] *= gT * gL;
                R[i] *= gT * gR;
            }
            cur.gL = gL; cur.gR = gR; cur.gT = gT;
        }
    }

    static constexpr float kLog2Centre = 10.2288186905f;   // log2 (1200)

    Params tgt;
    float sr = 48000.0f;
    int ctl = 16, ctlCounter = 0;
    bool prepared = false;

    float aParam = 0.0f, aMod = 0.0f, voiceLpA = 0.0f, fOpen = 20000.0f, log2Open = 14.29f;
    float aLead = 0.0f;
    double leadPhase = 0.0;
    double aOff = 0.0, offTarget = 0.0, offS1 = 0.0, offS = 0.0;   // transport PLL offset (cycles)
    double modLeadSamples = 0.0;

    // smoothed parameters (+ value at the previous tick, for the bypass decision)
    float dPan = 0, dTrem = 0, dFilt = 0, dChor = 0, shapeS = 0, phaseOff = 0;
    float prevPan = 0, prevTrem = 0, prevFilt = 0, prevChor = 0;

    double lfoPhase = 0.0;          // free-running base phase at the next control tick
    double transportBeats = 0.0;
    bool transportPending = false, freshAfterReset = true;
    float uPan = 0.0f, uCos = 1.0f; // de-click-smoothed shaped LFO (sin / cos references), 2nd stage
    float uPan1 = 0.0f, uCos1 = 1.0f; // ... first stage
    float cPh[3] = {}, sPh[3] = {}; // chorus LFO phases

    Values cur, next, step;
    bool fActive = false, cActive = false, gActive = false;

    float ic1[2] = {}, ic2[2] = {};  // SVF integrator states
    float vlp[2] = {};               // chorus tap-sum low-pass states
    DelayLine line[2];
};
} // namespace charm
