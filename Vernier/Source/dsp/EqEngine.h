#pragma once

// VERNIER: the equaliser engine (pure C++17, no JUCE). Combines FilterDesign (zero-latency analog-matched
// cascade), FirEngine (natural / linear phase), Dynamics (per-band dynamic EQ) into one real-time-safe processor.
//
//   EqEngine e; e.prepare (sr, maxBlock, numChannels, mode);   // allocates (message thread)
//   e.process (io, numCh, sidechain, numScCh, n, params);       // audio thread, RT-safe
//
// Band order matters: bands run in index order (band 1 first), each on its placement (Stereo / Left / Right /
// Mid / Side). In the FIR modes the same cascade is expressed as a 2x2 channel matrix per frequency.

#include "Common.h"
#include "FilterDesign.h"
#include "FirEngine.h"
#include "Dynamics.h"

#include <array>
#include <atomic>
#include <memory>
#include <vector>

namespace vernier
{
constexpr int kNumBands = 24;

enum class Placement : int { stereo = 0, left, right, mid, side, numPlacements };
enum class ProcMode : int { zeroLatency = 0, natural, linearLow, linearMedium, linearHigh, linearVeryHigh, linearMax, numModes };

struct BandParams
{
    bool used = false, on = true;
    dsp::BandSpec spec;
    Placement place = Placement::stereo;
    bool dynamic = false;
    dsp::DynSettings dyn;
    bool externalSidechain = false;
};

struct EngineParams
{
    std::array<BandParams, kNumBands> bands {};
    double gainScale = 1.0;           // -1 .. 2 (applies to the gains of bells, shelves and tilts)
    double outGainDb = 0.0, outPan = 0.0;   // pan -1 .. 1 (balance)
    bool autoGain = false, polarity = false, delta = false, bypass = false;
    int soloBand = -1;                // 0..23 to audition that band's region
};

/** Kernel length of a FIR mode at a sample rate (power of two; scales with the rate so the resolution in Hz holds). */
inline int firKernelLength (ProcMode m, double sampleRate) noexcept
{
    int base = 8192;   // natural phase
    switch (m)
    {
        case ProcMode::linearLow:      base = 2048;  break;
        case ProcMode::linearMedium:   base = 4096;  break;
        case ProcMode::linearHigh:     base = 8192;  break;
        case ProcMode::linearVeryHigh: base = 16384; break;
        case ProcMode::linearMax:      base = 32768; break;
        case ProcMode::natural:        base = 8192;  break;
        case ProcMode::zeroLatency:
        case ProcMode::numModes:       return 0;
    }
    const double scale = std::max (0.5, sampleRate / 48000.0);
    int len = base;
    while ((double) len < (double) base * scale * 0.999) len *= 2;
    return std::min (len, 131072);
}

class EqEngine
{
public:
    static constexpr int kControl = 32;          // samples between coefficient / dynamics updates
    static constexpr int kGrid = 2048;           // log-frequency grid for the FIR target

    void prepare (double sampleRate, int maxBlock, int numChannels, ProcMode m)
    {
        sr = sampleRate > 0.0 ? sampleRate : 48000.0;
        maxBlockSize = std::max (1, maxBlock);
        numCh = std::max (1, std::min (2, numChannels));
        procMode = m;

        dry.assign ((size_t) numCh, std::vector<float> ((size_t) maxBlockSize, 0.0f));
        scratchIn.assign ((size_t) 2, std::vector<double> ((size_t) maxBlockSize, 0.0));
        soloBuf.assign ((size_t) numCh, std::vector<float> ((size_t) maxBlockSize, 0.0f));

        for (auto& b : bands) b = BandState {};
        for (auto& d : dyn) { d.prepare (sr); d.reset(); }

        if (isFir())
        {
            fir = std::make_unique<dsp::FirEngine>();
            fir->prepare (sr, maxBlockSize, firKernelLength (procMode, sr),
                          procMode == ProcMode::natural ? dsp::FirMode::natural : dsp::FirMode::linear, numCh);
            latency = fir->latencySamples();
            buildGridTables();
        }
        else
        {
            fir.reset();
            latency = 0;
        }

        // latency-aligned dry for bypass, delta and solo
        delayLen = latency + maxBlockSize + 1;
        delayLine.assign ((size_t) numCh, std::vector<float> ((size_t) delayLen, 0.0f));
        delayWrite = 0;

        reset();
    }

    ProcMode mode() const noexcept { return procMode; }
    int latencySamples() const noexcept { return latency; }
    double sampleRate() const noexcept { return sr; }
    bool isFir() const noexcept { return procMode != ProcMode::zeroLatency; }

    void reset() noexcept
    {
        for (auto& b : bands)
        {
            for (auto& path : b.state) for (auto& st : path) st.reset();
            for (auto& st : b.detState) st.reset();
            b.initialised = false;
            b.mix = b.mixTarget = 0.0;
        }
        for (auto& st : soloState) for (auto& s : st) s.reset();
        for (auto& d : dyn) d.reset();
        for (auto& line : delayLine) std::fill (line.begin(), line.end(), 0.0f);
        delayWrite = 0;
        if (fir) fir->reset();
        firstBlock = true;
        controlCountdown = 0;
        firCountdown = 0;
        targetDirty = true;
        for (auto& v : telemetryOffset) v.store (0.0f, std::memory_order_relaxed);
        for (auto& v : telemetryLevel) v.store (-120.0f, std::memory_order_relaxed);
    }

    /** io: numChannels buffers of n samples (n <= maxBlock), processed in place. sidechain may be null. */
    void process (float* const* io, int numChannels, const float* const* sidechain, int numScChannels, int n,
                  const EngineParams& p) noexcept
    {
        if (n <= 0 || io == nullptr) return;
        n = std::min (n, maxBlockSize);
        const int ch = std::min (numChannels, numCh);

        // dry copy (sanitised) + latency-aligned dry
        for (int c = 0; c < ch; ++c)
        {
            auto* d = dry[(size_t) c].data();
            for (int i = 0; i < n; ++i) { const float x = io[c][i]; d[i] = std::isfinite (x) ? x : 0.0f; io[c][i] = d[i]; }
        }
        writeDelay (ch, n);

        // the detector input (pre-EQ: what the band hears does not depend on the other bands)
        prepareDetectorSources (ch, sidechain, numScChannels, n);

        applyBandChanges (p);

        if (isFir())
            processFir (io, ch, n, p);
        else
            processIir (io, ch, n, p);

        // solo (audition the soloed band's region of the aligned dry), delta, output stage, bypass
        finish (io, ch, n, p);
        firstBlock = false;
    }

    // ------------------------------------------------------------------ telemetry (any thread)
    float bandOffsetDb (int b) const noexcept { return telemetryOffset[(size_t) clampBand (b)].load (std::memory_order_relaxed); }
    float bandLevelDb (int b) const noexcept  { return telemetryLevel[(size_t) clampBand (b)].load (std::memory_order_relaxed); }
    float autoGainDb() const noexcept         { return autoGainShown.load (std::memory_order_relaxed); }

    /** The static curve's auto-gain compensation (dB) for these parameters: minus the power average of the
        combined curve over 20 Hz - 20 kHz with equal weight per octave (pink-noise programme). */
    static double autoGainCompensation (const EngineParams& p, double sampleRate) noexcept
    {
        constexpr int points = 48;
        double sum = 0.0;
        for (int k = 0; k < points; ++k)
        {
            const double f = 20.0 * std::pow (1000.0, (k + 0.5) / points);
            if (f >= 0.49 * sampleRate) { sum += 1.0; continue; }
            double powL = 1.0, powR = 1.0;
            for (int b = 0; b < kNumBands; ++b)
            {
                const auto& bp = p.bands[(size_t) b];
                if (! bp.used || ! bp.on) continue;
                auto spec = bp.spec;
                if (dsp::usesGain (spec.shape)) spec.gainDb *= p.gainScale;
                const double m = dsp::linearPhaseMagnitude (spec, f);
                const double pw = m * m;
                switch (bp.place)
                {
                    case Placement::left:  powL *= pw; break;
                    case Placement::right: powR *= pw; break;
                    case Placement::side:  break;                       // side alone leaves a mono programme
                    case Placement::stereo:
                    case Placement::mid:
                    case Placement::numPlacements: powL *= pw; powR *= pw; break;
                }
            }
            sum += 0.5 * (powL + powR);
        }
        const double avg = sum / points;
        return -10.0 * std::log10 (std::max (avg, 1.0e-12));
    }

private:
    static int clampBand (int b) noexcept { return std::max (0, std::min (kNumBands - 1, b)); }

    /** A designed cascade realised as state-variable sections (see dsp::SvfCoefs: same response, clean
        under modulation). */
    struct SvfList
    {
        std::array<dsp::SvfCoefs, dsp::kMaxSections> s {};
        int n = 0;
        void set (const dsp::SectionList& l) noexcept
        {
            n = l.n;
            for (int k = 0; k < l.n; ++k) s[(size_t) k] = dsp::SvfCoefs::fromBiquad (l.s[(size_t) k]);
        }
    };
    using SvfStates = std::array<dsp::SvfState, dsp::kMaxSections>;

    struct BandState
    {
        bool initialised = false;
        // what the band is currently running (smoothed toward the parameters)
        dsp::BandSpec cur;
        Placement place = Placement::stereo;
        bool active = false;              // used && on (the target)
        double mix = 0.0, mixTarget = 0.0;   // 0 = band out, 1 = band in (fades on discrete changes)
        bool pendingSwitch = false;       // a discrete change waits until mix reaches 0
        dsp::BandSpec pendingSpec;
        Placement pendingPlace = Placement::stereo;
        dsp::SectionList design;                // the designed cascade (biquads)
        SvfList coefs;                          // ... as run
        std::array<SvfStates, 2> state {};      // two signal paths (L/R or M/S)
        dsp::SectionList detDesign;
        SvfList detCoefs;
        SvfStates detState {};
        double detFreq = -1.0, detQ = -1.0; int detShape = -1;
        double lastDesignedGain = 1.0e9, lastDesignedFreq = -1.0, lastDesignedQ = -1.0;
        // FIR target cache
        bool gridValid = false;
        dsp::BandSpec gridSpec;
        bool gridDynamic = false;
    };


    // ------------------------------------------------------------------ parameters -> band states
    void applyBandChanges (const EngineParams& p) noexcept
    {
        for (int b = 0; b < kNumBands; ++b)
        {
            auto& s = bands[(size_t) b];
            const auto& bp = p.bands[(size_t) b];
            const bool active = bp.used && bp.on;
            auto target = sanitisedSpec (bp.spec);

            if (! s.initialised || firstBlock)
            {
                s.initialised = true;
                s.cur = target;
                s.place = bp.place;
                s.active = active;
                s.mix = s.mixTarget = active ? 1.0 : 0.0;
                s.pendingSwitch = false;
                s.lastDesignedGain = 1.0e9;
                targetDirty = true;
                continue;
            }

            const bool discrete = target.shape != s.cur.shape || target.slope != s.cur.slope || bp.place != s.place;
            if (active != s.active)
            {
                s.active = active;
                s.mixTarget = active ? 1.0 : 0.0;
                if (active && s.mix <= 0.0)
                {
                    // coming in from silence: start from the target, no glide
                    s.cur = target; s.place = bp.place; resetBand (s); s.lastDesignedGain = 1.0e9;
                }
                targetDirty = true;
            }
            if (discrete && active)
            {
                if (s.mix <= 0.0) { s.cur = target; s.place = bp.place; resetBand (s); s.lastDesignedGain = 1.0e9; s.mixTarget = 1.0; }
                else { s.pendingSwitch = true; s.pendingSpec = target; s.pendingPlace = bp.place; s.mixTarget = 0.0; }
                targetDirty = true;
            }
            else if (! discrete)
            {
                s.pendingSwitch = false;
            }
            if (! discrete)
            {
                // continuous parameters glide (see stepSmoothing); remember the target
                s.pendingSpec = target;
            }
            dyn[(size_t) b].setSettings (bp.dyn);
        }
    }

    static dsp::BandSpec sanitisedSpec (dsp::BandSpec s) noexcept
    {
        s.freq = dsp::clampd (s.freq, 10.0, 30000.0);
        s.gainDb = dsp::clampd (s.gainDb, -30.0, 30.0);
        s.q = dsp::clampd (s.q, 0.025, 40.0);
        return s;
    }

    static void resetBand (BandState& s) noexcept
    {
        for (auto& path : s.state) for (auto& st : path) st.reset();
    }

    /** One control step (kControl samples): glide continuous parameters, advance band fades, apply pending switches. */
    void stepSmoothing (const EngineParams& p, int samples) noexcept
    {
        const double a = 1.0 - std::exp (-(double) samples / (0.020 * sr));   // ~20 ms glide
        const double fade = (double) samples / (0.010 * sr);                   // 10 ms fades
        for (int b = 0; b < kNumBands; ++b)
        {
            auto& s = bands[(size_t) b];
            const auto& bp = p.bands[(size_t) b];
            if (! s.pendingSwitch)
            {
                const auto t = sanitisedSpec (bp.spec);
                if (t.shape == s.cur.shape && t.slope == s.cur.slope)
                {
                    const double lf = std::log (s.cur.freq), lq = std::log (s.cur.q);
                    s.cur.freq = std::exp (lf + (std::log (t.freq) - lf) * a);
                    s.cur.q = std::exp (lq + (std::log (t.q) - lq) * a);
                    s.cur.gainDb += (t.gainDb - s.cur.gainDb) * a;
                    if (std::abs (std::log (t.freq / s.cur.freq)) < 1.0e-5) s.cur.freq = t.freq;
                    if (std::abs (std::log (t.q / s.cur.q)) < 1.0e-5) s.cur.q = t.q;
                    if (std::abs (t.gainDb - s.cur.gainDb) < 1.0e-4) s.cur.gainDb = t.gainDb;
                }
            }
            if (s.mix < s.mixTarget) s.mix = std::min (s.mixTarget, s.mix + fade);
            else if (s.mix > s.mixTarget) s.mix = std::max (s.mixTarget, s.mix - fade);
            if (s.pendingSwitch && s.mix <= 0.0)
            {
                s.cur = s.pendingSpec; s.place = s.pendingPlace; s.pendingSwitch = false;
                resetBand (s);
                s.lastDesignedGain = 1.0e9;
                if (s.active) s.mixTarget = 1.0;
                targetDirty = true;
            }
        }
    }

    double effectiveGain (int b, const EngineParams& p) const noexcept
    {
        const auto& s = bands[(size_t) b];
        double g = s.cur.gainDb;
        if (p.bands[(size_t) b].dynamic) g += dyn[(size_t) b].offsetDb();
        return dsp::usesGain (s.cur.shape) ? dsp::clampd (g * p.gainScale, -60.0, 60.0) : g;
    }

    void updateCoefficients (int b, const EngineParams& p) noexcept
    {
        auto& s = bands[(size_t) b];
        const double g = effectiveGain (b, p);
        if (std::abs (g - s.lastDesignedGain) < 0.01 && dsp::same (s.cur.freq, s.lastDesignedFreq) && dsp::same (s.cur.q, s.lastDesignedQ))
            return;
        auto spec = s.cur;
        spec.gainDb = g;
        dsp::designDigital (spec, sr, s.design);
        s.coefs.set (s.design);
        s.lastDesignedGain = g; s.lastDesignedFreq = s.cur.freq; s.lastDesignedQ = s.cur.q;
    }

    void updateDetector (int b) noexcept
    {
        auto& s = bands[(size_t) b];
        if (dsp::same (s.detFreq, s.cur.freq) && dsp::same (s.detQ, s.cur.q) && s.detShape == (int) s.cur.shape) return;
        dsp::designDetector (s.cur, sr, s.detDesign);
        s.detCoefs.set (s.detDesign);
        s.detFreq = s.cur.freq; s.detQ = s.cur.q; s.detShape = (int) s.cur.shape;
    }

    // ------------------------------------------------------------------ dynamics
    void prepareDetectorSources (int ch, const float* const* sc, int numSc, int n) noexcept
    {
        scAvailable = sc != nullptr && numSc > 0;
        auto* l = scratchIn[0].data();
        auto* r = scratchIn[1].data();
        // external side-chain (L/R), mono duplicated
        for (int i = 0; i < n; ++i)
        {
            const float a = scAvailable ? sc[0][i] : 0.0f;
            const float c = scAvailable ? sc[std::min (1, numSc - 1)][i] : 0.0f;
            l[i] = std::isfinite (a) ? a : 0.0;
            r[i] = std::isfinite (c) ? c : 0.0;
        }
        (void) ch;
    }

    /** Runs the detectors of the dynamic bands for samples [from, from + count) and refreshes their offsets. */
    void runDetectors (int from, int count, int ch, const EngineParams& p) noexcept
    {
        for (int b = 0; b < kNumBands; ++b)
        {
            auto& s = bands[(size_t) b];
            const auto& bp = p.bands[(size_t) b];
            if (! bp.used || ! bp.on || ! bp.dynamic)
            {
                if (! bp.dynamic) dyn[(size_t) b].reset();
                telemetryOffset[(size_t) b].store (0.0f, std::memory_order_relaxed);
                telemetryLevel[(size_t) b].store (-120.0f, std::memory_order_relaxed);
                continue;
            }
            updateDetector (b);
            const bool ext = bp.externalSidechain && scAvailable;
            const float* L = ext ? nullptr : dry[0].data();
            const float* R = ext ? nullptr : dry[(size_t) std::min (1, ch - 1)].data();
            const double* eL = scratchIn[0].data();
            const double* eR = scratchIn[1].data();
            for (int i = from; i < from + count; ++i)
            {
                const double l = ext ? eL[i] : (double) L[i];
                const double r = ext ? eR[i] : (double) R[i];
                double x = 0.0;
                switch (s.place)
                {
                    case Placement::left:  x = l; break;
                    case Placement::right: x = r; break;
                    case Placement::side:  x = 0.5 * (l - r); break;
                    case Placement::stereo:
                    case Placement::mid:
                    case Placement::numPlacements: x = 0.5 * (l + r); break;
                }
                for (int k = 0; k < s.detCoefs.n; ++k) x = s.detState[(size_t) k].process (s.detCoefs.s[(size_t) k], x);
                dyn[(size_t) b].process (x);
            }
            for (int k = 0; k < s.detCoefs.n; ++k) s.detState[(size_t) k].sanitise();
            telemetryOffset[(size_t) b].store ((float) dyn[(size_t) b].offsetDb(), std::memory_order_relaxed);
            telemetryLevel[(size_t) b].store ((float) dyn[(size_t) b].levelDb(), std::memory_order_relaxed);
        }
    }

    // ------------------------------------------------------------------ zero latency
    void processIir (float* const* io, int ch, int n, const EngineParams& p) noexcept
    {
        int pos = 0;
        while (pos < n)
        {
            const int len = std::min (kControl, n - pos);
            stepSmoothing (p, len);
            runDetectors (pos, len, ch, p);

            for (int b = 0; b < kNumBands; ++b)
            {
                auto& s = bands[(size_t) b];
                if (s.mix <= 0.0 && s.mixTarget <= 0.0) continue;
                updateCoefficients (b, p);
                runBand (s, io, ch, pos, len);
            }
            pos += len;
        }
        for (auto& s : bands) for (auto& path : s.state) for (auto& st : path) st.sanitise();
    }

    void runBand (BandState& s, float* const* io, int ch, int pos, int len) noexcept
    {
        const auto& c = s.coefs;
        const double mix = s.mix;
        auto filter = [&] (SvfStates& st, double x) noexcept
        {
            double y = x;
            for (int k = 0; k < c.n; ++k) y = st[(size_t) k].process (c.s[(size_t) k], y);
            return mix >= 1.0 ? y : x + (y - x) * mix;
        };

        float* L = io[0];
        float* R = ch > 1 ? io[1] : nullptr;
        Placement place = s.place;
        if (R == nullptr)   // mono: everything but Side acts on the one channel
        {
            if (place == Placement::side) return;
            for (int i = pos; i < pos + len; ++i) L[i] = (float) filter (s.state[0], L[i]);
            return;
        }
        switch (place)
        {
            case Placement::left:
                for (int i = pos; i < pos + len; ++i) L[i] = (float) filter (s.state[0], L[i]);
                break;
            case Placement::right:
                for (int i = pos; i < pos + len; ++i) R[i] = (float) filter (s.state[1], R[i]);
                break;
            case Placement::mid:
            case Placement::side:
                for (int i = pos; i < pos + len; ++i)
                {
                    double m = 0.5 * ((double) L[i] + R[i]), d = 0.5 * ((double) L[i] - R[i]);
                    if (place == Placement::mid) m = filter (s.state[0], m); else d = filter (s.state[1], d);
                    L[i] = (float) (m + d); R[i] = (float) (m - d);
                }
                break;
            case Placement::stereo:
            case Placement::numPlacements:
                for (int i = pos; i < pos + len; ++i)
                {
                    L[i] = (float) filter (s.state[0], L[i]);
                    R[i] = (float) filter (s.state[1], R[i]);
                }
                break;
        }
    }

    // ------------------------------------------------------------------ natural / linear phase
    void buildGridTables()
    {
        const int N = firKernelLength (procMode, sr);
        const int bins = N / 2 + 1;
        gridFreq.assign ((size_t) kGrid, 0.0);
        const double fLo = 1.0, fHi = 0.5 * sr;
        for (int g = 0; g < kGrid; ++g)
            gridFreq[(size_t) g] = fLo * std::pow (fHi / fLo, (double) g / (kGrid - 1));
        binIndex.assign ((size_t) bins, 0);
        binFrac.assign ((size_t) bins, 0.0f);
        const double logSpan = std::log (fHi / fLo);
        for (int k = 0; k < bins; ++k)
        {
            const double f = (double) k * sr / N;
            const double pos = f <= fLo ? 0.0 : std::log (f / fLo) / logSpan * (kGrid - 1);
            const int i0 = std::min (kGrid - 2, (int) pos);
            binIndex[(size_t) k] = i0;
            binFrac[(size_t) k] = (float) std::min (1.0, std::max (0.0, pos - i0));
        }
        bandGrid.assign ((size_t) kNumBands, std::vector<std::complex<double>> ((size_t) kGrid, { 1.0, 0.0 }));
        matLL.assign ((size_t) kGrid, {}); matLR.assign ((size_t) kGrid, {}); matRL.assign ((size_t) kGrid, {}); matRR.assign ((size_t) kGrid, {});
        for (auto& b : bands) b.gridValid = false;
        targetDirty = true;
    }

    void processFir (float* const* io, int ch, int n, const EngineParams& p) noexcept
    {
        // control: smoothing and dynamics at the same rate as the IIR path, target commits rate-limited
        int pos = 0;
        while (pos < n)
        {
            const int len = std::min (kControl, n - pos);
            stepSmoothing (p, len);
            runDetectors (pos, len, ch, p);
            pos += len;
        }
        firCountdown -= n;
        const bool due = firCountdown <= 0;
        if (refreshGrid (p, due) && (due || firstBlock))
        {
            commitFirTarget (p);
            firCountdown = std::max (512, (int) (0.021 * sr));   // at most every ~21 ms
        }
        fir->process (io, ch, n);
    }

    /** Re-evaluates the cached responses of bands that changed. Returns true when the target changed. */
    bool refreshGrid (const EngineParams& p, bool allowDynamic) noexcept
    {
        bool changed = targetDirty;
        const bool natural = procMode == ProcMode::natural;
        for (int b = 0; b < kNumBands; ++b)
        {
            auto& s = bands[(size_t) b];
            const bool contributes = s.mix > 0.0 || s.mixTarget > 0.0;
            if (! contributes) { if (s.gridValid) { s.gridValid = false; changed = true; } continue; }
            auto spec = s.cur;
            spec.gainDb = effectiveGain (b, p);
            const bool isDyn = p.bands[(size_t) b].dynamic;
            const bool same = s.gridValid && spec.shape == s.gridSpec.shape && spec.slope == s.gridSpec.slope
                              && dsp::same (spec.freq, s.gridSpec.freq) && dsp::same (spec.q, s.gridSpec.q)
                              && std::abs (spec.gainDb - s.gridSpec.gainDb) < (isDyn ? 0.1 : 1.0e-6);
            if (same) continue;
            if (isDyn && s.gridValid && ! allowDynamic && dsp::same (spec.freq, s.gridSpec.freq)) continue;   // dynamics wait for the next commit slot
            auto& grid = bandGrid[(size_t) b];
            for (int g = 0; g < kGrid; ++g)
                grid[(size_t) g] = natural ? dsp::analogResponse (spec, gridFreq[(size_t) g])
                                           : std::complex<double> (dsp::linearPhaseMagnitude (spec, gridFreq[(size_t) g]), 0.0);
            s.gridSpec = spec;
            s.gridValid = true;
            changed = true;
        }
        targetDirty = targetDirty || changed;
        return targetDirty;
    }

    void commitFirTarget (const EngineParams&) noexcept
    {
        targetDirty = false;
        bool diagonal = true, identical = true;
        for (int g = 0; g < kGrid; ++g)
        {
            matLL[(size_t) g] = 1.0; matLR[(size_t) g] = 0.0; matRL[(size_t) g] = 0.0; matRR[(size_t) g] = 1.0;
        }
        for (int b = 0; b < kNumBands; ++b)
        {
            const auto& s = bands[(size_t) b];
            if (! s.gridValid) continue;
            const double mix = s.mix;
            const auto& grid = bandGrid[(size_t) b];
            Placement place = s.place;
            if (numCh == 1 && place != Placement::side) place = Placement::stereo;
            if (numCh == 1 && place == Placement::side) continue;
            if (place == Placement::mid || place == Placement::side) diagonal = false;
            if (place != Placement::stereo) identical = false;
            for (int g = 0; g < kGrid; ++g)
            {
                const std::complex<double> h = 1.0 + (grid[(size_t) g] - 1.0) * mix;
                // P (band) applied after the matrix so far: M <- P * M
                std::complex<double> p11 = 1.0, p12 = 0.0, p21 = 0.0, p22 = 1.0;
                switch (place)
                {
                    case Placement::stereo: case Placement::numPlacements: p11 = h; p22 = h; break;
                    case Placement::left:  p11 = h; break;
                    case Placement::right: p22 = h; break;
                    case Placement::mid:   p11 = p22 = 0.5 * (h + 1.0); p12 = p21 = 0.5 * (h - 1.0); break;
                    case Placement::side:  p11 = p22 = 0.5 * (1.0 + h); p12 = p21 = 0.5 * (1.0 - h); break;
                }
                const auto m11 = matLL[(size_t) g], m12 = matLR[(size_t) g], m21 = matRL[(size_t) g], m22 = matRR[(size_t) g];
                matLL[(size_t) g] = p11 * m11 + p12 * m21;
                matLR[(size_t) g] = p11 * m12 + p12 * m22;
                matRL[(size_t) g] = p21 * m11 + p22 * m21;
                matRR[(size_t) g] = p21 * m12 + p22 * m22;
            }
        }

        auto& t = fir->editTarget();
        t.diagonal = diagonal;
        t.identicalLR = identical;
        const int bins = (int) binIndex.size();
        const bool natural = procMode == ProcMode::natural;
        auto interp = [&] (const std::vector<std::complex<double>>& m, std::vector<std::complex<double>>& out)
        {
            for (int k = 0; k < bins && k < (int) out.size(); ++k)
            {
                const int i0 = binIndex[(size_t) k];
                const double fr = binFrac[(size_t) k];
                const auto a = m[(size_t) i0], b = m[(size_t) i0 + 1];
                if (! natural)
                    out[(size_t) k] = std::complex<double> (a.real() + (b.real() - a.real()) * fr, 0.0);
                else
                {
                    // magnitude and phase separately (phase along the shorter arc), so steep phase turns stay round
                    const double ma = std::abs (a), mb = std::abs (b);
                    double pa = std::arg (a), pb = std::arg (b);
                    double dp = pb - pa;
                    while (dp > dsp::kPi) dp -= dsp::kTwoPi;
                    while (dp < -dsp::kPi) dp += dsp::kTwoPi;
                    out[(size_t) k] = std::polar (ma + (mb - ma) * fr, pa + dp * fr);
                }
            }
        };
        interp (matLL, t.ll);
        if (! identical) interp (matRR, t.rr);
        if (! diagonal) { interp (matLR, t.lr); interp (matRL, t.rl); }
        fir->commitTarget();
    }

    // ------------------------------------------------------------------ output stage
    void writeDelay (int ch, int n) noexcept
    {
        for (int c = 0; c < ch; ++c)
        {
            auto& line = delayLine[(size_t) c];
            int w = delayWrite;
            for (int i = 0; i < n; ++i) { line[(size_t) w] = dry[(size_t) c][(size_t) i]; if (++w == delayLen) w = 0; }
        }
        delayWrite = (delayWrite + n) % delayLen;
    }

    /** The dry signal delayed by the engine latency, for sample i of the current block. */
    float alignedDry (int c, int i, int n) const noexcept
    {
        int r = delayWrite - n + i - latency;
        while (r < 0) r += delayLen;
        return delayLine[(size_t) c][(size_t) (r % delayLen)];
    }

    void finish (float* const* io, int ch, int n, const EngineParams& p) noexcept
    {
        // auto gain (static curve), smoothed; computed when the curve may have changed, at most every ~10 ms
        if (p.autoGain)
        {
            agCountdown -= n;
            if (agCountdown <= 0 || firstBlock)
            {
                agTarget = autoGainCompensation (p, sr);
                agCountdown = (int) (0.010 * sr);
            }
        }
        else agTarget = 0.0;

        // solo: the soloed band's audition filter on the aligned dry
        const int solo = p.soloBand >= 0 && p.soloBand < kNumBands && p.bands[(size_t) p.soloBand].used ? p.soloBand : -1;
        if (solo != soloDesigned || (solo >= 0 && ! dsp::same (bands[(size_t) solo].cur.freq, soloFreq)) || (solo >= 0 && ! dsp::same (bands[(size_t) solo].cur.q, soloQ)))
        {
            if (solo >= 0)
            {
                dsp::designAudition (bands[(size_t) solo].cur, sr, soloDesign);
                soloCoefs.set (soloDesign);
                soloFreq = bands[(size_t) solo].cur.freq; soloQ = bands[(size_t) solo].cur.q;
            }
            if (solo != soloDesigned) for (auto& st : soloState) for (auto& s : st) s.reset();
            soloDesigned = solo;
        }

        const double outTarget = dsp::dbToGain (p.outGainDb + agTarget) * (p.polarity ? -1.0 : 1.0);
        const double pan = dsp::clampd (p.outPan, -1.0, 1.0);
        const double panL = pan > 0.0 ? 1.0 - pan : 1.0, panR = pan < 0.0 ? 1.0 + pan : 1.0;
        const double gStep = 1.0 - std::exp (-1.0 / (0.020 * sr));
        const double fadeStep = 1.0 / (0.020 * sr);
        const double soloTarget = solo >= 0 ? 1.0 : 0.0, deltaTarget = p.delta ? 1.0 : 0.0, bypassTarget = p.bypass ? 1.0 : 0.0;
        if (firstBlock) { outGain = outTarget; gainL = panL; gainR = panR; soloMix = soloTarget; deltaMix = deltaTarget; bypassMix = bypassTarget; agShown = agTarget; }

        for (int i = 0; i < n; ++i)
        {
            outGain += (outTarget - outGain) * gStep;
            gainL += (panL - gainL) * gStep;
            gainR += (panR - gainR) * gStep;
            soloMix = step (soloMix, soloTarget, fadeStep);
            deltaMix = step (deltaMix, deltaTarget, fadeStep);
            bypassMix = step (bypassMix, bypassTarget, fadeStep);
            for (int c = 0; c < ch; ++c)
            {
                const double d = alignedDry (c, i, n);
                double y = io[c][i];
                if (soloMix > 0.0 && soloDesigned >= 0)
                {
                    double a = d;
                    for (int k = 0; k < soloCoefs.n; ++k) a = soloState[(size_t) c][(size_t) k].process (soloCoefs.s[(size_t) k], a);
                    y = y + (a - y) * soloMix;
                }
                y = y + ((y - d) - y) * deltaMix;           // delta: what the EQ adds or removes
                y *= outGain * (c == 0 ? gainL : gainR);
                y = y + (d - y) * bypassMix;                // bypass: the aligned dry, untouched
                io[c][i] = std::isfinite (y) ? (float) y : 0.0f;
            }
        }
        for (auto& st : soloState) for (auto& s : st) s.sanitise();
        agShown = agTarget;
        autoGainShown.store ((float) agShown, std::memory_order_relaxed);
    }

    static double step (double v, double target, double d) noexcept
    {
        return v < target ? std::min (target, v + d) : std::max (target, v - d);
    }

    // ------------------------------------------------------------------ state
    double sr = 48000.0;
    int maxBlockSize = 512, numCh = 2;
    ProcMode procMode = ProcMode::zeroLatency;
    int latency = 0;
    bool firstBlock = true, targetDirty = true, scAvailable = false;
    int controlCountdown = 0, firCountdown = 0, agCountdown = 0;

    std::array<BandState, kNumBands> bands {};
    std::array<dsp::DynamicBand, kNumBands> dyn {};
    std::array<std::atomic<float>, kNumBands> telemetryOffset {}, telemetryLevel {};
    std::atomic<float> autoGainShown { 0.0f };

    std::vector<std::vector<float>> dry, soloBuf;
    std::vector<std::vector<double>> scratchIn;
    std::vector<std::vector<float>> delayLine;
    int delayLen = 1, delayWrite = 0;

    std::unique_ptr<dsp::FirEngine> fir;
    std::vector<double> gridFreq;
    std::vector<int> binIndex;
    std::vector<float> binFrac;
    std::vector<std::vector<std::complex<double>>> bandGrid;
    std::vector<std::complex<double>> matLL, matLR, matRL, matRR;

    dsp::SectionList soloDesign;
    SvfList soloCoefs;
    std::array<SvfStates, 2> soloState {};
    int soloDesigned = -1;
    double soloFreq = -1.0, soloQ = -1.0;

    double outGain = 1.0, gainL = 1.0, gainR = 1.0, soloMix = 0.0, deltaMix = 0.0, bypassMix = 0.0;
    double agTarget = 0.0, agShown = 0.0;
};
} // namespace vernier
