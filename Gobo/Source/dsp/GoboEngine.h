#pragma once

#include <juce_dsp/juce_dsp.h>
#include "BleedCanceller.h"
#include "BandLayout.h"
#include "RealFFT.h"
#include "GoboTelemetry.h"
#include "OffsetFinder.h"
#include "TripleBuffer.h"
#include <atomic>

/** Plain parameter snapshot handed to the engine once per block. */
struct GoboParams
{
    enum Mode    { track = 0, learn, hold };
    enum RefMode { autoRef = 0, monoSum, dual };
    enum Source  { playback = 0, closeMic };
    enum Listen  { output = 0, removed, model, input };

    static constexpr float kFullReductionDb = -60.0f;   // bottom of the range means "Full"

    float reductionDb  = kFullReductionDb;
    float residual     = 0.6f;     // 0..2 (beta)
    float floorDb      = -20.0f;
    int   mode         = track;
    float learnTimeSec = 8.0f;     // cap
    float speed        = 0.5f;     // 0..1
    float pathMs       = 80.0f;
    int   lookaheadIdx = 2;        // {0, 1, 3, 10} ms
    float refOffsetMs  = 0.0f;     // 0..500 ms
    int   refMode      = autoRef;
    int   source       = playback;
    float proximityDb  = 0.0f;
    float focusLowHz   = 20.0f;
    float focusHighHz  = 20000.0f;
    float refGateDb    = -70.0f;
    int   listen       = output;
    float mix          = 1.0f;
    float outputDb     = 0.0f;
    bool  bypass       = false;

    static float lookaheadMs (int idx) noexcept
    {
        static constexpr float v[] = { 0.0f, 1.0f, 3.0f, 10.0f };
        return v[juce::jlimit (0, 3, idx)];
    }

    /** Kalman tracking time constant for the Speed control: 20 s .. 0.2 s. */
    static float trackingSeconds (float speed) noexcept
    {
        return 20.0f * std::pow (0.01f, juce::jlimit (0.0f, 1.0f, speed));
    }
};

/**
    GoboEngine — the complete GOBO signal path.

        mic --[delay Dmax]--------------------------+--> canceller --e, yhat--> WOLA post --> out
        ref --[delay Dmax - lookahead + refOffset]--+

    1. Linear canceller (BleedCanceller): learns the bleed path from the
       reference into the mic and predicts the bleed (yhat), hop by hop.
    2. Never-worse protection: snapshot rollback when the canceller makes the
       signal louder (Track/Learn), subtraction gate (Hold), and a per-band
       output <= input clamp in the post stage.
    3. WOLA post stage (sqrt-Hann, N = 4 hops, perfect reconstruction):
         L = M - alpha * Yhat               exact, phase-coherent subtraction
         O = clamp * G * L                  optional residual suppressor
       G comes from a regression of the residual power on the model power per
       ERB band (only on bleed-dominant frames) plus a late-tail term that
       extends the learned path's decay beyond the model length.
    4. Listen (output / removed / model / input-matched), mix, output gain and
       bypass are applied in the spectral domain on the same aligned grid.

    Latency = N + Dmax samples and never changes at a given sample rate.

    Threading: everything except prepare() and the model/telemetry exchange
    runs on the audio thread. The learned model leaves through a wait-free
    triple buffer and enters through a try-locked hand-off, so saving or
    loading a session never makes the audio thread wait or skip cancellation.
*/
class GoboEngine
{
public:
    static constexpr float kMaxLookaheadMs = 10.0f;
    static constexpr float kMaxPathMs      = 250.0f;
    static constexpr float kMaxRefOffsetMs = 500.0f;
    static constexpr int   kOverlap        = 4;

    GoboEngine() = default;

    static int hopForRate (double sr) noexcept
    {
        const int target = juce::roundToInt (256.0 * sr / 48000.0);
        return juce::jlimit (128, 1024, juce::nextPowerOfTwo (juce::jmax (1, target - target / 3)));
    }

    /** Lookahead and reference offset in whole samples at rate sr, as the signal path applies them. */
    static int lookaheadSamples (int idx, double sr) noexcept { return juce::roundToInt (GoboParams::lookaheadMs (idx) * 0.001 * sr); }
    static int refOffsetSamples (float ms, double sr) noexcept { return juce::roundToInt (juce::jlimit (0.0f, kMaxRefOffsetMs, ms) * 0.001 * sr); }

    static int latencyFor (double sr) noexcept
    {
        return kOverlap * hopForRate (sr) + (int) std::ceil (kMaxLookaheadMs * 0.001 * sr);
    }

    int getLatencySamples() const noexcept { return N + maxLookahead; }
    int getHop() const noexcept            { return B; }
    double getSampleRate() const noexcept  { return sampleRate; }
    bool isPrepared() const noexcept       { return preparedFlag; }

    void setOffsetFinder (OffsetFinder* f) noexcept { finder = f; }

    /** Test hook: logs main channel 0's applied post-stage band gains (dB, numBands per frame). */
    void setDebugGainLog (float* dst, int capacityFloats) noexcept { gainLog = dst; gainLogCap = capacityFloats; gainLogCount = 0; }
    int getDebugGainLogCount() const noexcept { return gainLogCount; }
    const BandLayout& getBandLayout() const noexcept { return layout; }
    float getBandLocalRatio (int b) const noexcept { return bandLocalRatio[(size_t) b]; }
    const BleedCanceller& getCanceller() const noexcept { return canceller; }

    /** Test hook (call between process() calls): the most canceller FFTs any single process() call has run
        since the previous call, then starts over. Whole-model work must never land in one callback. */
    int takeMaxCallbackFfts() noexcept { const int m = maxCallbackFfts; maxCallbackFfts = 0; return m; }

    //==============================================================================
    void prepare (double sr, int maxBlockSize, int numMainChannels)
    {
        sampleRate = sr;
        numMain    = juce::jlimit (1, 2, numMainChannels);
        B          = hopForRate (sr);
        N          = kOverlap * B;
        K          = N / 2 + 1;
        maxBlock   = juce::jmax (1, maxBlockSize);

        maxLookahead  = (int) std::ceil (kMaxLookaheadMs * 0.001 * sr);
        maxPartitions = (int) std::ceil ((kMaxPathMs + kMaxLookaheadMs) * 0.001 * sr / B);
        const int maxRefDelay = maxLookahead + (int) std::ceil (kMaxRefOffsetMs * 0.001 * sr);

        canceller.prepare (B, maxPartitions, numMain);
        const size_t coeffs = (size_t) maxPartitions * (size_t) (B + 1);
        for (auto* snap : { &snapshot, &learnRef })
            for (auto& row : *snap)
                for (auto& f : row)
                {
                    f.Wre.assign (coeffs, 0.0f);
                    f.Wim.assign (coeffs, 0.0f);
                }
        {
            // Consumers (saveModel / copyLatestImpulseResponse) must never see a snapshot published
            // at the previous rate against vectors sized for the new one.
            const juce::ScopedLock sl (consumerLock);
            for (int i = 0; i < 3; ++i)
            {
                auto& m = modelOut.slot (i);
                for (auto& row : m.re) for (auto& v : row) v.assign (coeffs, 0.0f);
                for (auto& row : m.im) for (auto& v : row) v.assign (coeffs, 0.0f);
                m.serial = 0;
                m.B = 0;
                m.P = 0;
                m.epoch = 0;
                for (auto& row : m.used) row.fill (false);
            }
            modelEpoch.fetch_add (1);
        }
        shiftTemp.assign ((size_t) maxPartitions * (size_t) B, 0.0f);

        fft = std::make_unique<RealFFT> (juce::roundToInt (std::log2 ((double) N)));
        window.assign ((size_t) N, 0.0f);
        double wsum = 0.0;
        for (int i = 0; i < N; ++i)
        {
            const double hann = 0.5 - 0.5 * std::cos (2.0 * juce::MathConstants<double>::pi * i / N);
            window[(size_t) i] = (float) std::sqrt (hann);
            wsum += window[(size_t) i];
        }
        double s = 0.0;
        for (int k = 0; k < kOverlap; ++k)
            s += (double) window[(size_t) (k * B)] * window[(size_t) (k * B)];
        olaScale  = (float) (1.0 / s);
        powerNorm = (float) (4.0 / (wsum * wsum));

        layout.build (sr, N, 20.0, 20000.0, 1.0, 2.0);

        // Canceller-grid bins -> post-stage bands (same triangular weights by frequency)
        const int Kc = B + 1;
        cancBand.assign ((size_t) Kc, 0);
        cancWeight.assign ((size_t) Kc, 1.0f);
        for (int k = 0; k < Kc; ++k)
        {
            const double e = BandLayout::hzToErbRate (k * sr / (2.0 * B));
            int b = 0;
            float wgt = 1.0f;
            if (e >= layout.erbRate[(size_t) layout.numBands - 1]) { b = layout.numBands - 2; wgt = 0.0f; }
            else if (e > layout.erbRate[0])
            {
                while (b < layout.numBands - 2 && e >= layout.erbRate[(size_t) b + 1]) ++b;
                wgt = (float) (1.0 - (e - layout.erbRate[(size_t) b]) / (layout.erbRate[(size_t) b + 1] - layout.erbRate[(size_t) b]));
            }
            cancBand[(size_t) k] = b;
            cancWeight[(size_t) k] = wgt;
        }
        for (auto& lt : lateTail) lt.assign ((size_t) Kc, 0.0f);

        for (int c = 0; c < 2; ++c)
        {
            micRing[(size_t) c].assign ((size_t) N, 0.0f);
            yRing[(size_t) c].assign ((size_t) N, 0.0f);
            outAcc[(size_t) c].assign ((size_t) N, 0.0f);
            hopMic[(size_t) c].assign ((size_t) B, 0.0f);
            hopY[(size_t) c].assign ((size_t) B, 0.0f);
            hopE[(size_t) c].assign ((size_t) B, 0.0f);
            hopKey[(size_t) c].assign ((size_t) B, 0.0f);
            specM[(size_t) c].assign ((size_t) N * 2, 0.0f);
            specY[(size_t) c].assign ((size_t) N * 2, 0.0f);
        }
        // process() works in chunks of at most one hop, so per-chunk buffers never need more
        rawMic.assign ((size_t) B, 0.0f);
        rawRef.assign ((size_t) B, 0.0f);
        binAlpha.assign ((size_t) K, 1.0f);
        binScratch.assign ((size_t) K, 0.0f);
        specScratchM.assign ((size_t) K, 0.0f);
        specScratchY.assign ((size_t) K, 0.0f);
        specScratchO.assign ((size_t) K, 0.0f);
        cancMask.assign ((size_t) Kc, 1.0f);
        for (auto& ms : muScale) ms.assign ((size_t) Kc, 1.0f);

        micDelayCap = juce::nextPowerOfTwo (maxLookahead + B + 1);
        keyDelayCap = juce::nextPowerOfTwo (maxRefDelay + B + 1);
        for (auto& d : micDelay) d.assign ((size_t) micDelayCap, 0.0f);
        for (auto& d : keyDelay) d.assign ((size_t) keyDelayCap, 0.0f);

        for (int i = 0; i < GoboTelemetry::kSpectrumPoints; ++i)
        {
            const double f0 = 20.0 * std::pow (1000.0, (double) i / GoboTelemetry::kSpectrumPoints);
            const double f1 = 20.0 * std::pow (1000.0, (double) (i + 1) / GoboTelemetry::kSpectrumPoints);
            specLo[(size_t) i] = juce::jlimit (0, K - 1, (int) std::floor (f0 * N / sr));
            specHi[(size_t) i] = juce::jlimit (specLo[(size_t) i], K - 1, (int) std::ceil (f1 * N / sr));
        }

        lastFocusLo = lastFocusHi = -1.0f;
        appliedLookaheadIdx = -1;
        appliedRefOffset = -1;
        appliedTopologyKey = -1;
        modelStep = 0;
        resetAll();
        preparedFlag = true;
    }

    /** Clears all audio history (delay lines, FIFOs, meters) but keeps the learned path.
        This is what AudioProcessor::reset() maps to: hosts call it on transport changes. */
    void clearBuffers() noexcept
    {
        canceller.clearHistory();
        for (auto* v : { &micRing, &yRing, &outAcc })
            for (auto& r : *v) std::fill (r.begin(), r.end(), 0.0f);
        for (auto& d : micDelay) std::fill (d.begin(), d.end(), 0.0f);
        for (auto& d : keyDelay) std::fill (d.begin(), d.end(), 0.0f);
        for (auto& lt : lateTail) std::fill (lt.begin(), lt.end(), 0.0f);
        tailDecay.fill (0.0f);
        micWrite = keyWrite = writePos = hopCount = 0;
        resetMeters();
        guardOverHops = inflateHops = guardLatchHops = guardQuietHops = snapshotTimer = 0;
        cancelGate = 1.0f;
    }

    /** Clears everything including the learned path (not concurrently with process()). */
    void resetAll() noexcept
    {
        canceller.reset();
        clearBuffers();
        snapshotValid = false;
        learnElapsed = 0.0f;
        learnComplete.store (false);
        lastMode = -1;
        convergedSec = 0.0f;
        pathTrustedShared.store (false);
        guardCount = 0;
        clearRealign();
        autoDual = false;
        autoTimer = autoDwell = 0.0f;
    }

    void setParams (const GoboParams& p) noexcept { params = p; }

    /** Any thread: forget the learned path (applied at the next hop). */
    void requestResetPath() noexcept
    {
        resetRequest.store (true);
        modelEpoch.fetch_add (1);   // consumers drop the pre-reset snapshot at once (even while suspended)
    }

    /** Any thread: start a fresh Learn pass (applied at the next hop). */
    void requestLearn() noexcept
    {
        learnRequestedGen.fetch_add (1);
        learnRequest.store (true);
    }

    /** True once the Learn pass that was requested last has locked. A pass that finished
        before the latest requestLearn() does not count (the audio thread may not have seen
        the new request yet). */
    /** True once after a queued model was rejected (wrong rate / hop / corrupt): the path is empty. */
    bool consumeModelRejected() noexcept { return modelRejected.exchange (false); }

    /** Increments every time a Learn pass locks (an event, unlike the isLearnComplete() level). */
    uint32_t getLearnLockCount() const noexcept { return learnLockCount.load(); }

    bool isLearnComplete() const noexcept
    {
        return learnComplete.load() && learnCompletedGen.load() == learnRequestedGen.load();
    }

    /** Coarse health readout for message-thread automation (any thread). */
    float getErleEstimate() const noexcept    { return erleShared.load(); }
    bool  isReferenceActive() const noexcept  { return refActiveShared.load(); }

    /** Any thread: true while the engine holds a path it trusts (a restored model, or one that has
        converged), i.e. something Hold can freeze. A requested reset counts as no path. */
    bool hasTrustedPath() const noexcept      { return pathTrustedShared.load() && ! resetRequest.load(); }

    /** Single consumer (the editor). */
    TripleBuffer<GoboTelemetry>& getTelemetry() noexcept        { return telemetry; }
    TripleBuffer<GoboPathSnapshot>& getPathSnapshot() noexcept  { return pathOut; }

    //==============================================================================
    /** Processes one block in place. key may be nullptr / 0 channels (no sidechain). */
    void process (float* const* main, int numMainCh, const float* const* key, int numKeyCh, int numSamples) noexcept
    {
        const uint64_t fftsAtStart = canceller.getFftCount();
        const int nm = juce::jmin (numMainCh, numMain);
        const int nk = key != nullptr ? juce::jmin (numKeyCh, 2) : 0;
        refConnected = nk > 0;
        numKeyChannels = nk;

        applyPendingModel();
        applyStructuralParams (nk);

        const int la = lookaheadSamples (params.lookaheadIdx, sampleRate);
        const int off = refOffsetSamples (params.refOffsetMs, sampleRate);
        const int keyDelaySamples = juce::jmax (0, maxLookahead - la + off);
        const int mask = N - 1;
        const int mMask = micDelayCap - 1, kMask = keyDelayCap - 1;

        int done = 0;
        while (done < numSamples)
        {
            const int n = juce::jmin (B - hopCount, numSamples - done);

            for (int c = 0; c < numMain; ++c)
            {
                float* io = c < nm ? main[c] + done : nullptr;
                auto& d = micDelay[(size_t) c];
                float* acc = outAcc[(size_t) c].data();
                float* hm = hopMic[(size_t) c].data() + hopCount;

                for (int i = 0; i < n; ++i)
                {
                    const int w = (micWrite + i) & mMask;
                    float x = io != nullptr ? io[i] : 0.0f;
                    if (! std::isfinite (x)) x = 0.0f;
                    x = juce::jlimit (-64.0f, 64.0f, x);
                    if (c == 0) rawMic[(size_t) i] = x;
                    d[(size_t) w] = x;
                    hm[i] = d[(size_t) ((w - maxLookahead) & mMask)];

                    const int idx = (writePos + i) & mask;
                    const float y = acc[idx];
                    acc[idx] = 0.0f;
                    if (io != nullptr) io[i] = y;
                }
            }

            for (int r = 0; r < 2; ++r)
            {
                auto& d = keyDelay[(size_t) r];
                const float* src = nk == 0 ? nullptr : (r < nk ? key[r] + done : key[0] + done);
                float* hk = hopKey[(size_t) r].data() + hopCount;
                for (int i = 0; i < n; ++i)
                {
                    const int w = (keyWrite + i) & kMask;
                    float x = src != nullptr ? src[i] : 0.0f;
                    if (! std::isfinite (x)) x = 0.0f;
                    x = juce::jlimit (-64.0f, 64.0f, x);
                    if (r == 0) rawRef[(size_t) i] = x;
                    else        rawRef[(size_t) i] = 0.5f * (rawRef[(size_t) i] + x);
                    d[(size_t) w] = x;
                    hk[i] = d[(size_t) ((w - keyDelaySamples) & kMask)];
                }
            }

            if (finder != nullptr)
                finder->push (rawMic.data(), rawRef.data(), n, lastRefActive);

            micWrite = (micWrite + n) & mMask;
            keyWrite = (keyWrite + n) & kMask;
            writePos = (writePos + n) & mask;
            hopCount += n;
            done     += n;

            if (hopCount == B)
            {
                hopCount = 0;
                runHop();
            }
        }
        maxCallbackFfts = juce::jmax (maxCallbackFfts, (int) (canceller.getFftCount() - fftsAtStart));
    }

    //==============================================================================
    // Model exchange

    /** Latest learned model published by the audio thread (any non-audio thread).
        Returns false if nothing has been published for the current model yet. */
    bool saveModel (juce::MemoryOutputStream& out)
    {
        const juce::ScopedLock sl (consumerLock);
        modelOut.acquire();
        const auto& m = modelOut.front();
        if (m.serial == 0 || m.B <= 0 || m.B != B || m.epoch != modelEpoch.load())
            return false;

        const size_t n = (size_t) m.P * (size_t) (m.B + 1);
        for (int c = 0; c < 2; ++c)
            for (int f = 0; f < 2; ++f)
                if (m.used[(size_t) c][(size_t) f]
                    && (n > m.re[(size_t) c][(size_t) f].size() || n > m.im[(size_t) c][(size_t) f].size()))
                    return false;
        out.writeInt (kModelMagic);
        out.writeInt (2);
        out.writeInt (m.B);
        out.writeInt (m.P);
        out.writeDouble (m.sampleRate);
        out.writeInt (m.topologyKey);
        out.writeInt (m.lookaheadIdx);
        out.writeInt (m.refOffsetSamples);
        for (int c = 0; c < 2; ++c)
            for (int f = 0; f < 2; ++f)
            {
                out.writeBool (m.used[(size_t) c][(size_t) f]);
                if (! m.used[(size_t) c][(size_t) f]) continue;
                out.write (m.re[(size_t) c][(size_t) f].data(), sizeof (float) * n);
                out.write (m.im[(size_t) c][(size_t) f].data(), sizeof (float) * n);
            }
        return true;
    }

    /** Queues a model blob; the audio thread adopts it at its next block (or
        immediately via applyPendingModelNow() when audio is not running). */
    void queueModel (const juce::MemoryBlock& blob)
    {
        {
            const juce::SpinLock::ScopedLockType sl (pendingLock);
            pendingBlob = blob;
        }
        resetRequest.store (false);   // a model queued after a reset supersedes it
        pendingReady.store (true);
    }

    bool hasPendingModel() const noexcept { return pendingReady.load(); }

    /** Any thread: reads a model blob's header. False if it is not a complete GOBO model. */
    static bool readModelHeader (const juce::MemoryBlock& blob, int& hop, int& partitions, double& rate)
    {
        juce::MemoryInputStream in (blob.getData(), blob.getSize(), false);
        if (blob.getSize() < 40 || in.readInt() != kModelMagic || in.readInt() != 2)
            return false;
        hop = in.readInt();
        partitions = in.readInt();
        rate = in.readDouble();
        return modelLayoutValid (blob, hop, partitions, rate);
    }

    /** Any thread, allocates nothing: true if `blob` is a complete model of `partitions` x `hop`
        coefficients at `rate`: no longer than a legal model at that rate (Path length + lookahead),
        and the coefficient data of every used filter is present. A session's model blob is untrusted
        input, so this runs before anything is sized from its header: a corrupt or crafted header must
        be rejected cheaply, not after hundreds of megabytes have been allocated for it. */
    static bool modelLayoutValid (const juce::MemoryBlock& blob, int hop, int partitions, double rate) noexcept
    {
        if (hop < 16 || hop > 8192 || juce::nextPowerOfTwo (hop) != hop || partitions < 1
            || ! (rate >= 1000.0 && rate <= kMaxModelRate))
            return false;
        if (partitions > (int) std::ceil ((kMaxPathMs + kMaxLookaheadMs) * 0.001 * rate / hop))
            return false;

        const size_t filterBytes = 2 * sizeof (float) * (size_t) partitions * (size_t) (hop + 1);
        const auto* bytes = static_cast<const juce::uint8*> (blob.getData());
        size_t pos = kModelHeaderBytes;
        for (int filt = 0; filt < 4; ++filt)
        {
            if (pos >= blob.getSize())
                return false;
            if (bytes[pos++] != 0)   // 'used' flag, then re and im
            {
                if (blob.getSize() - pos < filterBytes)
                    return false;
                pos += filterBytes;
            }
        }
        return true;
    }

    /** Message thread (spec 5.12): converts a model learned at another sample rate to `newRate`.
        Each filter's partitioned frequency-domain coefficients are turned back into an impulse
        response, resampled with a windowed-sinc kernel (band-limited to the lower of the two
        Nyquist rates, unity DC gain), re-partitioned for the new hop and transformed again.
        The resampling runs in true-delay time, so the sub-sample rounding of the lookahead and the
        offset at either rate does not misalign the path. The reference offset is rescaled; the
        lookahead index is rate-independent. */
    static bool convertModelBlob (const juce::MemoryBlock& blob, double newRate, juce::MemoryBlock& out)
    {
        juce::MemoryInputStream in (blob.getData(), blob.getSize(), false);
        if (blob.getSize() < 40 || in.readInt() != kModelMagic || in.readInt() != 2)
            return false;
        const int b1 = in.readInt();
        const int p1 = in.readInt();
        const double sr1 = in.readDouble();
        const int key = in.readInt();
        const int laIdx = in.readInt();
        const int off1 = in.readInt();
        if (! modelLayoutValid (blob, b1, p1, sr1) || newRate < 1000.0 || newRate > kMaxModelRate
            || key < 0 || key > 2 || laIdx < 0 || laIdx > 3)
            return false;   // checked before the buffers below are sized from the header

        const int b2 = hopForRate (newRate);
        const int maxP2 = (int) std::ceil ((kMaxPathMs + kMaxLookaheadMs) * 0.001 * newRate / b2);
        const double ratio = newRate / sr1;
        const double fmin = juce::jmin (sr1, newRate) * 0.475;   // kernel cutoff, a little under the lower Nyquist
        const int halfTaps = 16;                                 // zero crossings each side (in the lower rate)
        const double support = halfTaps / (2.0 * fmin);         // seconds

        const int len1 = p1 * b1;
        const int len2 = juce::jmin (maxP2 * b2, (int) std::ceil (len1 * ratio));
        const int p2 = juce::jmax (1, (len2 + b2 - 1) / b2);
        const size_t n1 = (size_t) p1 * (size_t) (b1 + 1), n2 = (size_t) p2 * (size_t) (b2 + 1);

        // Tap n of a filter answers the true delay (n - lookahead + offset) / rate, where the lookahead and
        // the offset are the whole-sample values the signal path applies at that rate. They round
        // differently at the two rates (3 ms is 132.3 samples at 44.1 kHz, 144 at 48 kHz), so resample in
        // true-delay time, not tap time: the old filter's tap t sits at t / sr1 - shift1, the new tap n at
        // (n - la2 + off2) / sr2, i.e. at old-tap time tn = (n - la2 + off2) / sr2 + shift1.
        const int off2 = juce::roundToInt (off1 * ratio);
        const double shift1 = (lookaheadSamples (laIdx, sr1) - off1) / sr1;
        const int la2 = lookaheadSamples (laIdx, newRate);

        juce::MemoryOutputStream os (out, false);
        os.writeInt (kModelMagic);
        os.writeInt (2);
        os.writeInt (b2);
        os.writeInt (p2);
        os.writeDouble (newRate);
        os.writeInt (key);
        os.writeInt (laIdx);
        os.writeInt (off2);

        juce::dsp::FFT f1 (juce::roundToInt (std::log2 (2.0 * b1))), f2 (juce::roundToInt (std::log2 (2.0 * b2)));
        std::vector<float> re ((size_t) n1), im ((size_t) n1), w1 ((size_t) b1 * 4), w2 ((size_t) b2 * 4);
        std::vector<double> h1 ((size_t) len1), h2 ((size_t) p2 * (size_t) b2);
        const int bytes1 = (int) (sizeof (float) * n1);
        for (int filt = 0; filt < 4; ++filt)
        {
            const bool used = in.readBool();
            os.writeBool (used);
            if (! used) continue;
            if (in.read (re.data(), bytes1) != bytes1 || in.read (im.data(), bytes1) != bytes1)
                return false;

            // 1. partitions -> impulse response at the old rate
            for (int p = 0; p < p1; ++p)
            {
                std::fill (w1.begin(), w1.end(), 0.0f);
                for (int k = 0; k <= b1; ++k)
                {
                    w1[(size_t) (2 * k)]     = re[(size_t) (p * (b1 + 1) + k)];
                    w1[(size_t) (2 * k + 1)] = im[(size_t) (p * (b1 + 1) + k)];
                }
                f1.performRealOnlyInverseTransform (w1.data());
                for (int t = 0; t < b1; ++t) h1[(size_t) (p * b1 + t)] = w1[(size_t) t];
            }

            // 2. band-limited resampling: h2[n] = sum_t h1[t] g(tn - t / sr1),
            //    g(tau) = (fmin / sr2) * sinc(2 fmin tau) * window
            std::fill (h2.begin(), h2.end(), 0.0);
            const double gain = 2.0 * fmin / newRate;
            for (int n = 0; n < len2; ++n)
            {
                const double tn = (n - la2 + off2) / newRate + shift1;
                const int t0 = juce::jmax (0, (int) std::floor ((tn - support) * sr1));
                const int t1 = juce::jmin (len1 - 1, (int) std::ceil ((tn + support) * sr1));
                double acc = 0.0;
                for (int t = t0; t <= t1; ++t)
                {
                    const double tau = tn - t / sr1;
                    if (std::abs (tau) >= support) continue;
                    const double x = 2.0 * fmin * tau;
                    const double sinc = std::abs (x) < 1.0e-9 ? 1.0 : std::sin (juce::MathConstants<double>::pi * x) / (juce::MathConstants<double>::pi * x);
                    const double win = 0.5 + 0.5 * std::cos (juce::MathConstants<double>::pi * tau / support);
                    acc += h1[(size_t) t] * sinc * win;
                }
                h2[(size_t) n] = acc * gain;
            }

            // 3. re-partition for the new hop: each partition = FFT of [taps, zeros]
            std::vector<float> outRe (n2, 0.0f), outIm (n2, 0.0f);
            for (int p = 0; p < p2; ++p)
            {
                std::fill (w2.begin(), w2.end(), 0.0f);
                for (int t = 0; t < b2; ++t) w2[(size_t) t] = (float) h2[(size_t) (p * b2 + t)];
                f2.performRealOnlyForwardTransform (w2.data(), true);
                for (int k = 0; k <= b2; ++k)
                {
                    outRe[(size_t) (p * (b2 + 1) + k)] = w2[(size_t) (2 * k)];
                    outIm[(size_t) (p * (b2 + 1) + k)] = w2[(size_t) (2 * k + 1)];
                }
            }
            for (auto v : outRe) if (! std::isfinite (v)) return false;
            for (auto v : outIm) if (! std::isfinite (v)) return false;
            os.write (outRe.data(), sizeof (float) * n2);
            os.write (outIm.data(), sizeof (float) * n2);
        }
        os.flush();
        return true;
    }


    /** Message thread, only while process() cannot run (e.g. inside prepareToPlay). */
    void applyPendingModelNow() { applyPendingModel(); }

    /** Copies the latest published IR of filter (c, f) at full resolution (message thread). */
    bool copyLatestImpulseResponse (int c, int f, std::vector<float>& out)
    {
        const juce::ScopedLock sl (consumerLock);
        modelOut.acquire();
        const auto& m = modelOut.front();
        if (m.serial == 0 || m.B <= 0 || m.B != B || ! m.used[(size_t) c][(size_t) f] || m.epoch != modelEpoch.load())
            return false;
        if ((size_t) m.P * (size_t) (m.B + 1) > m.re[(size_t) c][(size_t) f].size())
            return false;

        const int M = 2 * m.B, Kc = m.B + 1;
        juce::dsp::FFT tf (juce::roundToInt (std::log2 ((double) M)));
        std::vector<float> w ((size_t) M * 2, 0.0f);
        out.assign ((size_t) m.P * (size_t) m.B, 0.0f);
        for (int p = 0; p < m.P; ++p)
        {
            std::fill (w.begin(), w.end(), 0.0f);
            for (int k = 0; k < Kc; ++k)
            {
                w[(size_t) (2 * k)]     = m.re[(size_t) c][(size_t) f][(size_t) (p * Kc + k)];
                w[(size_t) (2 * k + 1)] = m.im[(size_t) c][(size_t) f][(size_t) (p * Kc + k)];
            }
            tf.performRealOnlyInverseTransform (w.data());
            std::copy (w.begin(), w.begin() + m.B, out.begin() + (long) ((size_t) p * (size_t) m.B));
        }
        return true;
    }

private:
    static constexpr int kModelMagic = 0x474f424f;   // 'GOBO'
    static constexpr size_t kModelHeaderBytes = 36;    // magic, version, B, P, rate (double), topology, lookahead, offset
    static constexpr double kMaxModelRate = 768000.0;

    struct ModelSnapshot
    {
        int B = 0, P = 0, topologyKey = -1, lookaheadIdx = -1, refOffsetSamples = 0;
        double sampleRate = 0.0;
        unsigned serial = 0, epoch = 0;
        std::array<std::array<bool, 2>, 2> used {};
        std::array<std::array<std::vector<float>, 2>, 2> re, im;
    };

    static float smoothstep (float x, float a, float b) noexcept
    {
        const float t = juce::jlimit (0.0f, 1.0f, (x - a) / (b - a));
        return t * t * (3.0f - 2.0f * t);
    }

    static float toDb (double p) noexcept { return (float) (10.0 * std::log10 (p + 1.0e-20)); }

    float focusWindow (float hz) const noexcept
    {
        const float lo = juce::jmin (params.focusLowHz, params.focusHighHz / 1.26f);
        const float hi = juce::jmax (params.focusLowHz * 1.26f, params.focusHighHz);
        const float skirt = std::log (std::pow (2.0f, 1.0f / 3.0f));
        const float lf = std::log (juce::jmax (hz, 1.0f));
        const float a = lo <= 20.5f ? 1.0f : smoothstep (lf, std::log (lo) - skirt, std::log (lo));
        const float b = hi >= 19999.0f ? 1.0f : 1.0f - smoothstep (lf, std::log (hi), std::log (hi) + skirt);
        return a * b;
    }

    void resetMeters() noexcept
    {
        for (auto& row : bandStats) for (auto& st : row) st = {};
        for (auto& row : bandGain) row.fill (1.0f);
        for (auto& row : lSmooth) row.fill (0.0f);
        for (auto& row : clampIn) row.fill (0.0f);
        for (auto& row : clampOut) row.fill (0.0f);
        bandGainDb.fill (0.0f);
        bandRemoved.fill (0.0f);
        removedTotal = removedLinear = erleEst = 0.0f;
        removedHoldHops = 0;
        smM = smE = smO = smL = 0.0;
        refLevel = micLevel = outLevel = 0.0f;
        guardMic = guardErr = 0.0;
        bleedPow = localPow = 0.0;
        matchIn = matchOut = 0.0;
        matchGain = 1.0f;
        bypassAmt = params.bypass ? 1.0f : 0.0f;
        hopsSincePublish = hopsSincePath = 0;
        cohLL = cohRR = 0.0;
        cohLR_re = cohLR_im = 0.0;
        coherence = 1.0f;
        midShare = 1.0f;
        lastRefActive = false;
    }

    //==============================================================================
    int topologyKeyFor (int nk) const noexcept
    {
        // 0: mono sidechain, 1: mono-sum, 2: dual
        if (nk <= 1) return 0;
        if (params.refMode == GoboParams::monoSum) return 1;
        if (params.refMode == GoboParams::dual)    return 2;
        return autoDual ? 2 : 1;
    }

    static BleedCanceller::Topology topologyFor (int key) noexcept
    {
        return key == 0 ? BleedCanceller::Topology::monoSc
             : key == 1 ? BleedCanceller::Topology::monoSum
                        : BleedCanceller::Topology::dual;
    }

    void applyTopology (int key) noexcept
    {
        for (int c = 0; c < BleedCanceller::kMaxMain; ++c)
            canceller.setTopology (c, topologyFor (key));
    }

    /** Lookahead, routing, path length and focus. Called at block start (audio thread). */
    void applyStructuralParams (int nk) noexcept
    {
        // A missing sidechain never rewires (and so never forgets) the learned path.
        if (nk > 0)
        {
            const int key = topologyKeyFor (nk);
            // A topology change waits for a running re-alignment: the mono-sum <-> dual mapping must
            // never combine a filter that has been shifted with one that has not (or copy a shifted
            // filter into one that still carries the pending shift). The sweep takes a few hops.
            if (key != appliedTopologyKey && ! realignActive)
            {
                const bool exact = (appliedTopologyKey == 1 && key == 2) || (appliedTopologyKey == 2 && key == 1);
                applyTopology (key);
                appliedTopologyKey = key;
                snapshotValid = false;
                learnRefValid = false;
                if (! exact) modelEpoch.fetch_add (1);
            }
        }
        else if (appliedTopologyKey < 0)
        {
            applyTopology (1);
            appliedTopologyKey = 1;
        }

        // Re-alignment: a lookahead / ref offset change shifts the learned path, it does not discard it
        const int la  = lookaheadSamples (params.lookaheadIdx, sampleRate);
        const int off = refOffsetSamples (params.refOffsetMs, sampleRate);
        if (appliedLookaheadIdx < 0)
        {
            appliedLookaheadIdx = params.lookaheadIdx;
            appliedRefOffset = off;
            appliedLa = la;
        }
        else if (params.lookaheadIdx != appliedLookaheadIdx || off != appliedRefOffset)
        {
            const int delta = (la - appliedLa) - (off - appliedRefOffset);
            appliedLookaheadIdx = params.lookaheadIdx;
            appliedRefOffset = off;
            appliedLa = la;
            if (delta != 0)
            {
                // Each filter carries its own pending shift: a change that arrives while a sweep is
                // running adds only the new delta to filters that were already moved.
                for (auto& sh : pendingShift) sh += delta;
                realignActive = true;   // realignStep(): a bounded share of the work per hop
                snapshotValid = false;
            }
        }

        const double pathSec = (juce::jlimit (10.0f, kMaxPathMs, params.pathMs) + GoboParams::lookaheadMs (params.lookaheadIdx)) * 0.001;
        int partitions = (int) std::ceil (pathSec * sampleRate / B);
        // A shorter window waits for the re-alignment: when Lookahead goes down, the shift that moves the
        // path earlier runs over the next hops, and the tail it moves into the new window must not be
        // cut off before it gets there. The window may grow at once (the new partitions are empty).
        if (realignActive)
            partitions = juce::jmax (partitions, canceller.getActivePartitions());
        const int partitionsBefore = canceller.getActivePartitions();
        canceller.setActivePartitions (partitions);
        if (canceller.getActivePartitions() != partitionsBefore)
        {
            snapshotValid = false;   // snapshots cover the active window only (copyCoefficientsTo)
            learnRefValid = false;
        }

        if (! juce::exactlyEqual (params.focusLowHz, lastFocusLo) || ! juce::exactlyEqual (params.focusHighHz, lastFocusHi))
        {
            lastFocusLo = params.focusLowHz;
            lastFocusHi = params.focusHighHz;
            for (int k = 0; k <= B; ++k)
            {
                const float hz = (float) (k * sampleRate / (2.0 * B));
                const float lo = juce::jmin (params.focusLowHz, params.focusHighHz / 1.26f) / std::pow (2.0f, 1.0f / 6.0f);
                const float hi = juce::jmax (params.focusLowHz * 1.26f, params.focusHighHz) * std::pow (2.0f, 1.0f / 6.0f);
                cancMask[(size_t) k] = (hz >= lo || params.focusLowHz <= 20.5f) && (hz <= hi || params.focusHighHz >= 19999.0f) ? 1.0f : 0.0f;
            }
            for (int k = 0; k < K; ++k)
                binAlpha[(size_t) k] = focusWindow ((float) (k * sampleRate / N));
        }
    }

    /** Adopts a queued model blob (audio thread; try-lock, never waits). */
    void applyPendingModel() noexcept
    {
        if (! pendingReady.load())
            return;

        const juce::SpinLock::ScopedTryLockType sl (pendingLock);
        if (! sl.isLocked())
            return;

        pendingReady.store (false);
        juce::MemoryInputStream in (pendingBlob.getData(), pendingBlob.getSize(), false);
        if (pendingBlob.getSize() < 40 || in.readInt() != kModelMagic || in.readInt() != 2)
        {
            rejectPendingModel();
            return;
        }

        const int b = in.readInt();
        const int P = in.readInt();
        const double sr = in.readDouble();
        const int key = in.readInt();
        const int laIdx = in.readInt();
        const int off = in.readInt();
        if (b != B || std::abs (sr - sampleRate) > 0.5 || P < 1 || P > maxPartitions || key < 0 || key > 2
            || laIdx < 0 || laIdx > 3 || ! modelLayoutValid (pendingBlob, b, P, sr))
        {
            rejectPendingModel();   // a truncated blob too: never a half-loaded path
            return;
        }

        // Clear the path, not the signal history (the reference delay lines stay valid), and only over the
        // window in use: adopting a model must not cost the callback more than a hop does.
        canceller.resetModel();
        clearRealign();   // the restored filters are aligned to the blob's own lookahead / offset
        for (int c = 0; c < BleedCanceller::kMaxMain; ++c)
            canceller.assignTopology (c, topologyFor (key));   // every filter is empty: nothing to map
        appliedTopologyKey = key;
        autoDual = key == 2;   // Auto mode resumes in the topology the path was learned in
        autoTimer = autoDwell = 0.0f;
        appliedLookaheadIdx = laIdx;
        appliedLa = lookaheadSamples (laIdx, sampleRate);
        appliedRefOffset = off;
        canceller.setActivePartitions (P);

        const size_t n = (size_t) P * (size_t) (B + 1);
        const int bytes = (int) (sizeof (float) * n);
        for (int c = 0; c < 2; ++c)
            for (int f = 0; f < 2; ++f)
            {
                if (! in.readBool()) continue;
                auto& fl = canceller.getFilter (c, f);
                if (in.read (fl.Wre.data(), bytes) != bytes || in.read (fl.Wim.data(), bytes) != bytes)
                {
                    canceller.reset();
                    modelEpoch.fetch_add (1);
                    return;
                }
                std::fill (fl.P.begin(), fl.P.end(), BleedCanceller::kInitialP * 0.02f);
            }

        if (! canceller.coefficientsFinite())
            canceller.reset();
        else
            canceller.requestFullPass (false);   // IR readout over the next hops, not all in this callback
        snapshotValid = false;
        learnRefValid = false;
        modelStep = 0;
        modelEpoch.fetch_add (1);
        convergedSec = 1.0f;   // a restored path is trusted
        pathTrustedShared.store (true);   // (adopted inside prepareToPlay, no hop has run yet)
    }

    /** A restored model that cannot be used means "no path" (spec 5.12), never "keep the old one". */
    void rejectPendingModel() noexcept
    {
        canceller.reset();
        clearRealign();
        snapshotValid = false;
        learnComplete.store (false);
        convergedSec = 0.0f;
        pathTrustedShared.store (false);
        modelStep = 0;
        modelEpoch.fetch_add (1);
        modelRejected.store (true);
    }

    /** Copies one filter per hop into the outgoing model snapshot. */
    void publishModelStep() noexcept
    {
        if (realignActive || canceller.isProjectionPending())
        {
            // Half shifted or half projected: consumers keep the last consistent snapshot (the sweep's
            // end bumps the epoch; the projection only makes the frozen path canonical).
            modelStep = 0;
            return;
        }

        auto& m = modelOut.back();
        const int P = canceller.getActivePartitions();
        if (modelStep == 0)
        {
            m.epoch = modelEpoch.load();
            m.B = B;
            m.P = P;
            m.sampleRate = sampleRate;
            m.topologyKey = appliedTopologyKey;
            m.lookaheadIdx = appliedLookaheadIdx;
            m.refOffsetSamples = appliedRefOffset;
        }
        else if (m.P != P || m.topologyKey != appliedTopologyKey || m.epoch != modelEpoch.load()
                 || m.lookaheadIdx != appliedLookaheadIdx || m.refOffsetSamples != appliedRefOffset)
        {
            modelStep = 0;   // configuration changed mid-copy: start over
            return;
        }

        const int c = modelStep / 2, f = modelStep % 2;
        const bool used = c < numMain && f < canceller.numFiltersFor (c);
        m.used[(size_t) c][(size_t) f] = used;
        if (used)
        {
            const auto& fl = canceller.getFilter (c, f);
            const size_t n = (size_t) P * (size_t) (B + 1);
            std::copy (fl.Wre.begin(), fl.Wre.begin() + (long) n, m.re[(size_t) c][(size_t) f].begin());
            std::copy (fl.Wim.begin(), fl.Wim.begin() + (long) n, m.im[(size_t) c][(size_t) f].begin());
        }

        if (++modelStep >= 4)
        {
            modelStep = 0;
            m.serial = ++modelSerial;
            modelOut.publish();
        }
    }

    //==============================================================================
    void runHop() noexcept
    {
        const float hopSec = (float) (B / sampleRate);
        const int key = appliedTopologyKey;

        // Reference activity
        double refEnergy = 0.0;
        const int nrefs = numKeyChannels >= 2 ? 2 : 1;
        for (int r = 0; r < nrefs; ++r)
            for (int i = 0; i < B; ++i)
                refEnergy += hopKey[(size_t) r][(size_t) i] * hopKey[(size_t) r][(size_t) i];
        refEnergy /= (double) (nrefs * B);
        const bool refActive = refConnected && toDb (refEnergy) > params.refGateDb;
        lastRefActive = refActive;
        refLevel = refLevel * 0.8f + 0.2f * (float) refEnergy;

        // Requests and mode handling
        if (resetRequest.exchange (false))
        {
            canceller.reset();
            clearRealign();   // nothing left to shift (and a half-shifted filter must not be written back)
            modelEpoch.fetch_add (1);
            snapshotValid = false;
            learnElapsed = 0.0f;
            learnComplete.store (false);
            convergedSec = 0.0f;
            removedTotal = removedLinear = erleEst = 0.0f;
        }

        const bool learnTrig = learnRequest.exchange (false);
        if (params.mode != lastMode || learnTrig)
        {
            if (params.mode == GoboParams::learn || learnTrig)
            {
                if (lastMode >= 0 || learnTrig)
                    canceller.reopenUncertainty();
                learnElapsed = 0.0f;
                plateauChecks = 0;
                learnComplete.store (false);
                learnRefValid = false;
                plateauCursor = 0;
                plateauDiff = plateauEnergy = 0.0;
                learnGen = learnRequestedGen.load();
            }
            if (params.mode == GoboParams::hold)
                canceller.requestFullPass (true);   // canonical coefficients for an exact recall (over the next hops)
            lastMode = params.mode;
        }

        const bool bypassed = params.bypass;
        const bool learning = params.mode == GoboParams::learn && ! learnComplete.load();
        const bool holding  = params.mode == GoboParams::hold || (params.mode == GoboParams::learn && learnComplete.load());

        // Path re-alignment in progress: a bounded part of the shift per hop, adaptation frozen
        const bool realigning = realignActive;
        if (realigning)
            realignStep();

        // Canceller
        BleedCanceller::Settings s;
        const float tau = learning ? juce::jmin (0.5f, GoboParams::trackingSeconds (params.speed))
                                   : GoboParams::trackingSeconds (params.speed);
        s.forgetting2    = (float) std::exp (-2.0 * hopSec / tau);
        s.deltaFloor     = 1.0e-7f;
        s.adapt          = ! holding && ! bypassed && ! realigning;
        s.refActive      = refActive;
        s.adaptMask      = cancMask.data();
        s.proximityBound = params.source == GoboParams::closeMic;
        s.proximityGain2 = std::pow (10.0f, 0.1f * params.proximityDb);
        s.zeroTapsBelow  = params.source == GoboParams::closeMic ? appliedLa : 0;
        s.psiInflate     = inflateHops > 0 ? 4.0f : 1.0f;
        s.leakage        = (key == 2 && coherence > 0.85f) ? 2.0e-4f : 0.0f;
        s.allowFullPass  = ! realigning;   // one whole-model job at a time
        s.muScale.fill (nullptr);
        if (params.source == GoboParams::closeMic && confidence > 0.5f)
        {
            // protect the wanted source: slow down where it dominates (each channel from its own estimates)
            for (int c = 0; c < numMain; ++c)
            {
                const auto& dg = canceller.getDiagnostics (c);
                auto& ms = muScale[(size_t) c];
                for (int k = 0; k <= B; ++k)
                    ms[(size_t) k] = dg.psiS[(size_t) k] > 4.0f * dg.modelPowE[(size_t) k] ? 0.25f : 1.0f;
                s.muScale[(size_t) c] = ms.data();
            }
        }
        if (inflateHops > 0) --inflateHops;

        const float* refs[2] = { hopKey[0].data(), hopKey[1].data() };
        const float* micPtrs[2] = { hopMic[0].data(), hopMic[1].data() };
        float* yPtrs[2] = { hopY[0].data(), hopY[1].data() };
        float* ePtrs[2] = { hopE[0].data(), hopE[1].data() };

        canceller.processHop (refs, nrefs, micPtrs, yPtrs, ePtrs, s);

        if (! canceller.coefficientsFinite())
        {
            canceller.clearCoefficients (BleedCanceller::kInitialP);
            clearRealign();
            modelEpoch.fetch_add (1);
            snapshotValid = false;
            for (int c = 0; c < numMain; ++c)
                std::fill (hopY[(size_t) c].begin(), hopY[(size_t) c].end(), 0.0f);
        }

        updateCoherence (refActive, nrefs);

        // Never-worse guard (full-subtraction error vs mic)
        double micEnergy = 0.0, eEnergy = 0.0;
        for (int c = 0; c < numMain; ++c)
            for (int i = 0; i < B; ++i)
            {
                const float m = hopMic[(size_t) c][(size_t) i];
                const float e = m - hopY[(size_t) c][(size_t) i];
                micEnergy += m * m;
                eEnergy   += e * e;
            }

        const double ga = std::exp (-hopSec / 0.2);
        guardMic = guardMic * ga + micEnergy * (1.0 - ga);
        guardErr = guardErr * ga + eEnergy * (1.0 - ga);
        const bool worse = refActive && guardMic > 1.0e-12 && guardErr > guardMic * 1.2589;   // +1 dB

        float gateTarget = 1.0f;
        if (worse)
        {
            if (++guardOverHops * hopSec >= 0.1f)
            {
                if (holding)
                {
                    gateTarget = 0.0f;   // Hold: protect the output, never touch the frozen path
                }
                else
                {
                    // (no snapshot is taken during a re-alignment, so a valid one is aligned already)
                    if (snapshotValid) canceller.restoreCoefficientsFrom (snapshot, BleedCanceller::kInitialP * 0.1f);
                    else               canceller.clearCoefficients (BleedCanceller::kInitialP * 0.1f);
                    clearRealign();
                    modelEpoch.fetch_add (1);
                    guardOverHops = 0;
                    guardErr = guardMic;
                    inflateHops = (int) std::ceil (0.5f / hopSec);
                }
                if (guardLatchHops == 0) ++guardCount;
                guardLatchHops = (int) std::ceil (2.0f / hopSec);
                guardQuietHops = 0;
            }
        }
        else
        {
            guardOverHops = 0;
            ++guardQuietHops;
        }
        if (guardLatchHops > 0) --guardLatchHops;

        // Hold-mode subtraction gate (ramped across the hop)
        {
            const float target = (holding && worse && guardOverHops * hopSec >= 0.1f) ? 0.0f : gateTarget;
            const float from = cancelGate;
            const float to = target < cancelGate ? target : juce::jmin (1.0f, cancelGate + hopSec / 0.05f);
            for (int c = 0; c < numMain; ++c)
                for (int i = 0; i < B; ++i)
                    hopY[(size_t) c][(size_t) i] *= from + (to - from) * (float) (i + 1) / (float) B;
            cancelGate = to;
        }

        const float erleNow = (float) (guardErr > 1.0e-20 ? 10.0 * std::log10 (guardMic / guardErr) : 0.0);
        ++snapshotTimer;
        if (learning)
            plateauSweepStep (hopSec);
        if (snapshotTimer * hopSec >= 0.5f)
        {
            snapshotTimer = 0;
            if (erleNow > 6.0f && ! holding && ! realignActive && refActive && guardQuietHops * hopSec > 1.0f)
            {
                canceller.copyCoefficientsTo (snapshot);
                snapshotValid = true;
            }

            // Learn plateau detection (every 0.5 s of adapting time: bypass / realign pause it)
            if (learning && refActive && s.adapt)
                checkLearnPlateau();
            plateauCursor = 0;   // the next period's sweep
            plateauDiff = plateauEnergy = 0.0;
        }

        if (learning && refActive && s.adapt)
        {
            learnElapsed += hopSec;
            if (learnElapsed >= params.learnTimeSec)
                lockLearn();
        }

        if (refActive && erleEst > 4.0f) convergedSec = juce::jmin (10.0f, convergedSec + hopSec);
        erleShared.store (erleEst);
        refActiveShared.store (refActive);
        pathTrustedShared.store (convergedSec > 0.0f);
        confidence = smoothstep (erleEst, 4.0f, 14.0f) * (guardLatchHops > 0 ? 0.0f : 1.0f) * juce::jmin (1.0f, convergedSec);

        updateLateTail (refActive);
        publishModelStep();

        // Feed the post stage
        const int mask = N - 1;
        const int base = (writePos - B) & mask;
        for (int c = 0; c < numMain; ++c)
            for (int i = 0; i < B; ++i)
            {
                micRing[(size_t) c][(size_t) ((base + i) & mask)] = hopMic[(size_t) c][(size_t) i];
                yRing[(size_t) c][(size_t) ((base + i) & mask)]   = hopY[(size_t) c][(size_t) i];
            }

        runFrame (refActive, learning, holding);
    }

    void lockLearn() noexcept
    {
        canceller.requestFullPass (true);   // the projection runs over the next (holding) hops
        learnCompletedGen.store (learnGen);
        learnComplete.store (true);
        learnLockCount.fetch_add (1);
    }

    /** Learn plateau, coefficient part: the change of every partition since its visit one period (0.5 s)
        earlier, accumulated a few partitions per hop in the last hops before each check instead of over the
        whole model in the check's callback. Each partition is visited at the same offset in every period. */
    void plateauSweepStep (float hopSec) noexcept
    {
        const int P = canceller.getActivePartitions();
        const int per = BleedCanceller::kConstraintsPerHop;
        const int sweepHops = (P + per - 1) / per;
        const int periodHops = (int) std::ceil (0.5f / hopSec);
        if (plateauCursor >= P || snapshotTimer < periodHops - sweepHops - 1)   // one hop of slack before the check
            return;

        const int end = juce::jmin (P, plateauCursor + per);
        const size_t Kc = (size_t) B + 1;
        for (int c = 0; c < numMain; ++c)
            for (int f = 0; f < canceller.numFiltersFor (c); ++f)
            {
                const auto& a = canceller.getFilter (c, f);
                auto& b = learnRef[(size_t) c][(size_t) f];
                for (size_t i = (size_t) plateauCursor * Kc; i < (size_t) end * Kc; ++i)
                {
                    const float dr = a.Wre[i] - b.Wre[i], di = a.Wim[i] - b.Wim[i];
                    plateauDiff += dr * dr + di * di;
                    plateauEnergy += a.Wre[i] * a.Wre[i] + a.Wim[i] * a.Wim[i];
                    b.Wre[i] = a.Wre[i];
                    b.Wim[i] = a.Wim[i];
                }
            }
        plateauCursor = end;
    }

    void checkLearnPlateau() noexcept
    {
        // relative coefficient change over 0.5 s (plateauSweepStep) and ERLE stability over 1.5 s
        const bool sweepComplete = plateauCursor >= canceller.getActivePartitions();

        erleHistory[(size_t) (plateauChecks % 3)] = erleEst;
        ++plateauChecks;

        const bool coeffStable = sweepComplete && learnRefValid && plateauEnergy > 0.0
                              && 10.0 * std::log10 ((plateauDiff + 1.0e-30) / plateauEnergy) < -30.0;
        learnRefValid = sweepComplete;   // the reference now holds this period's coefficients
        const float lo = juce::jmin (erleHistory[0], juce::jmin (erleHistory[1], erleHistory[2]));
        const float hi = juce::jmax (erleHistory[0], juce::jmax (erleHistory[1], erleHistory[2]));
        const bool erleStable = plateauChecks >= 3 && hi - lo < 0.5f && erleEst > 6.0f;

        if (learnElapsed >= 2.0f && coeffStable && erleStable)
            lockLearn();
    }

    /** One hop of the re-alignment sweep. Every used filter with a pending shift is gathered into
        shiftTemp (its impulse response, one inverse FFT per partition), shifted, and written back (one
        forward FFT per partition). A hop spends at most the FFTs the gradient constraint spends in an
        adapting hop, so a sweep never costs more per callback than tracking does. It takes about
        Pactive / 2 hops whatever the number of filters (8 hops, 43 ms, for the default 80 ms model at
        48 kHz; 25 hops for 250 ms) instead of 4 hops of whole-model work. */
    void realignStep() noexcept
    {
        int budget = 2 * BleedCanceller::kConstraintsPerHop * canceller.usedFilterCount();
        while (budget > 0)
        {
            if (realignFilter < 0)
            {
                realignFilter = nextFilterToShift();
                if (realignFilter < 0)
                {
                    finishRealign();
                    return;
                }
                realignShift = pendingShift[(size_t) realignFilter];
                pendingShift[(size_t) realignFilter] = 0;   // a change arriving meanwhile is shifted afterwards
                realignGathering = true;
                realignPart = 0;
            }

            const int c = realignFilter / 2, f = realignFilter % 2;
            const int P = canceller.getActivePartitions();   // never shrinks during a sweep (applyStructuralParams)
            if (realignPart < P)
            {
                float* seg = shiftTemp.data() + (size_t) realignPart * (size_t) B;
                if (realignGathering)
                {
                    canceller.refreshPartition (c, f, realignPart);
                    const float* ir = canceller.getImpulseResponse (c, f) + (size_t) realignPart * (size_t) B;
                    std::copy (ir, ir + B, seg);
                }
                else
                {
                    canceller.setPartitionTaps (c, f, realignPart, seg);
                }
                ++realignPart;
                --budget;
            }
            else if (realignGathering)
            {
                shiftTaps (P * B, realignShift);   // taps moved out of the window are dropped
                realignGathering = false;
                realignPart = 0;
            }
            else
            {
                largestShift = juce::jmax (largestShift, std::abs (realignShift));
                realignFilter = -1;
            }
        }
    }

    /** The next used filter (c * 2 + f) that still has a shift to apply, or -1. */
    int nextFilterToShift() const noexcept
    {
        for (int i = 0; i < 4; ++i)
            if (pendingShift[(size_t) i] != 0 && i / 2 < numMain && i % 2 < canceller.numFiltersFor (i / 2))
                return i;
        return -1;
    }

    /** Moves shiftTemp[0, L) by delta samples (positive = later) in place; zeroes the rest. */
    void shiftTaps (int L, int delta) noexcept
    {
        float* t = shiftTemp.data();
        if (delta > 0)
            for (int i = L - 1; i >= 0; --i) t[i] = i - delta >= 0 ? t[i - delta] : 0.0f;
        else if (delta < 0)
            for (int i = 0; i < L; ++i) t[i] = (long) i - delta < (long) L ? t[i - delta] : 0.0f;
        std::fill (shiftTemp.begin() + L, shiftTemp.end(), 0.0f);
    }

    void finishRealign() noexcept
    {
        // a large shift moves (part of) the path out of the window: re-open the
        // uncertainty so the model re-settles quickly around its new alignment
        if (largestShift > B)
            canceller.reopenUncertainty();
        clearRealign();
        modelEpoch.fetch_add (1);
    }

    void updateCoherence (bool refActive, int nrefs) noexcept
    {
        if (nrefs < 2 || ! refActive)
            return;

        // magnitude-squared coherence of the sidechain L/R, 300 Hz .. 8 kHz, tau = 1 s
        const float* lr = canceller.newestRe (0); const float* li = canceller.newestIm (0);
        const float* rr = canceller.newestRe (1); const float* ri = canceller.newestIm (1);
        const int k0 = juce::jmax (1, (int) std::floor (300.0 * 2.0 * B / sampleRate));
        const int k1 = juce::jmin (B, (int) std::ceil (8000.0 * 2.0 * B / sampleRate));
        double ll = 0, rrp = 0, cre = 0, cim = 0;
        for (int k = k0; k <= k1; ++k)
        {
            ll  += lr[k] * lr[k] + li[k] * li[k];
            rrp += rr[k] * rr[k] + ri[k] * ri[k];
            cre += lr[k] * rr[k] + li[k] * ri[k];
            cim += li[k] * rr[k] - lr[k] * ri[k];
        }
        const double a = std::exp (-(B / sampleRate) / 1.0);
        cohLL = a * cohLL + (1 - a) * ll;
        cohRR = a * cohRR + (1 - a) * rrp;
        cohLR_re = a * cohLR_re + (1 - a) * cre;
        cohLR_im = a * cohLR_im + (1 - a) * cim;
        coherence = (float) juce::jlimit (0.0, 1.0, (cohLR_re * cohLR_re + cohLR_im * cohLR_im) / (cohLL * cohRR + 1.0e-30));

        // Auto reference mode: promote/demote with hysteresis and a 10 s minimum dwell.
        // The mono sum (L + R) / 2 has to carry the reference. It does not when L and R are decorrelated
        // (low coherence), and it does not when they are mostly out of phase: L = -R (or a side-heavy M/S
        // stem) reads as coherence 1, yet its sum cancels. midShare = |L + R|^2 / (2 (|L|^2 + |R|^2)) is
        // 1 for L = R, 0.5 for unrelated channels and 0 for L = -R.
        midShare = (float) ((cohLL + cohRR + 2.0 * cohLR_re) / (2.0 * (cohLL + cohRR) + 1.0e-30));
        if (params.refMode != GoboParams::autoRef)
            return;
        const float hopSec = (float) (B / sampleRate);
        autoDwell += hopSec;
        if (! autoDual) autoTimer = (coherence < 0.90f || midShare < 0.45f) ? autoTimer + hopSec : 0.0f;
        else            autoTimer = (coherence > 0.97f && midShare > 0.55f) ? autoTimer + hopSec : 0.0f;
        if (autoTimer >= 3.0f && autoDwell >= 10.0f)
        {
            autoDual = ! autoDual;
            autoTimer = 0.0f;
            autoDwell = 0.0f;
        }
    }

    void updateLateTail (bool refActive) noexcept
    {
        // Decay of each channel's learned path from its partition energies (last 30 %)
        const int P = canceller.getActivePartitions();
        for (int c = 0; c < numMain; ++c)
        {
        const auto& dg = canceller.getDiagnostics (c);
        float peak = 0.0f;
        for (int p = 0; p < P; ++p) peak = juce::jmax (peak, dg.partEnergy[(size_t) p]);

        float decay = 0.0f;
        if (P >= 6 && peak > 0.0f && dg.partEnergy[(size_t) P - 1] > 1.0e-4f * peak)
        {
            const int p0 = (int) std::floor (P * 0.7);
            double sx = 0, sy = 0, sxx = 0, sxy = 0;
            int n = 0;
            for (int p = p0; p < P; ++p)
            {
                const double y = 10.0 * std::log10 (dg.partEnergy[(size_t) p] + 1.0e-30);
                sx += p; sy += y; sxx += (double) p * p; sxy += p * y; ++n;
            }
            const double slope = (n * sxy - sx * sy) / (n * sxx - sx * sx + 1.0e-30);   // dB per partition (= per hop)
            if (slope < -0.05)
                decay = (float) std::pow (10.0, slope / 10.0);
        }
        tailDecay[(size_t) c] = decay;

        if (! refActive && decay <= 0.0f)
            continue;
        auto& lt = lateTail[(size_t) c];
        for (int k = 0; k <= B; ++k)
            lt[(size_t) k] = decay * (lt[(size_t) k] + dg.tailPow[(size_t) k]);
        }
    }

    //==============================================================================
    void runFrame (bool refActive, bool learning, bool holding) noexcept
    {
        const int mask = N - 1;
        const float hopSec = (float) (B / sampleRate);
        const float* w = window.data();
        const int nb = layout.numBands;

        // Reduction / residual settings
        const bool full = params.reductionDb <= GoboParams::kFullReductionDb + 0.1f;
        const float alphaUser = full ? 1.0f : 1.0f - juce::Decibels::decibelsToGain (params.reductionDb);
        const float beta = juce::jlimit (0.0f, 2.0f, params.residual);
        const float betaEff = beta * smoothstep (confidence, 0.3f, 0.7f);
        const float floorLin = juce::jmax (juce::Decibels::decibelsToGain (params.floorDb), 1.0f - alphaUser);

        const float bypassTarget = params.bypass ? 1.0f : 0.0f;
        bypassAmt = bypassTarget + (bypassAmt - bypassTarget) * std::exp (-hopSec / 0.02f);
        if (std::abs (bypassAmt - bypassTarget) < 1.0e-4f) bypassAmt = bypassTarget;
        const float wet = 1.0f - bypassAmt;
        const float outG = juce::Decibels::decibelsToGain (params.outputDb);
        const float mix = juce::jlimit (0.0f, 1.0f, params.mix);
        const int listen = params.listen;

        const float statA = std::exp (-hopSec / 1.5f);
        const float gAtt = std::exp (-hopSec / 0.003f), gRel = std::exp (-hopSec / 0.060f), gRelFast = std::exp (-hopSec / 0.004f);
        const float lA = std::exp (-hopSec / 0.020f);
        const float cA = std::exp (-hopSec / 0.050f);
        const bool meters = ! params.bypass;

        // Canceller-grid quantities pooled into bands (dimensionless ratios)
        // Per main channel (each channel's residual stage is gated by its own estimates); the meters
        // and the frame-level local/bleed ratio pool all channels.
        std::array<std::array<float, BandLayout::kMaxBands>, 2> localRatio {}, tailRatio {};
        {
            std::array<float, BandLayout::kMaxBands> psAll {}, yeAll {};
            for (int c = 0; c < numMain; ++c)
            {
                const auto& dg = canceller.getDiagnostics (c);
                const auto& lat = lateTail[(size_t) c];
                std::array<float, BandLayout::kMaxBands> ps {}, ye {}, my {}, lt {};
                for (int k = 0; k <= B; ++k)
                {
                    const int b = cancBand[(size_t) k];
                    const float wa = cancWeight[(size_t) k], wb = 1.0f - wa;
                    ps[(size_t) b] += wa * dg.psiS[(size_t) k];      ps[(size_t) b + 1] += wb * dg.psiS[(size_t) k];
                    ye[(size_t) b] += wa * dg.modelPowE[(size_t) k]; ye[(size_t) b + 1] += wb * dg.modelPowE[(size_t) k];
                    my[(size_t) b] += wa * dg.modelPow[(size_t) k];  my[(size_t) b + 1] += wb * dg.modelPow[(size_t) k];
                    lt[(size_t) b] += wa * lat[(size_t) k];          lt[(size_t) b + 1] += wb * lat[(size_t) k];
                }
                for (int b = 0; b < nb; ++b)
                {
                    const float yb = ye[(size_t) b] + 1.0e-20f;   // valid prediction, same domain as psiS
                    localRatio[(size_t) c][(size_t) b] = ps[(size_t) b] / yb;
                    tailRatio[(size_t) c][(size_t) b]  = juce::jmin (1.0f, lt[(size_t) b] / (my[(size_t) b] + 1.0e-20f));   // both circular
                    psAll[(size_t) b] += ps[(size_t) b];
                    yeAll[(size_t) b] += ye[(size_t) b];
                }
            }
            double sumPs = 0.0, sumMy = 0.0;
            for (int b = 0; b < nb; ++b)
            {
                const float yb = yeAll[(size_t) b] + 1.0e-20f;
                bandLocalRatio[(size_t) b] = psAll[(size_t) b] / yb;
                if (binAlpha[(size_t) juce::jlimit (0, K - 1, (int) layout.centreBin[(size_t) b])] > 0.5f)
                {
                    sumPs += psAll[(size_t) b];
                    sumMy += yb;
                }
            }
            frameLocalToBleed = (float) (sumPs / (sumMy + 1.0e-20));
            if (meters && refActive)
            {
                const double a = std::exp (-hopSec / 3.0);
                bleedPow = a * bleedPow + (1 - a) * sumMy;
                localPow = a * localPow + (1 - a) * sumPs;
            }
        }

        double sumM = 0.0, sumY = 0.0, sumO = 0.0, sumL = 0.0, sumE = 0.0;
        std::array<double, BandLayout::kMaxBands> bandM {}, bandO {}, bandY {};

        for (int c = 0; c < numMain; ++c)
        {
            float* fm = specM[(size_t) c].data();
            float* fy = specY[(size_t) c].data();
            const float* mr = micRing[(size_t) c].data();
            const float* yr = yRing[(size_t) c].data();

            for (int i = 0; i < N; ++i)
            {
                const int idx = (writePos + i) & mask;
                fm[i] = mr[idx] * w[i];
                fy[i] = yr[idx] * w[i];
            }
            std::fill (fm + N, fm + 2 * N, 0.0f);
            std::fill (fy + N, fy + 2 * N, 0.0f);
            fft->forward (fm);
            fft->forward (fy);

            // Band powers: M (input), Y (model), E (full-subtraction residual), L (linear output)
            std::array<float, BandLayout::kMaxBands> Eb {}, Yb {}, Lb {}, Mb {};
            for (int k = 0; k < K; ++k)
            {
                const float a = alphaUser * binAlpha[(size_t) k];
                const float m_r = fm[2 * k], m_i = fm[2 * k + 1];
                const float y_r = fy[2 * k], y_i = fy[2 * k + 1];
                const float e_r = m_r - y_r, e_i = m_i - y_i;
                const float l_r = m_r - a * y_r, l_i = m_i - a * y_i;
                const int   b0 = layout.lowBand[(size_t) k];
                const float w0 = layout.lowWeight[(size_t) k], w1 = 1.0f - w0;
                const float pe = (e_r * e_r + e_i * e_i) * powerNorm;
                const float py = (y_r * y_r + y_i * y_i) * powerNorm;
                const float pl = (l_r * l_r + l_i * l_i) * powerNorm;
                const float pm = (m_r * m_r + m_i * m_i) * powerNorm;
                Eb[(size_t) b0] += w0 * pe;  Eb[(size_t) b0 + 1] += w1 * pe;
                Yb[(size_t) b0] += w0 * py;  Yb[(size_t) b0 + 1] += w1 * py;
                Lb[(size_t) b0] += w0 * pl;  Lb[(size_t) b0 + 1] += w1 * pl;
                Mb[(size_t) b0] += w0 * pm;  Mb[(size_t) b0 + 1] += w1 * pm;
            }

            std::array<float, BandLayout::kMaxBands> gDb {};
            for (int b = 0; b < nb; ++b)
            {
                auto& st = bandStats[(size_t) c][(size_t) b];
                // leakage regression only on bleed-dominant frames (unbiased by the performer)
                if (refActive && meters && Yb[(size_t) b] > 1.0e-14f && localRatio[(size_t) c][(size_t) b] < 0.25f)
                {
                    const double y = Yb[(size_t) b], e = Eb[(size_t) b];
                    st.mY  = statA * st.mY  + (1.0 - statA) * y;
                    st.mE  = statA * st.mE  + (1.0 - statA) * e;
                    st.mYY = statA * st.mYY + (1.0 - statA) * y * y;
                    st.mEY = statA * st.mEY + (1.0 - statA) * e * y;
                    const double var = st.mYY - st.mY * st.mY;
                    if (var > 1.0e-30)
                    {
                        // slope of residual power on model power, never above the plain ratio
                        const double eta = juce::jmin ((st.mEY - st.mE * st.mY) / var, st.mE / (st.mY + 1.0e-30));
                        st.eta = (float) juce::jlimit (0.0, 1.0, eta);
                    }
                }

                auto& ls = lSmooth[(size_t) c][(size_t) b];
                const bool onset = Lb[(size_t) b] > 2.0f * ls;   // the wanted source starts: release fast
                ls = lA * ls + (1.0f - lA) * Lb[(size_t) b];

                float target = 1.0f;
                if (betaEff > 0.0f)
                {
                    const float a = alphaUser * binAlpha[(size_t) juce::jlimit (0, K - 1, (int) layout.centreBin[(size_t) b])];
                    const float resid = a * a * (st.eta + tailRatio[(size_t) c][(size_t) b]) * Yb[(size_t) b];
                    target = juce::jlimit (floorLin, 1.0f, 1.0f - betaEff * resid / juce::jmax (ls, 1.0e-20f));
                }

                auto& g = bandGain[(size_t) c][(size_t) b];
                g = target < g ? target + (g - target) * gAtt : target + (g - target) * (onset ? gRelFast : gRel);
                if (beta <= 0.0f) g = 1.0f;

                // never-worse band clamp: output band power <= input + 0.3 dB
                auto& ci = clampIn[(size_t) c][(size_t) b];
                auto& co = clampOut[(size_t) c][(size_t) b];
                ci = cA * ci + (1.0f - cA) * Mb[(size_t) b];
                co = cA * co + (1.0f - cA) * Lb[(size_t) b] * g * g;
                float clamp = 1.0f;
                if (co > 1.07f * ci && co > 1.0e-20f)
                    clamp = std::sqrt (1.07f * ci / co);
                // fast path: a sudden burst (e.g. a reference unrelated to the mic) is caught
                // within the frame, with a +1 dB margin so normal frames are untouched
                const float inst = Lb[(size_t) b] * g * g;
                if (inst > 1.26f * Mb[(size_t) b] && inst > 1.0e-20f)
                    clamp = juce::jmin (clamp, std::sqrt (1.26f * Mb[(size_t) b] / inst));

                const float total = g * clamp;
                gDb[(size_t) b] = total;   // linear (interpolated onto bins below)
                if (c == 0) bandGainDb[(size_t) b] = juce::Decibels::gainToDecibels (g, -80.0f);

                bandM[(size_t) b] += Mb[(size_t) b];
                bandY[(size_t) b] += Yb[(size_t) b];
                bandO[(size_t) b] += Lb[(size_t) b] * total * total;
            }

            layout.interpolate (gDb.data(), binScratch.data());

            if (c == 0 && gainLog != nullptr && gainLogCount + nb <= gainLogCap)
            {
                for (int b = 0; b < nb; ++b)
                    gainLog[gainLogCount + b] = juce::Decibels::gainToDecibels (gDb[(size_t) b], -80.0f);
                gainLogCount += nb;
            }

            double sM = 0.0, sY = 0.0, sO = 0.0, sL = 0.0, sE = 0.0;
            for (int k = 0; k < K; ++k)
            {
                const float gk = binScratch[(size_t) k];
                const float a = alphaUser * binAlpha[(size_t) k];
                const float m_r = fm[2 * k], m_i = fm[2 * k + 1];
                const float y_r = fy[2 * k], y_i = fy[2 * k + 1];
                const float l_r = m_r - a * y_r, l_i = m_i - a * y_i;
                const float o_r = gk * l_r, o_i = gk * l_i;
                const float e_r = m_r - y_r, e_i = m_i - y_i;

                const float pm = m_r * m_r + m_i * m_i, py = y_r * y_r + y_i * y_i, po = o_r * o_r + o_i * o_i;
                if (binAlpha[(size_t) k] > 0.5f)
                {
                    sM += pm; sY += py; sO += po;
                    sL += l_r * l_r + l_i * l_i;
                    sE += e_r * e_r + e_i * e_i;
                }
                if (c == 0)
                {
                    specScratchM[(size_t) k] = pm * powerNorm;
                    specScratchY[(size_t) k] = py * powerNorm;
                    specScratchO[(size_t) k] = po * powerNorm;
                }

                float r_r, r_i;
                if (listen == GoboParams::removed)     { r_r = m_r - o_r; r_i = m_i - o_i; }
                else if (listen == GoboParams::model)  { r_r = alphaUser * y_r; r_i = alphaUser * y_i; }
                else if (listen == GoboParams::input)  { r_r = matchGain * m_r; r_i = matchGain * m_i; }
                else                                   { r_r = m_r + mix * (o_r - m_r); r_i = m_i + mix * (o_i - m_i); }

                // output gain, then bypass crossfade to the latency-aligned input
                fm[2 * k]     = wet * r_r * outG + bypassAmt * m_r;
                fm[2 * k + 1] = wet * r_i * outG + bypassAmt * m_i;
            }
            sumM += sM; sumY += sY; sumO += sO; sumL += sL; sumE += sE;

            fft->inverse (fm);
            float* acc = outAcc[(size_t) c].data();
            for (int i = 0; i < N; ++i)
                acc[(writePos + i) & mask] += fm[i] * w[i] * olaScale;
        }

        // Meters
        if (meters)
        {
            const bool bleedDominant = refActive && frameLocalToBleed < 0.25f && sumM > 1.0e-14;
            const double a = std::exp (-hopSec / 0.5);
            if (bleedDominant)
            {
                smM = a * smM + (1 - a) * sumM;
                smE = a * smE + (1 - a) * sumE;
                smO = a * smO + (1 - a) * sumO;
                smL = a * smL + (1 - a) * sumL;
                erleEst       = juce::jlimit (0.0f, 80.0f, (float) (10.0 * std::log10 ((smM + 1e-30) / (smE + 1e-30))));
                removedTotal  = juce::jlimit (0.0f, 80.0f, (float) (10.0 * std::log10 ((smM + 1e-30) / (smO + 1e-30))));
                removedLinear = juce::jlimit (0.0f, 80.0f, (float) (10.0 * std::log10 ((smM + 1e-30) / (smL + 1e-30))));
                removedHoldHops = 0;
                for (int b = 0; b < nb; ++b)
                {
                    const float bi = bandO[(size_t) b] > 0.0 ? juce::jlimit (0.0f, 80.0f, (float) (10.0 * std::log10 (bandM[(size_t) b] / bandO[(size_t) b]))) : 0.0f;
                    bandRemoved[(size_t) b] = bi + (bandRemoved[(size_t) b] - bi) * (float) a;
                }
            }
            else
            {
                ++removedHoldHops;
            }

            // level match for the "Input" listen mode (frozen while selected)
            if (refActive && listen != GoboParams::input)
            {
                const double am = std::exp (-hopSec / 10.0);
                matchIn  = am * matchIn  + (1 - am) * sumM;
                matchOut = am * matchOut + (1 - am) * sumO;
                if (matchIn > 1.0e-20)
                    matchGain = juce::jlimit (juce::Decibels::decibelsToGain (-12.0f), 1.0f, (float) std::sqrt (matchOut / matchIn));
            }

            micLevel = micLevel * 0.8f + 0.2f * (float) (sumM * powerNorm / juce::jmax (1, numMain));
            outLevel = outLevel * 0.8f + 0.2f * (float) (sumO * powerNorm / juce::jmax (1, numMain));
        }

        for (int b = 0; b < nb; ++b)
            bandBleedDb[(size_t) b] = toDb (bandY[(size_t) b] / juce::jmax (1, numMain));
        lastBandO = bandO;

        if (++hopsSincePublish >= 2)
        {
            hopsSincePublish = 0;
            publishTelemetry (refActive, learning, holding);
        }
        if (++hopsSincePath >= 8)
        {
            hopsSincePath = 0;
            publishPath();
        }
    }

    void publishPath() noexcept
    {
        auto& t = pathOut.back();
        const int len = canceller.getImpulseResponseLength();
        const int dec = juce::jmax (1, (len + GoboPathSnapshot::kMaxIrTaps - 1) / GoboPathSnapshot::kMaxIrTaps);
        const int outLen = len / dec;
        const int nf = canceller.numFiltersFor (0);
        for (int f = 0; f < nf; ++f)
        {
            const float* ir = canceller.getImpulseResponse (0, f);
            auto& dst = t.ir[(size_t) f];
            for (int i = 0; i < outLen; ++i)
                dst[(size_t) i] = ir[i * dec];
        }
        t.irLength = outLen;
        t.irCount = nf;
        t.irDecimation = dec;
        t.lookaheadSamples = appliedLa;
        t.refOffsetSamples = appliedRefOffset;
        t.sampleRate = sampleRate;
        t.serial = ++pathSerial;
        pathOut.publish();
    }

    void publishTelemetry (bool refActive, bool learning, bool holding) noexcept
    {
        auto& t = telemetry.back();

        for (int i = 0; i < GoboTelemetry::kSpectrumPoints; ++i)
        {
            float pm = 0.0f, py = 0.0f, po = 0.0f;
            for (int k = specLo[(size_t) i]; k <= specHi[(size_t) i]; ++k)
            {
                pm = juce::jmax (pm, specScratchM[(size_t) k]);
                py = juce::jmax (py, specScratchY[(size_t) k]);
                po = juce::jmax (po, specScratchO[(size_t) k]);
            }
            t.micDb[(size_t) i]   = toDb (pm);
            t.modelDb[(size_t) i] = toDb (py);
            t.outDb[(size_t) i]   = toDb (po);
        }

        const int nb = juce::jmin (layout.numBands, GoboTelemetry::kMaxBands);
        t.numBands = nb;
        const auto& dg = canceller.getDiagnostics (0);
        juce::ignoreUnused (dg);
        for (int b = 0; b < nb; ++b)
        {
            t.bandHz[(size_t) b]         = layout.centreHz[(size_t) b];
            t.bleedDb[(size_t) b]        = bandBleedDb[(size_t) b];
            t.residualOutDb[(size_t) b]  = toDb (lastBandO[(size_t) b] / juce::jmax (1, numMain)) ;
            t.removedDb[(size_t) b]      = bandRemoved[(size_t) b];
            const float eta              = bandStats[0][(size_t) b].eta;
            t.ceilingDb[(size_t) b]      = juce::jlimit (0.0f, 60.0f, -10.0f * std::log10 (juce::jmax (eta, 1.0e-4f)));
            t.residualGainDb[(size_t) b] = bandGainDb[(size_t) b];
            t.inFocus[(size_t) b]        = binAlpha[(size_t) juce::jlimit (0, K - 1, (int) layout.centreBin[(size_t) b])] > 0.5f ? 1 : 0;
            t.localDominant[(size_t) b]  = (refActive && bandLocalRatio[(size_t) b] > 4.0f) ? 1 : 0;
        }

        GoboTelemetry::State st = GoboTelemetry::State::tracking;
        const bool localSource = refActive && frameLocalToBleed > 4.0f && confidence > 0.3f;
        if (! refConnected)          st = GoboTelemetry::State::noReference;
        else if (guardLatchHops > 0) st = GoboTelemetry::State::guard;
        else if (! refActive)        st = GoboTelemetry::State::listening;
        else if (learning)           st = GoboTelemetry::State::learning;
        else if (holding)            st = GoboTelemetry::State::hold;
        else if (localSource)        st = GoboTelemetry::State::localSource;

        t.removedTotalDb    = removedTotal;
        t.removedLinearDb   = removedLinear;
        t.removedResidualDb = juce::jmax (0.0f, removedTotal - removedLinear);
        t.erleDb            = erleEst;
        t.confidence        = confidence;
        t.bleedToSourceDb   = juce::jlimit (-60.0f, 60.0f, toDb (bleedPow) - toDb (localPow));
        t.refLevelDb        = toDb (refLevel);
        t.micLevelDb        = toDb (micLevel);
        t.outLevelDb        = toDb (outLevel);
        t.refCoherence      = coherence;
        t.learnProgress     = params.mode == GoboParams::learn
                                ? (learnComplete.load() ? 1.0f : juce::jlimit (0.0f, 1.0f, learnElapsed / juce::jmax (0.1f, params.learnTimeSec)))
                                : 0.0f;
        t.refModeInEffect   = appliedTopologyKey == 2 ? 1 : 0;
        t.guardCount        = guardCount;
        t.refConnected      = refConnected;
        t.refActive         = refActive;
        t.guardLatched      = guardLatchHops > 0;
        t.learnComplete     = learnComplete.load();
        t.bypassed          = params.bypass;
        t.state             = st;
        t.lookaheadSamples  = appliedLa;
        t.refOffsetSamples  = appliedRefOffset;
        t.latencySamples    = getLatencySamples();
        t.hop               = B;
        t.sampleRate        = sampleRate;
        t.frameCounter      = ++frameCounter;
        telemetry.publish();
    }

    //==============================================================================
    struct BandStat { double mY = 0, mE = 0, mYY = 0, mEY = 0; float eta = 0.0f; };
    using BandArray = std::array<float, BandLayout::kMaxBands>;

    GoboParams params;
    double sampleRate = 48000.0;
    int numMain = 1, B = 256, N = 1024, K = 513, maxBlock = 512, maxLookahead = 480, maxPartitions = 1;
    bool preparedFlag = false;
    OffsetFinder* finder = nullptr;
    float* gainLog = nullptr;
    int gainLogCap = 0, gainLogCount = 0;

    BleedCanceller canceller;
    BleedCanceller::Snapshot snapshot, learnRef;
    bool snapshotValid = false, learnRefValid = false;
    std::vector<float> shiftTemp;   // the impulse response of the filter being re-aligned (Pmax * B taps)

    TripleBuffer<ModelSnapshot> modelOut;
    juce::CriticalSection consumerLock;
    int modelStep = 0;
    unsigned modelSerial = 0, pathSerial = 0;

    juce::SpinLock pendingLock;
    juce::MemoryBlock pendingBlob;
    std::atomic<bool> pendingReady { false };
    std::atomic<unsigned> modelEpoch { 1 };

    std::unique_ptr<RealFFT> fft;
    std::vector<float> window;
    float olaScale = 1.0f, powerNorm = 1.0f;
    BandLayout layout;
    std::vector<int> cancBand;
    std::vector<float> cancWeight;
    std::array<std::vector<float>, 2> lateTail;       // per main channel
    std::array<std::vector<float>, 2> muScale;        // per main channel

    std::array<std::vector<float>, 2> micRing, yRing, outAcc, hopMic, hopY, hopE, hopKey, specM, specY;
    std::array<std::vector<float>, 2> micDelay, keyDelay;
    std::vector<float> rawMic, rawRef;
    std::vector<float> binAlpha, binScratch, cancMask, specScratchM, specScratchY, specScratchO;
    std::array<int, GoboTelemetry::kSpectrumPoints> specLo {}, specHi {};
    int micDelayCap = 1, keyDelayCap = 1, micWrite = 0, keyWrite = 0, writePos = 0, hopCount = 0;
    int numKeyChannels = 0;

    std::array<std::array<BandStat, BandLayout::kMaxBands>, 2> bandStats {};
    std::array<BandArray, 2> bandGain {}, lSmooth {}, clampIn {}, clampOut {};
    BandArray bandGainDb {}, bandRemoved {}, bandBleedDb {}, bandLocalRatio {};
    std::array<double, BandLayout::kMaxBands> lastBandO {};

    float removedTotal = 0.0f, removedLinear = 0.0f, erleEst = 0.0f, confidence = 0.0f, convergedSec = 0.0f;
    int removedHoldHops = 0;
    double smM = 0, smE = 0, smO = 0, smL = 0;
    float refLevel = 0.0f, micLevel = 0.0f, outLevel = 0.0f;
    double guardMic = 0.0, guardErr = 0.0, bleedPow = 0.0, localPow = 0.0, matchIn = 0.0, matchOut = 0.0;
    float matchGain = 1.0f, frameLocalToBleed = 0.0f;
    std::array<float, 2> tailDecay {};
    float bypassAmt = 0.0f, learnElapsed = 0.0f, cancelGate = 1.0f;
    int guardOverHops = 0, inflateHops = 0, guardLatchHops = 0, guardQuietHops = 0, snapshotTimer = 0, guardCount = 0;
    int hopsSincePublish = 0, hopsSincePath = 0, plateauChecks = 0;
    int plateauCursor = 0;                       // next partition of this period's plateau sweep
    double plateauDiff = 0.0, plateauEnergy = 0.0;
    std::array<float, 3> erleHistory {};
    int lastMode = -1, appliedLookaheadIdx = -1, appliedRefOffset = -1, appliedLa = 0, appliedTopologyKey = -1;
    bool realignActive = false;           // a re-alignment sweep runs (adaptation frozen, see realignStep)
    int largestShift = 0;
    std::array<int, 4> pendingShift {};   // per filter (c * 2 + f), samples still to apply
    int realignFilter = -1, realignPart = 0, realignShift = 0;   // the filter being shifted, its progress
    bool realignGathering = false;
    int maxCallbackFfts = 0;              // the most canceller FFTs in one process() call (test hook)

    void clearRealign() noexcept
    {
        realignActive = false;
        largestShift = 0;
        pendingShift.fill (0);
        realignFilter = -1;
        realignPart = 0;
        realignShift = 0;
        realignGathering = false;
    }
    float lastFocusLo = -1.0f, lastFocusHi = -1.0f;
    bool refConnected = false, lastRefActive = false;
    double cohLL = 0, cohRR = 0, cohLR_re = 0, cohLR_im = 0;
    float coherence = 1.0f, midShare = 1.0f, autoTimer = 0.0f, autoDwell = 0.0f;
    bool autoDual = false;
    unsigned frameCounter = 0;

    std::atomic<bool> resetRequest { false }, learnRequest { false }, learnComplete { false };
    std::atomic<uint32_t> learnRequestedGen { 0 }, learnCompletedGen { 0 }, learnLockCount { 0 };
    std::atomic<bool> modelRejected { false };
    uint32_t learnGen = 0;   // audio thread: the request generation of the pass in progress
    std::atomic<float> erleShared { 0.0f };
    std::atomic<bool> refActiveShared { false };
    std::atomic<bool> pathTrustedShared { false };   // convergedSec > 0, for hasTrustedPath()

    TripleBuffer<GoboTelemetry> telemetry;
    TripleBuffer<GoboPathSnapshot> pathOut;

    JUCE_DECLARE_NON_COPYABLE_WITH_LEAK_DETECTOR (GoboEngine)
};
