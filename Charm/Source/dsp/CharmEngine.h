#pragma once

#include "Common.h"
#include "Flavours.h"
#include "Saturator.h"
#include "TapeEcho.h"
#include "Space.h"
#include "Motion.h"
#include "MixReady.h"
#include "Loudness.h"
#include "TripleBuffer.h"
#include "Telemetry.h"
#include <atomic>
#include <cstdint>
#include <limits>

/**
    CHARM engine: wires the modules along the flavour trajectory selected by MAGIC.

        in -> Drive -> Width -> body ------------------------------------------+-> + -> AutoGain -> Output -> safety -> out
                                 |                                             |
                                 +-> TapeEcho --+-> wet -> tilt -> Motion -> MixReady (duck against body)
                                 |              |
                                 +-> Space <----+ (echo send)

    Zero latency. Real-time safe after prepare(). The global MIX never blends a separately
    processed path against the raw input (which could comb-filter against the saturator's
    oversampling phase); it scales the effect amounts themselves.
*/
namespace charm
{
class CharmEngine
{
public:
    struct Settings
    {
        int   flavour = tapeEcho;
        float magic = 0.35f, tone = 0, mix = 1, duck = 0.5f, variation = 0, outputDb = 0;
        bool  autoGain = true;
        float bpm = 120;            // tempo in use (host or manual)
        bool  hostTempo = false;
        bool  playing = false;      // host transport running
        double ppq = 0;             // host song position (beats) at the start of the block
        float throwAmount = 0;      // 0..1 momentary "throw": extra echo send + feedback (performance control)
    };

    void prepare (double sampleRate, int maxBlockSize)
    {
        sr = (float) sampleRate;
        maxBlock = std::max (1, maxBlockSize);
        saturator.prepare (sampleRate, maxBlock);
        echo.prepare (sampleRate, maxBlock);
        space.prepare (sampleRate, maxBlock);
        motion.prepare (sampleRate, maxBlock);
        mixReady.prepare (sampleRate, maxBlock);
        meterIn.prepare (sampleRate);
        meterOut.prepare (sampleRate);
        autoGain.prepare (sampleRate);

        for (auto* v : { &dryL, &dryR, &monoR, &echoInL, &echoInR, &echoL, &echoR, &spaceInL, &spaceInR, &spaceL, &spaceR, &wetL, &wetR })
            v->assign ((size_t) maxBlock, 0.0f);

        magicSmooth.setTime (0.03f, sr);
        widthSplit = std::exp (-kTwoPi * 180.0f / sr);
        rampLen = std::max (1, (int) std::lround (0.02f * sr));                  // 20 ms for every gain/width move
        tiltCoef = 1.0f - std::exp (-(float) kTiltStep / (0.02f * sr));         // Tone glides with tau = 20 ms

        clearer.clearList();
        echo.collectAudioBuffers (clearer);
        space.collectAudioBuffers (clearer);
        motion.collectAudioBuffers (clearer);
        reset();
    }

    /** Full reset (clears all delay memory at once). Use off the audio thread or when the cost is acceptable. */
    void reset() { resetState (true); }

    /** Audio-thread reset: drops all state in a few microseconds and leaves the delay memory (several MB
        at high rates) to be zeroed in slices by clearSome() over the following idle blocks. process()
        finishes any remaining part first, so the engine never plays stale audio. */
    void resetDeferred() { resetState (false); }
    bool clearPending() const noexcept { return clearer.pending; }
    /** Zeroes at most `samples` floats of pending delay memory; returns how many were zeroed. */
    size_t clearSome (size_t samples) noexcept { return clearer.step (samples); }
    size_t delayMemorySize() const noexcept { return clearer.total(); }
    size_t clearRemaining() const noexcept { return clearer.remaining(); }

    /** In-place stereo processing. left/right may alias (mono: pass the same pointer twice). */
    void process (float* left, float* right, int n, const Settings& in)
    {
        if (clearer.pending) clearer.step (std::numeric_limits<size_t>::max());

        // a malformed state or automation value must never reach the DSP as NaN / inf
        Settings s = in;
        s.magic = clampf (in.magic, 0.0f, 1.0f);           // clampf maps NaN to the lower bound
        s.mix = clampf (in.mix, 0.0f, 1.0f);
        s.duck = clampf (in.duck, 0.0f, 1.0f);
        s.variation = clampf (in.variation, 0.0f, 1.0f);
        s.throwAmount = clampf (in.throwAmount, 0.0f, 1.0f);
        s.tone = std::isfinite (in.tone) ? clampf (in.tone, -1.0f, 1.0f) : 0.0f;
        s.outputDb = std::isfinite (in.outputDb) ? clampf (in.outputDb, -24.0f, 24.0f) : 0.0f;
        s.bpm = std::isfinite (in.bpm) ? clampf (in.bpm, 30.0f, 300.0f) : 120.0f;
        if (! std::isfinite (in.ppq)) s.ppq = 0.0;

        for (int off = 0; off < n; off += maxBlock)
        {
            Settings sc = s;
            if (s.playing && off > 0)   // each chunk carries the song position of its own first sample
                sc.ppq = s.ppq + (double) off / (double) sr * (double) s.bpm / 60.0;
            processChunk (left + off, right + off, std::min (maxBlock, n - off), sc, left == right);
        }
    }

    /** UI thread: copies the newest telemetry frame into t; returns false if nothing new arrived. */
    bool pullTelemetry (CharmTelemetry& t) noexcept
    {
        if (! telemetry.acquire()) return false;
        t = telemetry.front();
        // sample peaks since the previous pull (every chunk in between, not just the newest frame's)
        t.inPeakDb  = gainToDb (inPeakAcc.exchange (0.0f, std::memory_order_relaxed));
        t.outPeakDb = gainToDb (outPeakAcc.exchange (0.0f, std::memory_order_relaxed));
        return true;
    }

    /** UI thread: drops the sample peaks gathered since the last pull (an editor that just opened). */
    void clearPeaks() noexcept { inPeakAcc.store (0.0f); outPeakAcc.store (0.0f); }

    /** The resolved parameter set last used (for the UI / tests). */
    ResolvedParams lastResolved() const noexcept { return current; }

    /** Output samples the safety stage replaced with 0 because they were not finite, since construction (any
        thread). It stays 0 unless the input carried NaN / inf or a module diverged. Tests assert it: the repair
        itself keeps a diverging module's output finite and the knee keeps it under 0 dBFS, so a "finite,
        bounded" check on the output alone can no longer see one. */
    uint32_t repairedSamples() const noexcept { return repaired.load (std::memory_order_relaxed); }

private:
    static constexpr int kTiltStep = 16;          // Tone shelf coefficients are recomputed every 16 samples while gliding
    static constexpr float kFoldMax = 2.0f;       // beat-synced echoes longer than this are folded down an octave...
    static constexpr float kUnfold = 1.8f;        // ...and unfolded again only below this (hysteresis)

    void resetState (bool clearAudio)
    {
        saturator.reset(); echo.reset (clearAudio); space.reset (clearAudio); motion.reset (clearAudio); mixReady.reset();
        if (clearAudio) clearer.pending = false; else clearer.begin();
        meterIn.reset(); meterOut.reset(); autoGain.reset();
        for (auto& b : tiltLow) b.reset();
        for (auto& b : tiltHigh) b.reset();
        tiltFresh = true;
        sideLp = 0;
        magicSmooth.reset (lastMagic);
        widthRamp.reset (1.0f); echoGain.reset (0.0f); spaceGain.reset (0.0f); sendRamp.reset (0.0f);
        outGain.reset (1.0f); userGain.reset (1.0f); throwSend.reset (1.0f); spaceSend.reset (1.0f);
        throwHold = 0; decayHold = 0; inputActive = false;
        echoFold = 1.0f;
        first = true;
    }

    /** Biquad coefficient set, interpolated per sample while Tone glides (no coefficient steps = no zipper). */
    struct Coefs
    {
        float b0 = 1, b1 = 0, b2 = 0, a1 = 0, a2 = 0;
        void add (const Coefs& d) noexcept { b0 += d.b0; b1 += d.b1; b2 += d.b2; a1 += d.a1; a2 += d.a2; }
        static Coefs from (const Biquad& q) noexcept { return { q.b0, q.b1, q.b2, q.a1, q.a2 }; }
        static Coefs step (const Coefs& from, const Coefs& to, float inv) noexcept
        {
            return { (to.b0 - from.b0) * inv, (to.b1 - from.b1) * inv, (to.b2 - from.b2) * inv, (to.a1 - from.a1) * inv, (to.a2 - from.a2) * inv };
        }
    };
    static float tdf2 (Biquad& st, const Coefs& c, float x) noexcept
    {
        const float y = c.b0 * x + st.z1;
        st.z1 = sanitize (c.b1 * x - c.a1 * y + st.z2);
        st.z2 = sanitize (c.b2 * x - c.a2 * y);
        return y;
    }
    void tiltCoefs (float db, Coefs& lo, Coefs& hi) const noexcept
    {
        Biquad l, h;
        l.set (Biquad::Type::lowShelf, 320.0f, 0.6f, -0.5f * db, sr);
        h.set (Biquad::Type::highShelf, 3200.0f, 0.6f, 0.5f * db, sr);
        lo = Coefs::from (l); hi = Coefs::from (h);
    }

    void processChunk (float* L, float* R, int n, const Settings& s, bool mono)
    {
        // ---------------------------------------------------------------- parameters (block rate)
        const float targetMagic = clampf (s.magic, 0.0f, 1.0f);
        // The first chunk after prepare() / reset() starts every level at its target instead of gliding
        // there from the reset values: an Output trim (or the dry width) would otherwise play the first
        // 20 ms of a bounce or a transport restart at unity, up to 24 dB too loud. Only the echo and space
        // returns still fade in from 0, which is right: their tails were just cleared.
        const bool firstChunk = first;
        if (first) { magicSmooth.reset (targetMagic); first = false; }
        float m = targetMagic;
        for (int i = 0; i < n; ++i) m = magicSmooth.process (targetMagic);
        lastMagic = m;

        const float mix = clampf (s.mix, 0.0f, 1.0f);
        current = resolve (s.flavour, m, s.tone, s.duck, s.variation);
        const auto& p = current;
        const float bpm = clampf (s.bpm, 30.0f, 300.0f);

        Saturator::Params sp;
        sp.drive = p.drive; sp.character = p.character; sp.bias = p.bias; sp.tone = p.satTone;
        sp.mix = p.satMix * mix;
        saturator.setParams (sp);

        TapeEcho::Params ep;
        const bool syncL = p.echoBeatsL > 0, syncR = p.echoBeatsR > 0;
        const bool freeTime = ! syncL && ! syncR;   // Haas / slap times in ms (Wide): THROW goes to the Space instead
        float tL = syncL ? beatsToSeconds (p.echoBeatsL, bpm) : p.echoFreeMsL * 0.001f;
        float tR = syncR ? beatsToSeconds (p.echoBeatsR, bpm) : p.echoFreeMsR * 0.001f;
        {
            // Very long beat-synced echoes at slow tempi are folded down by octaves so they stay musical and fit
            // the tape. Both sides share one factor (the L/R rhythm is kept) and the fold has hysteresis, so a
            // tempo hovering at the boundary never flips it back and forth.
            const float longest = std::max (syncL ? tL : 0.0f, syncR ? tR : 0.0f);
            float f = echoFold;
            while (longest * f > kFoldMax && f > 1.0f / 64.0f) f *= 0.5f;
            while (f < 1.0f && longest * f * 2.0f < kUnfold) f *= 2.0f;
            echoFold = f;
            if (syncL) tL *= f;
            if (syncR) tR *= f;
        }
        ep.timeL = clampf (tL, 0.01f, 2.0f);
        ep.timeR = clampf (tR, 0.01f, 2.0f);

        // THROW: the send is pushed while held; the return (and extra feedback) stays open afterwards so the
        // thrown phrase rings out. New input after the release is normalised by that open return, so it reaches
        // the output only at the flavour's own level (the next phrase is not thrown as well).
        const float thr = s.throwAmount;
        throwHold = std::max (thr, throwHold * std::exp (-(float) n / (3.0f * sr)));
        // Free-time (Wide) throws lengthen the Space decay. The boost holds while the input is silent, so the thrown
        // phrase rings out fully, and lets go within ~30 ms once new material plays (one tank serves both, and the
        // next phrase must get the flavour's normal reverb). It decays in every flavour, so it never goes stale.
        decayHold = std::max (freeTime ? thr : 0.0f, decayHold * std::exp (-(float) n / ((inputActive ? 0.03f : 4.0f) * sr)));
        float echoRet = p.echoLevel, echoSend = 1.0f, spaceRet = p.spaceLevel, spaceIn = 1.0f, decayBoost = 0.0f;
        if (! freeTime)
        {
            ep.feedback = clampf (p.feedback + 0.3f * throwHold * (1.0f - p.feedback), 0.0f, 1.0f);
            echoRet = std::max (p.echoLevel, 0.45f * throwHold);
            echoSend = std::max (p.echoLevel, 0.45f * thr) * (1.0f + 1.5f * thr) / std::max (echoRet, 1.0e-6f);
        }
        else
        {
            // a 10-20 ms Haas line cannot ring out: throw into the Space (longer decay while the throw rings)
            ep.feedback = p.feedback;
            spaceRet = std::max (p.spaceLevel, 0.4f * throwHold);
            spaceIn = std::max (p.spaceLevel, 0.4f * thr) * (1.0f + 1.5f * thr) / std::max (spaceRet, 1.0e-6f);
            decayBoost = 2.5f * decayHold;
        }
        ep.pingPong = p.pingPong; ep.lowCut = p.echoLowCut; ep.highCut = clampf (p.echoHighCut, 800.0f, 16000.0f);
        ep.age = p.age; ep.wow = p.wow; ep.diffusion = p.echoDiffusion; ep.width = p.echoWidth;
        echo.setParams (ep);

        Space::Params rp;
        rp.size = p.size; rp.decay = p.decay + decayBoost; rp.damping = p.damping; rp.preDelay = p.preDelay;
        rp.diffusion = p.spaceDiffusion; rp.modulation = p.modulation; rp.shimmer = p.shimmer;
        rp.shimmerInterval = p.shimmerInterval; rp.lowCut = p.spaceLowCut; rp.width = p.spaceWidth;
        space.setParams (rp);

        Motion::Params mp;
        mp.bpm = bpm; mp.rateBeats = p.motionRateBeats; mp.pan = p.pan; mp.tremolo = p.tremolo;
        mp.filter = p.filter; mp.chorus = p.chorus; mp.shape = p.shape; mp.phase = 0;
        motion.setParams (mp);
        if (s.playing) motion.setTransportBeats (s.ppq);

        MixReady::Params dp;
        dp.amount = p.duckAmount; dp.envelope = p.duckEnvelope; dp.release = p.duckRelease;
        mixReady.setParams (dp);

        tiltTarget = p.wetTilt;
        if (tiltFresh) { tiltSm = tiltTarget; tiltCoefs (tiltSm, loC, hiC); tiltFresh = false; }

        // gains, width and sends move over a fixed 20 ms (or the block, if longer), independent of the host buffer
        const int ramp = std::max (n, rampLen);
        const float bodyWidth = lerp (1.0f, p.bodyWidth, mix);
        if (firstChunk) widthRamp.reset (bodyWidth); else widthRamp.glideTo (bodyWidth, ramp);
        echoGain.glideTo (echoRet * mix, ramp);
        throwSend.glideTo (echoSend, ramp);
        spaceGain.glideTo (spaceRet * mix, ramp);
        spaceSend.glideTo (spaceIn, ramp);
        sendRamp.glideTo (p.echoToSpace, ramp);

        // ---------------------------------------------------------------- input metering + dry copy
        float* dL = dryL.data(); float* dR = dryR.data();
        std::copy (L, L + n, dL);
        if (! mono) std::copy (R, R + n, dR); else std::copy (L, L + n, dR);
        if (mono) meterIn.processMono (dL, n); else meterIn.process (dL, dR, n);

        // ---------------------------------------------------------------- body: drive + width
        float* bR = R;   // body right
        if (mono)
        {
            bR = monoR.data();                // a mono host passes one buffer twice: give the right channel its own scratch
            std::copy (L, L + n, bR);
        }
        saturator.process (L, bR, n);
        for (int i = 0; i < n; ++i)
        {
            const float w = widthRamp.next();
            const float mid = 0.5f * (L[i] + bR[i]);
            const float side = 0.5f * (L[i] - bR[i]);
            sideLp = sanitize (side + (sideLp - side) * widthSplit);   // keep the lows mono: widen only above ~180 Hz
            const float sideOut = sideLp + (side - sideLp) * w;
            L[i] = mid + sideOut;
            bR[i] = mid - sideOut;
        }

        // ---------------------------------------------------------------- echo and space
        float* eL = echoL.data(); float* eR = echoR.data();
        float* xL = echoInL.data(); float* xR = echoInR.data();
        for (int i = 0; i < n; ++i) { const float g = throwSend.next(); xL[i] = g * L[i]; xR[i] = g * bR[i]; }
        echo.process (xL, xR, eL, eR, n);

        float* siL = spaceInL.data(); float* siR = spaceInR.data();
        for (int i = 0; i < n; ++i)
        {
            const float send = sendRamp.next(), in = spaceSend.next();
            siL[i] = in * L[i] + send * eL[i];
            siR[i] = in * bR[i] + send * eR[i];
        }
        float* rL = spaceL.data(); float* rR = spaceR.data();
        space.process (siL, siR, rL, rR, n);

        // ---------------------------------------------------------------- wet bus
        float* wL = wetL.data(); float* wR = wetR.data();
        for (int i0 = 0; i0 < n; i0 += kTiltStep)
        {
            const int i1 = std::min (n, i0 + kTiltStep);
            Coefs dLo, dHi;   // per-sample coefficient increments (zero once the glide has settled)
            Coefs endLo = loC, endHi = hiC;
            const bool gliding = std::abs (tiltTarget - tiltSm) > 0.0f;
            if (gliding)
            {
                // a partial sub-block advances the glide by its own length (glide time independent of block size)
                const float c = (i1 - i0) == kTiltStep ? tiltCoef : 1.0f - std::exp (-(float) (i1 - i0) / (0.02f * sr));
                tiltSm += (tiltTarget - tiltSm) * c;
                if (std::abs (tiltTarget - tiltSm) < 0.005f) tiltSm = tiltTarget;
                tiltCoefs (tiltSm, endLo, endHi);
                const float inv = 1.0f / (float) (i1 - i0);
                dLo = Coefs::step (loC, endLo, inv);
                dHi = Coefs::step (hiC, endHi, inv);
            }
            for (int i = i0; i < i1; ++i)
            {
                if (gliding) { loC.add (dLo); hiC.add (dHi); }
                const float ge = echoGain.next(), gs = spaceGain.next();
                wL[i] = tdf2 (tiltHigh[0], hiC, tdf2 (tiltLow[0], loC, ge * eL[i] + gs * rL[i]));
                wR[i] = tdf2 (tiltHigh[1], hiC, tdf2 (tiltLow[1], loC, ge * eR[i] + gs * rR[i]));
            }
            loC = endLo; hiC = endHi;   // exact at the end of every sub-block
        }
        motion.process (wL, wR, n);

        double wetPreE = 0;
        for (int i = 0; i < n; ++i) wetPreE += (double) wL[i] * wL[i] + (double) wR[i] * wR[i];
        mixReady.process (wL, wR, L, bR, n);
        double wetE = 0;
        for (int i = 0; i < n; ++i) wetE += (double) wL[i] * wL[i] + (double) wR[i] * wR[i];

        // ---------------------------------------------------------------- sum, loudness match, output
        for (int i = 0; i < n; ++i) { L[i] += wL[i]; bR[i] += wR[i]; }
        if (mono)
        {
            // measure what a mono host actually receives (the fold below), as one channel
            float* fold = echoInL.data();   // free again once the echo has run
            for (int i = 0; i < n; ++i) fold[i] = 0.5f * (L[i] + bR[i]);
            meterOut.processMono (fold, n);
        }
        else meterOut.process (L, bR, n);

        const float inLufs = meterIn.shortTermLufs(), outLufs = meterOut.shortTermLufs();
        if (s.autoGain) autoGain.update (inLufs, outLufs, n);
        const float ag = s.autoGain ? autoGain.gain() : 1.0f;
        const float trim = dbToGain (s.outputDb);
        // The knee's dry reference follows the user's Output gain (gliding in step with the output ramp), and auto
        // gain may only lower it: an automatic boost never raises the ceiling.
        if (firstChunk) { outGain.reset (ag * trim); userGain.reset (trim); }
        else            { outGain.glideTo (ag * trim, ramp); userGain.glideTo (trim, ramp); }
        double inE = 0, outE = 0;
        float inPk = 0.0f, outPk = 0.0f;
        uint32_t fixedHere = 0;
        for (int i = 0; i < n; ++i)
        {
            const float g = outGain.next();
            const float gr = std::min (g, userGain.next());
            L[i] = safety (L[i] * g, std::abs (dL[i] * gr), fixedHere);
            bR[i] = safety (bR[i] * g, std::abs (dR[i] * gr), fixedHere);
            inE += (double) dL[i] * dL[i] + (double) dR[i] * dR[i];
            outE += (double) L[i] * L[i] + (double) bR[i] * bR[i];
            inPk = std::max (inPk, std::max (std::abs (dL[i]), std::abs (dR[i])));
            outPk = std::max (outPk, std::max (std::abs (L[i]), std::abs (bR[i])));
        }
        if (fixedHere != 0) repaired.fetch_add (fixedHere, std::memory_order_relaxed);   // one lock-free add per chunk
        if (mono)   // mono hosts: fold the stereo result; the OUT meter reads what the host actually receives
        {
            outPk = 0.0f;
            for (int i = 0; i < n; ++i) { L[i] = 0.5f * (L[i] + bR[i]); outPk = std::max (outPk, std::abs (L[i])); }
        }
        accumulatePeak (inPeakAcc, std::isfinite (inPk) ? inPk : 0.0f);
        accumulatePeak (outPeakAcc, outPk);

        // ---------------------------------------------------------------- telemetry
        const double norm = 1.0 / (2.0 * n);
        inputActive = inE * norm > 1.0e-6;
        auto todb = [] (double e) { return (float) (10.0 * std::log10 (e + 1e-12)); };
        CharmTelemetry& t = telemetry.back();
        t.inDb = todb (inE * norm); t.outDb = todb (outE * norm); t.wetDb = todb (wetE * norm);
        t.inLufs = inLufs; t.outLufs = outLufs;
        t.autoGainDb = gainToDb (ag);
        t.duckDb = wetPreE > 1e-12 ? std::min (0.0f, (float) (10.0 * std::log10 ((wetE + 1e-15) / (wetPreE + 1e-15)))) : 0.0f;
        t.drive = clampf (p.drive * mix, 0.0f, 1.0f);
        t.echo = clampf (2.0f * p.echoLevel * mix, 0.0f, 1.0f);
        t.space = clampf (2.5f * p.spaceLevel * mix, 0.0f, 1.0f);
        t.motion = clampf (p.pan + p.tremolo + p.filter + p.chorus, 0.0f, 1.0f) * mix;
        t.width = clampf ((p.bodyWidth - 1.0f) * 2.0f, 0.0f, 1.0f) * mix;
        t.echoMsL = 1000.0f * ep.timeL; t.echoMsR = 1000.0f * ep.timeR;
        t.bpm = bpm; t.hostTempo = s.hostTempo;
        const double beats = s.playing ? s.ppq : freeBeats;
        freeBeats += (double) n / sr * bpm / 60.0;
        t.motionPhase = (float) std::fmod (beats, 1.0);
        t.magic = m; t.flavour = s.flavour; t.throwAmount = s.throwAmount;
        t.serial = ++serial;
        telemetry.publish();
    }

    /** Lock-free running max (the audio thread raises it, the UI thread takes and clears it). */
    static void accumulatePeak (std::atomic<float>& acc, float v) noexcept
    {
        for (float cur = acc.load (std::memory_order_relaxed); v > cur && ! acc.compare_exchange_weak (cur, v, std::memory_order_relaxed);) {}
    }

    /** Safety soft knee against runaway feedback, relative to the dry level at the same sample (scaled by the
        user's Output gain, never raised by auto gain): the dry programme itself is never shaped (MAGIC 0 is an
        identity at any level, hot float signals pass), only what the effect adds on top of it is limited.
        With the (Output-scaled) dry below -1 dBFS the result stays <= 0 dBFS.
        Last line of defence: a non-finite sample (from a module fault or a NaN/inf the host fed in) leaves as
        silence, never as NaN/inf, which would poison every plugin and bus downstream. Each one is counted
        (repairedSamples()), so the repair never hides a fault from the tests. */
    static float safety (float x, float dryAbs, uint32_t& fixedCount) noexcept
    {
        if (! std::isfinite (x)) { ++fixedCount; return 0.0f; }
        const float knee = std::max (0.891f, dryAbs);           // -1 dBFS, or the dry sample itself if hotter
        const float ceil = std::max (1.0f, dryAbs + 0.109f);
        const float a = std::abs (x);
        if (a <= knee) return x;
        const float y = knee + (ceil - knee) * fastTanh ((a - knee) / (ceil - knee));
        return std::copysign (std::min (y, ceil), x);
    }

    float sr = 48000.0f;
    int maxBlock = 512;

    Saturator saturator;
    TapeEcho echo;
    Space space;
    Motion motion;
    MixReady mixReady;
    LoudnessMeter meterIn, meterOut;
    AutoGain autoGain;

    std::vector<float> dryL, dryR, monoR, echoInL, echoInR, echoL, echoR, spaceInL, spaceInR, spaceL, spaceR, wetL, wetR;
    std::array<Biquad, 2> tiltLow, tiltHigh;
    float tiltSm = 0, tiltTarget = 0, tiltCoef = 0.05f;
    Coefs loC, hiC;   // current wet tilt shelf coefficients (shared by both channels)
    bool tiltFresh = true;
    float sideLp = 0, widthSplit = 0.97f;
    OnePole magicSmooth;
    float lastMagic = 0;
    int rampLen = 960;
    Ramp widthRamp, echoGain, spaceGain, sendRamp, outGain, userGain, throwSend, spaceSend;
    float throwHold = 0, decayHold = 0, echoFold = 1.0f;
    bool inputActive = false;   // the previous chunk's dry input was above -60 dBFS
    ClearSpans clearer;
    bool first = true;
    double freeBeats = 0;

    ResolvedParams current;
    TripleBuffer<CharmTelemetry> telemetry;
    uint32_t serial = 0;
    static_assert (std::atomic<uint32_t>::is_always_lock_free, "the repair counter is updated on the audio thread");
    std::atomic<uint32_t> repaired { 0 };   // see repairedSamples()
    std::atomic<float> inPeakAcc { 0.0f }, outPeakAcc { 0.0f };   // sample peaks since the UI last pulled a frame
};
} // namespace charm
