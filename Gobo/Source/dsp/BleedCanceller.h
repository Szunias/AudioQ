#pragma once

#include <juce_dsp/juce_dsp.h>
#include "RealFFT.h"
#include <array>
#include <cstdint>
#include <memory>
#include <vector>

/**
    BleedCanceller

    Multi-partition, overlap-save, frequency-domain adaptive filter (MDF /
    PBFDAF) with a diagonal frequency-domain Kalman update (Enzner & Vary 2006,
    Kuech et al. 2014). Each main channel owns up to two filters.

    Reference topologies per main channel:
        monoSc   : 1 filter on the (only) sidechain channel
        monoSum  : 1 filter on x = (L + R) / 2
        dual     : 2 filters (MISO) on L and R
    The frequency-domain delay lines of L, R and (L+R)/2 are all kept, so a
    switch between mono-sum and dual maps the coefficients exactly and the
    output is continuous.

    Per hop of B samples, per main channel:
        Yhat   = sum_{f,p} W_{f,p} . X_{fdl(f),p}                 prediction
        yhat   = last B samples of IFFT(Yhat)                     (overlap-save)
        e      = d - yhat,  E = FFT([0_B, e])
        S      = sum_{f,p} P |X|^2                                model-uncertainty power
        Psi_S  = max(smooth(|E|^2) - S/2, floor)                  local (wanted) source PSD
        mu     = P / (S + 2 Psi_S)                                Kalman gain, per bin
        W     += mu . conj(X) . E                                 (gradient-constrained)
        P      = A^2 (1 - mu |X|^2 / 2) P + (1 - A^2)(|W|^2 + delta)

    The step size is never hand-tuned: it is large while the model is uncertain
    and only the reference sounds, and collapses by itself when the local source
    dominates, which is what makes it robust to double talk.

    Memory is allocated in prepare(); everything else is real-time safe. Work per
    hop is bounded: whole-model passes (the causal projection on Hold entry and at
    the Learn lock, the IR readout of a restored model) are spread over the next
    hops at the gradient constraint's rate instead of running in one callback.
*/
class BleedCanceller
{
public:
    static constexpr int kMaxMain = 2;
    static constexpr int kFilters = 2;      // per main channel
    static constexpr int kFdls    = 3;      // L (or mono SC), R, (L+R)/2
    static constexpr int kConstraintsPerHop = 2;   // partitions per used filter and hop (gradient constraint, full passes)

    enum class Topology : int { monoSc = 0, monoSum, dual };

    struct Settings
    {
        bool  adapt            = true;    // false: predict + subtract only (Hold)
        float forgetting2      = 0.9999f; // A^2
        float deltaFloor       = 1.0e-7f; // process-noise floor
        bool  proximityBound   = false;   // close-mic constraint
        float proximityGain2   = 1.0f;    // max per-bin path power
        int   zeroTapsBelow    = 0;       // close mic: force taps [0, n) to zero (no negative lags)
        const float* adaptMask = nullptr; // per-bin 0..1 (focus band), nullptr = all bins
        std::array<const float*, kMaxMain> muScale {}; // per channel, per-bin extra step scale (local-source protection)
        bool  refActive        = true;    // reference above the gate this hop
        float psiInflate       = 1.0f;    // guard: temporarily distrust the error
        float leakage          = 0.0f;    // W <- (1 - leakage) W per hop (dual regularisation)
        bool  allowFullPass    = true;    // false: a pending full pass waits (the engine is re-aligning the path)
    };

    static constexpr float kInitialP   = 0.5f;
    static constexpr float kPromotedP  = kInitialP * 0.02f;   // uncertainty floor of filters promoted mono-sum -> dual (a restored path's)
    static constexpr float kSanityPow2 = 251.0f;   // per-bin path energy <= +24 dB

    BleedCanceller() = default;

    //==============================================================================
    void prepare (int hop, int maxPartitions, int numMainChannels)
    {
        jassert (juce::isPowerOfTwo (hop));
        B        = hop;
        M        = 2 * hop;
        K        = hop + 1;
        Pmax     = juce::jmax (1, maxPartitions);
        numMain  = juce::jlimit (1, kMaxMain, numMainChannels);
        Pactive  = Pmax;

        fft = std::make_unique<RealFFT> (juce::roundToInt (std::log2 ((double) M)));

        const size_t spec = (size_t) Pmax * (size_t) K;
        for (int d = 0; d < kFdls; ++d)
        {
            Xre[(size_t) d].assign (spec, 0.0f);
            Xim[(size_t) d].assign (spec, 0.0f);
            Xpow[(size_t) d].assign (spec, 0.0f);
        }
        for (auto& h : refHist) h.assign ((size_t) B, 0.0f);

        for (int c = 0; c < kMaxMain; ++c)
        {
            for (int f = 0; f < kFilters; ++f)
            {
                auto& fl = filt[(size_t) c][(size_t) f];
                fl.Wre.assign (spec, 0.0f);
                fl.Wim.assign (spec, 0.0f);
                fl.P.assign (spec, kInitialP);
                fl.irTaps.assign ((size_t) Pmax * (size_t) B, 0.0f);
            }
            auto& ch = diag[(size_t) c];
            for (auto* v : { &ch.psiE, &ch.psiS, &ch.modelPow, &ch.modelPowE, &ch.tailPow })
                v->assign ((size_t) K, 0.0f);
            ch.partEnergy.assign ((size_t) Pmax, 0.0f);
            topo[(size_t) c] = Topology::monoSc;
        }

        work.assign ((size_t) M * 2, 0.0f);
        for (auto* v : { &Yre, &Yim, &Ere, &Eim, &Ssum, &tailRe, &tailIm, &stepScale, &binPow })
            v->assign ((size_t) K, 0.0f);

        reset();
    }

    /** Clears model, uncertainty and history. */
    void reset() noexcept
    {
        clearHistory();
        for (int c = 0; c < kMaxMain; ++c)
            for (int f = 0; f < kFilters; ++f)
                resetFilter (filt[(size_t) c][(size_t) f]);
        passHops = 0;
        passWriteBack = false;
    }

    /** Clears the learned path of every filter but keeps the signal history (model adoption). Only the
        active window is touched (W past it is always zero), so the work scales with the model in use;
        the caller sets the uncertainty of the filters it loads. */
    void resetModel() noexcept
    {
        const long n = (long) Pactive * (long) K, nt = (long) Pactive * (long) B;
        for (auto& row : filt)
            for (auto& f : row)
            {
                std::fill (f.Wre.begin(), f.Wre.begin() + n, 0.0f);
                std::fill (f.Wim.begin(), f.Wim.begin() + n, 0.0f);
                std::fill (f.P.begin(), f.P.begin() + n, kInitialP);
                std::fill (f.irTaps.begin(), f.irTaps.begin() + nt, 0.0f);
            }
        passHops = 0;
        passWriteBack = false;
    }

    /** Clears signal history (delay lines, PSD trackers) but keeps the learned path. */
    void clearHistory() noexcept
    {
        for (int d = 0; d < kFdls; ++d)
        {
            std::fill (Xre[(size_t) d].begin(), Xre[(size_t) d].end(), 0.0f);
            std::fill (Xim[(size_t) d].begin(), Xim[(size_t) d].end(), 0.0f);
            std::fill (Xpow[(size_t) d].begin(), Xpow[(size_t) d].end(), 0.0f);
        }
        for (auto& h : refHist) std::fill (h.begin(), h.end(), 0.0f);
        for (auto& ch : diag)
            for (auto* v : { &ch.psiE, &ch.psiS, &ch.modelPow, &ch.modelPowE, &ch.tailPow })
                std::fill (v->begin(), v->end(), 0.0f);
        head = 0;
        constraintCursor = 0;
    }

    /** Re-opens the model uncertainty (Learn start) without discarding the path. */
    void reopenUncertainty (float p0 = kInitialP) noexcept
    {
        for (auto& row : filt)
            for (auto& f : row)
                std::fill (f.P.begin(), f.P.end(), p0);
    }

    /** Sets the reference topology of main channel c. Mono-sum <-> dual switches
        map the coefficients exactly; any other change resets that channel. */
    void setTopology (int c, Topology t) noexcept
    {
        if (c < 0 || c >= kMaxMain) return;
        auto& cur = topo[(size_t) c];
        if (cur == t) return;

        auto& f0 = filt[(size_t) c][0];
        auto& f1 = filt[(size_t) c][1];
        const size_t n = (size_t) Pmax * (size_t) K;

        if (cur == Topology::monoSum && t == Topology::dual)
        {
            // x = (L + R)/2:  W_mono * x == (W_mono/2) * L + (W_mono/2) * R
            // The output stays continuous, but the mono-sum filter only ever saw the mid (L + R): the side
            // (L - R) path is unobserved, so the dual filters must not inherit a certainty about it. When
            // the sum cancelled (L = -R, the case Auto promotes for) P has decayed to the prior floor, and
            // a filter that "knows" it is right reads its whole error as local source and never learns.
            for (size_t i = 0; i < n; ++i)
            {
                f0.Wre[i] *= 0.5f; f0.Wim[i] *= 0.5f;
                f1.Wre[i] = f0.Wre[i]; f1.Wim[i] = f0.Wim[i];
                f0.P[i] = f1.P[i] = juce::jmax (f0.P[i], kPromotedP);
            }
            std::copy (f0.irTaps.begin(), f0.irTaps.end(), f1.irTaps.begin());
            for (auto& v : f0.irTaps) v *= 0.5f;
            for (auto& v : f1.irTaps) v *= 0.5f;
        }
        else if (cur == Topology::dual && t == Topology::monoSum)
        {
            for (size_t i = 0; i < n; ++i)
            {
                f0.Wre[i] += f1.Wre[i]; f0.Wim[i] += f1.Wim[i];
                f0.P[i] = juce::jmax (f0.P[i], f1.P[i]);
            }
            for (size_t i = 0; i < f0.irTaps.size(); ++i) f0.irTaps[i] += f1.irTaps[i];
            resetFilter (f1);
        }
        else
        {
            resetFilter (f0);
            resetFilter (f1);
        }
        cur = t;
    }

    /** Sets the topology of main channel c without mapping anything: only for a model being loaded into
        filters that resetModel() has just cleared. */
    void assignTopology (int c, Topology t) noexcept
    {
        if (c >= 0 && c < kMaxMain) topo[(size_t) c] = t;
    }

    Topology getTopology (int c) const noexcept { return topo[(size_t) c]; }
    int numFiltersFor (int c) const noexcept    { return topo[(size_t) c] == Topology::dual ? 2 : 1; }

    /** Number of partitions in use (model length = P * B samples). Never allocates. */
    void setActivePartitions (int p) noexcept
    {
        p = juce::jlimit (1, Pmax, p);
        if (p < Pactive)
        {
            for (auto& row : filt)
                for (auto& f : row)
                    for (int q = p; q < Pactive; ++q)
                    {
                        const size_t o = (size_t) q * (size_t) K;
                        std::fill (f.Wre.begin() + (long) o, f.Wre.begin() + (long) (o + (size_t) K), 0.0f);
                        std::fill (f.Wim.begin() + (long) o, f.Wim.begin() + (long) (o + (size_t) K), 0.0f);
                        std::fill (f.P.begin() + (long) o, f.P.begin() + (long) (o + (size_t) K), kInitialP);
                        std::fill (f.irTaps.begin() + (long) ((size_t) q * (size_t) B), f.irTaps.begin() + (long) ((size_t) (q + 1) * (size_t) B), 0.0f);
                    }
        }
        if (p != Pactive && passHops > 0)
            passHops = passLength (p);   // the cursor wraps differently now: start the pass over
        Pactive = p;
        constraintCursor %= Pactive;
    }

    int getActivePartitions() const noexcept { return Pactive; }
    int getMaxPartitions() const noexcept    { return Pmax; }
    int getHop() const noexcept              { return B; }
    int getNumBins() const noexcept          { return K; }

    //==============================================================================
    /**
        refs : 1 or 2 pointers to the B newest (aligned) sidechain samples (L, R)
        mic  : numMain pointers to the B newest (aligned) mic samples
        yhat : numMain outputs, predicted bleed
        err  : numMain outputs, mic - yhat
    */
    void processHop (const float* const* refs, int numRefs, const float* const* mic,
                     float* const* yhat, float* const* err, const Settings& s) noexcept
    {
        head = (head + 1) % Pmax;
        const size_t o = (size_t) head * (size_t) K;

        for (int d = 0; d < 2; ++d)
        {
            if (d == 1 && numRefs < 2)
            {
                // mono sidechain: R == L
                std::copy (Xre[0].begin() + (long) o, Xre[0].begin() + (long) (o + (size_t) K), Xre[1].begin() + (long) o);
                std::copy (Xim[0].begin() + (long) o, Xim[0].begin() + (long) (o + (size_t) K), Xim[1].begin() + (long) o);
                std::copy (Xpow[0].begin() + (long) o, Xpow[0].begin() + (long) (o + (size_t) K), Xpow[1].begin() + (long) o);
                std::copy (refHist[0].begin(), refHist[0].end(), refHist[1].begin());
                continue;
            }
            const float* src = refs[juce::jmin (d, numRefs - 1)];
            float* w = work.data();
            std::copy (refHist[(size_t) d].begin(), refHist[(size_t) d].end(), w);
            std::copy (src, src + B, w + B);
            std::copy (src, src + B, refHist[(size_t) d].begin());
            std::fill (w + M, w + 2 * M, 0.0f);
            fwd (w);

            float* xr = Xre[(size_t) d].data() + o;
            float* xi = Xim[(size_t) d].data() + o;
            float* xp = Xpow[(size_t) d].data() + o;
            for (int k = 0; k < K; ++k)
            {
                xr[k] = w[2 * k];
                xi[k] = w[2 * k + 1];
                xp[k] = xr[k] * xr[k] + xi[k] * xi[k];
            }
        }

        // (L + R) / 2 by linearity
        {
            const float* lr = Xre[0].data() + o; const float* li = Xim[0].data() + o;
            const float* rr = Xre[1].data() + o; const float* ri = Xim[1].data() + o;
            float* mr = Xre[2].data() + o; float* mi = Xim[2].data() + o; float* mp = Xpow[2].data() + o;
            for (int k = 0; k < K; ++k)
            {
                mr[k] = 0.5f * (lr[k] + rr[k]);
                mi[k] = 0.5f * (li[k] + ri[k]);
                mp[k] = mr[k] * mr[k] + mi[k] * mi[k];
            }
        }

        for (int c = 0; c < numMain; ++c)
            processChannel (c, mic[c], yhat[c], err[c], s);

        // The gradient constraint ran on kConstraintsPerHop partitions of every used filter (adapting
        // hops). On the other hops a pending full pass gets the same budget at the same cursor; an
        // adapting hop serves the pass as well (its constraint projects and refreshes those partitions).
        const bool constrained = s.adapt && s.refActive;
        if (constrained || (passHops > 0 && s.allowFullPass))
        {
            if (! constrained)
                for (int c = 0; c < numMain; ++c)
                    for (int f = 0; f < numFiltersFor (c); ++f)
                        for (int i = 0; i < kConstraintsPerHop && i < Pactive; ++i)
                            constrainPartition (filt[(size_t) c][(size_t) f], (constraintCursor + i) % Pactive, passWriteBack, 0);
            constraintCursor = (constraintCursor + kConstraintsPerHop) % juce::jmax (1, Pactive);
            if (passHops > 0 && --passHops == 0)
                passWriteBack = false;
        }
    }

    //==============================================================================
    /** Schedules a pass over every partition of the used filters, spread over the next
        ceil(Pactive / kConstraintsPerHop) hops (never all of it in one callback).
        writeBack = true projects each partition onto its B causal taps (Hold entry, Learn lock: canonical
        coefficients for an exact recall); false only recomputes the IR readout (a restored model). A
        projection that is already pending stays a projection. */
    void requestFullPass (bool writeBack) noexcept
    {
        passWriteBack = writeBack || (passHops > 0 && passWriteBack);
        passHops = passLength (Pactive);
    }

    bool isFullPassPending() const noexcept   { return passHops > 0; }
    bool isProjectionPending() const noexcept { return passHops > 0 && passWriteBack; }

    /** Filters in use: numFiltersFor (c) for each main channel. */
    int usedFilterCount() const noexcept
    {
        int n = 0;
        for (int c = 0; c < numMain; ++c) n += numFiltersFor (c);
        return n;
    }

    /** Recomputes the IR taps of one partition from W (one inverse FFT, no write-back). */
    void refreshPartition (int c, int f, int p) noexcept
    {
        constrainPartition (filt[(size_t) c][(size_t) f], p, false, 0);
    }

    /** Sets partition p of filter (c, f) to the B taps given (IR readout and W, one forward FFT). */
    void setPartitionTaps (int c, int f, int p, const float* taps) noexcept
    {
        auto& fl = filt[(size_t) c][(size_t) f];
        float* w = work.data();
        std::copy (taps, taps + B, fl.irTaps.begin() + (long) ((size_t) p * (size_t) B));
        std::copy (taps, taps + B, w);
        std::fill (w + B, w + 2 * M, 0.0f);
        fwd (w);
        const size_t o = (size_t) p * (size_t) K;
        for (int k = 0; k < K; ++k)
        {
            fl.Wre[o + (size_t) k] = w[2 * k];
            fl.Wim[o + (size_t) k] = w[2 * k + 1];
        }
    }

    /** Number of FFTs this canceller has run (work counter for the per-callback budget checks). */
    uint64_t getFftCount() const noexcept { return fftCount; }

    //==============================================================================
    struct Filter
    {
        std::vector<float> Wre, Wim, P, irTaps;
    };

    /** Per-channel diagnostics from the last hop (canceller grid, K bins). */
    struct Diagnostics
    {
        std::vector<float> psiE, psiS;    // smoothed error PSD and local-source PSD
        std::vector<float> modelPow;      // |Yhat|^2 (circular prediction spectrum, for ratios with tailPow)
        std::vector<float> modelPowE;     // |FFT([0, yhat])|^2: valid prediction, same domain as psiE / psiS
        std::vector<float> tailPow;       // |last-partition contribution|^2
        std::vector<float> partEnergy;    // sum_k |W_p,k|^2 per partition (all filters)
    };

    const Diagnostics& getDiagnostics (int c) const noexcept { return diag[(size_t) c]; }

    Filter& getFilter (int c, int f) noexcept             { return filt[(size_t) c][(size_t) f]; }
    const Filter& getFilter (int c, int f) const noexcept { return filt[(size_t) c][(size_t) f]; }

    /** Learned impulse response of filter (c, f), Pactive * B taps (refreshed round-robin). */
    const float* getImpulseResponse (int c, int f) const noexcept { return filt[(size_t) c][(size_t) f].irTaps.data(); }
    int getImpulseResponseLength() const noexcept { return Pactive * B; }

    /** Newest reference spectrum of delay line d (0 = L, 1 = R, 2 = mid). */
    const float* newestRe (int d) const noexcept { return Xre[(size_t) d].data() + (size_t) head * (size_t) K; }
    const float* newestIm (int d) const noexcept { return Xim[(size_t) d].data() + (size_t) head * (size_t) K; }

    using Snapshot = std::array<std::array<Filter, kFilters>, kMaxMain>;

    /** Copies the coefficients (not covariance) of the used filters' active partitions into dst (same
        dimensions). RT-safe; the work scales with the model in use, not with the largest one. Partitions
        past the active window are always zero, so a snapshot is valid only for the window and topology
        it was taken with (the engine drops it when either changes). */
    void copyCoefficientsTo (Snapshot& dst) const noexcept
    {
        const long n = (long) Pactive * (long) K;
        for (int c = 0; c < numMain; ++c)
            for (int f = 0; f < numFiltersFor (c); ++f)
            {
                const auto& a = filt[(size_t) c][(size_t) f];
                auto& b = dst[(size_t) c][(size_t) f];
                std::copy (a.Wre.begin(), a.Wre.begin() + n, b.Wre.begin());
                std::copy (a.Wim.begin(), a.Wim.begin() + n, b.Wim.begin());
            }
    }

    /** Restores a snapshot taken with the current window and topology (see copyCoefficientsTo). */
    void restoreCoefficientsFrom (const Snapshot& src, float p) noexcept
    {
        const long n = (long) Pactive * (long) K;
        for (int c = 0; c < numMain; ++c)
            for (int f = 0; f < numFiltersFor (c); ++f)
            {
                const auto& a = src[(size_t) c][(size_t) f];
                auto& b = filt[(size_t) c][(size_t) f];
                std::copy (a.Wre.begin(), a.Wre.begin() + n, b.Wre.begin());
                std::copy (a.Wim.begin(), a.Wim.begin() + n, b.Wim.begin());
                std::fill (b.P.begin(), b.P.begin() + n, p);
            }
        requestFullPass (false);   // IR readout of the restored path, over the next hops
    }

    /** Zeroes the path of the used filters but keeps a small uncertainty (guard fallback). Partitions past
        the active window are zero already, and unused filters never reach the output. */
    void clearCoefficients (float p) noexcept
    {
        const long n = (long) Pactive * (long) K;
        for (int c = 0; c < numMain; ++c)
            for (int fi = 0; fi < numFiltersFor (c); ++fi)
            {
                auto& f = filt[(size_t) c][(size_t) fi];
                std::fill (f.Wre.begin(), f.Wre.begin() + n, 0.0f);
                std::fill (f.Wim.begin(), f.Wim.begin() + n, 0.0f);
                std::fill (f.P.begin(), f.P.begin() + n, p);
                std::fill (f.irTaps.begin(), f.irTaps.begin() + (long) Pactive * (long) B, 0.0f);
            }
        passHops = 0;
        passWriteBack = false;
    }

    /** True if every coefficient of the used filters is finite. */
    bool coefficientsFinite() const noexcept
    {
        for (int c = 0; c < numMain; ++c)
            for (int f = 0; f < numFiltersFor (c); ++f)
            {
                const auto& fl = filt[(size_t) c][(size_t) f];
                float acc = 0.0f;
                const size_t n = (size_t) Pactive * (size_t) K;
                for (size_t i = 0; i < n; ++i)
                    acc += fl.Wre[i] * 0.0f + fl.Wim[i] * 0.0f + fl.P[i] * 0.0f;   // NaN/Inf propagate through *0
                if (! std::isfinite (acc)) return false;
            }
        return true;
    }

private:
    int slot (int p) const noexcept { return (head - p + Pmax) % Pmax; }

    static int passLength (int partitions) noexcept { return (partitions + kConstraintsPerHop - 1) / kConstraintsPerHop; }

    void fwd (float* w) noexcept { ++fftCount; fft->forward (w); }
    void inv (float* w) noexcept { ++fftCount; fft->inverse (w); }

    int fdlFor (int c, int f) const noexcept
    {
        switch (topo[(size_t) c])
        {
            case Topology::monoSum: return 2;
            case Topology::dual:    return f;
            case Topology::monoSc:  return 0;
        }
        return 0;
    }

    void resetFilter (Filter& f) noexcept
    {
        std::fill (f.Wre.begin(), f.Wre.end(), 0.0f);
        std::fill (f.Wim.begin(), f.Wim.end(), 0.0f);
        std::fill (f.P.begin(), f.P.end(), kInitialP);
        std::fill (f.irTaps.begin(), f.irTaps.end(), 0.0f);
    }

    /** Projects partition p onto B causal taps (zero the circular-wrap half); stores the taps.
        zeroBelow: taps with global index < zeroBelow are forced to zero (close mic). */
    void constrainPartition (Filter& f, int p, bool writeBack, int zeroBelow) noexcept
    {
        float* w = work.data();
        const size_t o = (size_t) p * (size_t) K;
        for (int k = 0; k < K; ++k)
        {
            w[2 * k]     = f.Wre[o + (size_t) k];
            w[2 * k + 1] = f.Wim[o + (size_t) k];
        }
        std::fill (w + 2 * K, w + 2 * M, 0.0f);
        inv (w);

        const int first = p * B;
        for (int i = 0; i < B && first + i < zeroBelow; ++i)
            w[i] = 0.0f;

        std::copy (w, w + B, f.irTaps.begin() + (long) ((size_t) p * (size_t) B));

        if (! writeBack)
            return;

        std::fill (w + B, w + 2 * M, 0.0f);
        fwd (w);
        for (int k = 0; k < K; ++k)
        {
            f.Wre[o + (size_t) k] = w[2 * k];
            f.Wim[o + (size_t) k] = w[2 * k + 1];
        }
    }

    void processChannel (int c, const float* mic, float* yOut, float* eOut, const Settings& s) noexcept
    {
        auto& dg = diag[(size_t) c];
        const int nf = numFiltersFor (c);

        // 1. prediction (+ last-partition contribution for the late-tail estimate)
        std::fill (Yre.begin(), Yre.end(), 0.0f);
        std::fill (Yim.begin(), Yim.end(), 0.0f);
        std::fill (tailRe.begin(), tailRe.end(), 0.0f);
        std::fill (tailIm.begin(), tailIm.end(), 0.0f);

        for (int f = 0; f < nf; ++f)
        {
            const auto& fl = filt[(size_t) c][(size_t) f];
            const int d = fdlFor (c, f);
            for (int p = 0; p < Pactive; ++p)
            {
                const size_t xo = (size_t) slot (p) * (size_t) K;
                const size_t wo = (size_t) p * (size_t) K;
                const float* xr = Xre[(size_t) d].data() + xo;
                const float* xi = Xim[(size_t) d].data() + xo;
                const float* wr = fl.Wre.data() + wo;
                const float* wi = fl.Wim.data() + wo;
                float* yr = Yre.data();
                float* yi = Yim.data();
                for (int k = 0; k < K; ++k)
                {
                    yr[k] += xr[k] * wr[k] - xi[k] * wi[k];
                    yi[k] += xr[k] * wi[k] + xi[k] * wr[k];
                }
                if (p == Pactive - 1)
                    for (int k = 0; k < K; ++k)
                    {
                        tailRe[(size_t) k] += xr[k] * wr[k] - xi[k] * wi[k];
                        tailIm[(size_t) k] += xr[k] * wi[k] + xi[k] * wr[k];
                    }
            }
        }

        for (int k = 0; k < K; ++k)
        {
            dg.modelPow[(size_t) k] = Yre[(size_t) k] * Yre[(size_t) k] + Yim[(size_t) k] * Yim[(size_t) k];
            dg.tailPow[(size_t) k]  = tailRe[(size_t) k] * tailRe[(size_t) k] + tailIm[(size_t) k] * tailIm[(size_t) k];
        }

        float* w = work.data();
        for (int k = 0; k < K; ++k)
        {
            w[2 * k]     = Yre[(size_t) k];
            w[2 * k + 1] = Yim[(size_t) k];
        }
        std::fill (w + 2 * K, w + 2 * M, 0.0f);
        inv (w);

        for (int i = 0; i < B; ++i)
        {
            yOut[i] = w[B + i];
            eOut[i] = mic[i] - yOut[i];
        }

        // valid prediction in the zero-padded error domain (for local-source / bleed ratios)
        std::fill (w, w + B, 0.0f);
        std::copy (yOut, yOut + B, w + B);
        std::fill (w + M, w + 2 * M, 0.0f);
        fwd (w);
        for (int k = 0; k < K; ++k)
        {
            const float y2 = w[2 * k] * w[2 * k] + w[2 * k + 1] * w[2 * k + 1];
            dg.modelPowE[(size_t) k] = 0.5f * dg.modelPowE[(size_t) k] + 0.5f * y2;
        }

        if (! s.refActive)
            return;

        // 2. error spectrum (also while holding: the local-source / bleed estimates that gate the
        //    residual stage, the meters and the confidence must keep tracking when W and P are frozen)
        std::fill (w, w + B, 0.0f);
        std::copy (eOut, eOut + B, w + B);
        std::fill (w + M, w + 2 * M, 0.0f);
        fwd (w);
        for (int k = 0; k < K; ++k)
        {
            Ere[(size_t) k] = w[2 * k];
            Eim[(size_t) k] = w[2 * k + 1];
        }

        // 3. Kalman gain denominator
        std::fill (Ssum.begin(), Ssum.end(), 0.0f);
        for (int f = 0; f < nf; ++f)
        {
            const auto& fl = filt[(size_t) c][(size_t) f];
            const int d = fdlFor (c, f);
            for (int p = 0; p < Pactive; ++p)
            {
                const float* xp = Xpow[(size_t) d].data() + (size_t) slot (p) * (size_t) K;
                const float* pp = fl.P.data() + (size_t) p * (size_t) K;
                for (int k = 0; k < K; ++k)
                    Ssum[(size_t) k] += xp[k] * pp[k];
            }
        }

        float* pe = dg.psiE.data();
        float* ps = dg.psiS.data();
        float meanE = 0.0f;
        for (int k = 0; k < K; ++k)
        {
            const float e2 = Ere[(size_t) k] * Ere[(size_t) k] + Eim[(size_t) k] * Eim[(size_t) k];
            pe[k] = 0.5f * pe[k] + 0.5f * e2;
            meanE += pe[k];
        }
        meanE /= (float) K;
        const float absFloor = 1.0e-12f * (float) M;
        for (int k = 0; k < K; ++k)
        {
            const float local = pe[k] - 0.5f * Ssum[(size_t) k];
            ps[k] = juce::jmax (local, juce::jmax (absFloor, 1.0e-4f * meanE)) * s.psiInflate;
        }

        if (! s.adapt)
            return;

        // 4. update every filter of this channel
        const float a2 = s.forgetting2;
        const float qn = 1.0f - a2;
        const float leak = 1.0f - s.leakage;

        for (int k = 0; k < K; ++k)
        {
            float mask = s.adaptMask != nullptr ? s.adaptMask[k] : 1.0f;
            if (s.muScale[(size_t) c] != nullptr) mask *= s.muScale[(size_t) c][k];
            stepScale[(size_t) k] = mask / (Ssum[(size_t) k] + 2.0f * ps[k] + 1.0e-30f);
        }
        std::fill (binPow.begin(), binPow.end(), 0.0f);
        std::fill (dg.partEnergy.begin(), dg.partEnergy.begin() + Pactive, 0.0f);

        for (int f = 0; f < nf; ++f)
        {
            auto& fl = filt[(size_t) c][(size_t) f];
            const int d = fdlFor (c, f);

            for (int p = 0; p < Pactive; ++p)
            {
                const size_t xo = (size_t) slot (p) * (size_t) K;
                const size_t wo = (size_t) p * (size_t) K;
                const float* xr = Xre[(size_t) d].data() + xo;
                const float* xi = Xim[(size_t) d].data() + xo;
                const float* xp = Xpow[(size_t) d].data() + xo;
                float* wr = fl.Wre.data() + wo;
                float* wi = fl.Wim.data() + wo;
                float* pp = fl.P.data() + wo;

                const float* er = Ere.data();
                const float* ei = Eim.data();
                const float* st = stepScale.data();
                float* bp = binPow.data();
                float partE = 0.0f;
                for (int k = 0; k < K; ++k)
                {
                    const float mu = st[k] * pp[k];

                    // W += mu * conj(X) * E
                    const float gr = xr[k] * er[k] + xi[k] * ei[k];
                    const float gi = xr[k] * ei[k] - xi[k] * er[k];
                    const float nr = leak * wr[k] + mu * gr;
                    const float ni = leak * wi[k] + mu * gi;
                    wr[k] = nr;
                    wi[k] = ni;

                    const float w2 = nr * nr + ni * ni;
                    bp[k] += w2;
                    partE += w2;
                    const float pk = a2 * (1.0f - 0.5f * mu * xp[k]) * pp[k] + qn * (w2 + s.deltaFloor);
                    pp[k] = pk < 1.0e-12f ? 1.0e-12f : (pk > 1.0e2f ? 1.0e2f : pk);
                }
                dg.partEnergy[(size_t) p] += partE;
            }

            // gradient constraint, round-robin
            for (int i = 0; i < kConstraintsPerHop && i < Pactive; ++i)
                constrainPartition (fl, (constraintCursor + i) % Pactive, true, s.zeroTapsBelow);
        }

        // 5. per-bin path power bounds: close-mic proximity and a hard sanity bound
        const float bound2 = s.proximityBound ? juce::jmin (s.proximityGain2, kSanityPow2) : kSanityPow2;
        for (int k = 0; k < K; ++k)
        {
            const float sum = binPow[(size_t) k];
            if (sum > bound2)
            {
                const float g = std::sqrt (bound2 / sum);
                for (int f = 0; f < nf; ++f)
                {
                    auto& fl = filt[(size_t) c][(size_t) f];
                    for (int p = 0; p < Pactive; ++p)
                    {
                        const size_t i = (size_t) p * (size_t) K + (size_t) k;
                        fl.Wre[i] *= g;
                        fl.Wim[i] *= g;
                    }
                }
            }
        }

        // (partition energies were accumulated in the update loop: decay of the learned path)
    }

    //==============================================================================
    std::unique_ptr<RealFFT> fft;
    int B = 256, M = 512, K = 257, Pmax = 1, Pactive = 1, numMain = 1;
    int head = 0, constraintCursor = 0;
    int passHops = 0;              // hops of a pending full pass still to run
    bool passWriteBack = false;    // that pass projects (true) or only refreshes the IR readout
    uint64_t fftCount = 0;

    std::array<std::vector<float>, kFdls> Xre, Xim, Xpow;
    std::array<std::vector<float>, 2> refHist;
    std::array<std::array<Filter, kFilters>, kMaxMain> filt;
    std::array<Topology, kMaxMain> topo {};
    std::array<Diagnostics, kMaxMain> diag;
    std::vector<float> work, Yre, Yim, Ere, Eim, Ssum, tailRe, tailIm, stepScale, binPow;

    JUCE_DECLARE_NON_COPYABLE_WITH_LEAK_DETECTOR (BleedCanceller)
};
