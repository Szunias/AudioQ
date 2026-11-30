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
        lastTilt = 1.0e9f;
        widthSplit = std::exp (-kTwoPi * 180.0f / sr);
        reset();
    }

    void reset()
    {
        saturator.reset(); echo.reset(); space.reset(); motion.reset(); mixReady.reset();
        meterIn.reset(); meterOut.reset(); autoGain.reset();
        for (auto& b : tiltLow) b.reset();
        for (auto& b : tiltHigh) b.reset();
        sideLp = 0;
        magicSmooth.reset (lastMagic);
        widthRamp.reset (1.0f); echoGain.reset (0.0f); spaceGain.reset (0.0f); sendRamp.reset (0.0f);
        outGain.reset (1.0f); throwSend.reset (1.0f); throwHold = 0;
        first = true;
    }

    /** In-place stereo processing. left/right may alias (mono: pass the same pointer twice). */
    void process (float* left, float* right, int n, const Settings& s)
    {
        for (int off = 0; off < n; off += maxBlock)
            processChunk (left + off, right + off, std::min (maxBlock, n - off), s, left == right);
    }

    const VisTap& getVisTap() const noexcept { return vis; }
    /** UI thread: copies the newest telemetry frame into t; returns false if nothing new arrived. */
    bool pullTelemetry (CharmTelemetry& t) noexcept
    {
        if (! telemetry.acquire()) return false;
        t = telemetry.front();
        return true;
    }

    /** The resolved parameter set last used (for the UI / tests). */
    ResolvedParams lastResolved() const noexcept { return current; }

private:
    void processChunk (float* L, float* R, int n, const Settings& s, bool mono)
    {
        // ---------------------------------------------------------------- parameters (block rate)
        const float targetMagic = clampf (s.magic, 0.0f, 1.0f);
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
        const float tL = p.echoBeatsL > 0 ? beatsToSeconds (p.echoBeatsL, bpm) : p.echoFreeMsL * 0.001f;
        const float tR = p.echoBeatsR > 0 ? beatsToSeconds (p.echoBeatsR, bpm) : p.echoFreeMsR * 0.001f;
        ep.timeL = clampf (fitEcho (tL), 0.01f, 2.0f);
        ep.timeR = clampf (fitEcho (tR), 0.01f, 2.0f);
        // THROW: the send is pushed while held; the tail is allowed to ring out after release
        throwHold = std::max (clampf (s.throwAmount, 0.0f, 1.0f), throwHold * std::exp (-(float) n / (3.0f * sr)));
        ep.feedback = clampf (p.feedback + 0.3f * throwHold * (1.0f - p.feedback), 0.0f, 1.0f);
        ep.pingPong = p.pingPong; ep.lowCut = p.echoLowCut; ep.highCut = clampf (p.echoHighCut, 800.0f, 16000.0f);
        ep.age = p.age; ep.wow = p.wow; ep.diffusion = p.echoDiffusion; ep.width = p.echoWidth;
        echo.setParams (ep);

        Space::Params rp;
        rp.size = p.size; rp.decay = p.decay; rp.damping = p.damping; rp.preDelay = p.preDelay;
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

        if (std::abs (p.wetTilt - lastTilt) > 0.01f)
        {
            lastTilt = p.wetTilt;
            for (auto& b : tiltLow)  { const float z1 = b.z1, z2 = b.z2; b.set (Biquad::Type::lowShelf, 320.0f, 0.6f, -0.5f * p.wetTilt, sr); b.z1 = z1; b.z2 = z2; }
            for (auto& b : tiltHigh) { const float z1 = b.z1, z2 = b.z2; b.set (Biquad::Type::highShelf, 3200.0f, 0.6f, 0.5f * p.wetTilt, sr); b.z1 = z1; b.z2 = z2; }
        }

        widthRamp.setTarget (lerp (1.0f, p.bodyWidth, mix), n);
        echoGain.setTarget (std::max (p.echoLevel, 0.45f * throwHold) * mix, n);
        throwSend.setTarget (1.0f + 1.5f * clampf (s.throwAmount, 0.0f, 1.0f), n);
        spaceGain.setTarget (p.spaceLevel * mix, n);
        sendRamp.setTarget (p.echoToSpace, n);

        // ---------------------------------------------------------------- input metering + dry copy
        float* dL = dryL.data(); float* dR = dryR.data();
        std::copy (L, L + n, dL);
        if (! mono) std::copy (R, R + n, dR); else std::copy (L, L + n, dR);
        meterIn.process (dL, dR, n);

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
            const float send = sendRamp.next();
            siL[i] = L[i] + send * eL[i];
            siR[i] = bR[i] + send * eR[i];
        }
        float* rL = spaceL.data(); float* rR = spaceR.data();
        space.process (siL, siR, rL, rR, n);

        // ---------------------------------------------------------------- wet bus
        float* wL = wetL.data(); float* wR = wetR.data();
        for (int i = 0; i < n; ++i)
        {
            const float ge = echoGain.next(), gs = spaceGain.next();
            wL[i] = tiltHigh[0].process (tiltLow[0].process (ge * eL[i] + gs * rL[i]));
            wR[i] = tiltHigh[1].process (tiltLow[1].process (ge * eR[i] + gs * rR[i]));
        }
        motion.process (wL, wR, n);

        double wetPreE = 0;
        for (int i = 0; i < n; ++i) wetPreE += (double) wL[i] * wL[i] + (double) wR[i] * wR[i];
        mixReady.process (wL, wR, L, bR, n);
        double wetE = 0;
        for (int i = 0; i < n; ++i) wetE += (double) wL[i] * wL[i] + (double) wR[i] * wR[i];

        // ---------------------------------------------------------------- sum, loudness match, output
        for (int i = 0; i < n; ++i) { L[i] += wL[i]; bR[i] += wR[i]; }
        meterOut.process (L, bR, n);

        const float inLufs = meterIn.shortTermLufs(), outLufs = meterOut.shortTermLufs();
        if (s.autoGain) autoGain.update (inLufs, outLufs, n);
        const float ag = s.autoGain ? autoGain.gain() : 1.0f;
        outGain.setTarget (ag * dbToGain (clampf (s.outputDb, -24.0f, 24.0f)), n);

        double inE = 0, outE = 0;
        for (int i = 0; i < n; ++i)
        {
            const float g = outGain.next();
            L[i] = safety (L[i] * g);
            bR[i] = safety (bR[i] * g);
            inE += (double) dL[i] * dL[i] + (double) dR[i] * dR[i];
            outE += (double) L[i] * L[i] + (double) bR[i] * bR[i];
            vis.push (0.5f * (dL[i] + dR[i]), 0.5f * (wL[i] + wR[i]));
        }
        if (mono) { /* mono hosts: fold the stereo result */ for (int i = 0; i < n; ++i) L[i] = 0.5f * (L[i] + bR[i]); }

        // ---------------------------------------------------------------- telemetry
        const double norm = 1.0 / (2.0 * n);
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

    /** Very long beat-synced echoes at slow tempi are folded down by halving so they stay musical and fit the buffer. */
    static float fitEcho (float seconds) noexcept
    {
        while (seconds > 1.5f) seconds *= 0.5f;
        return seconds;
    }

    /** Transparent below -1 dBFS; soft knee above, never exceeding 0 dBFS. Protects against self-oscillating feedback. */
    static float safety (float x) noexcept
    {
        constexpr float knee = 0.891f;   // -1 dBFS
        const float a = std::abs (x);
        if (a <= knee) return x;
        const float over = (a - knee) / (1.0f - knee);
        const float y = knee + (1.0f - knee) * fastTanh (over);
        return std::copysign (std::min (y, 1.0f), x);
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
    float lastTilt = 1.0e9f;
    float sideLp = 0, widthSplit = 0.97f;
    OnePole magicSmooth;
    float lastMagic = 0;
    Ramp widthRamp, echoGain, spaceGain, sendRamp, outGain, throwSend;
    float throwHold = 0;
    bool first = true;
    double freeBeats = 0;

    ResolvedParams current;
    VisTap vis;
    TripleBuffer<CharmTelemetry> telemetry;
    uint32_t serial = 0;
};
} // namespace charm
