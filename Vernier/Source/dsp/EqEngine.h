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
#include <chrono>
#include <cstdint>
#include <memory>
#include <thread>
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

/** Kernel length of a FIR mode at a sample rate (power of two; scales with the rate so the resolution in Hz holds,
    up to kMaxFirKernel). */
constexpr int kMaxFirKernel = 65536;   // FirEngine's longest kernel
inline int firKernelLength (ProcMode m, double sampleRate) noexcept
{
    int base = 0;
    switch (m)
    {
        case ProcMode::linearLow:      base = 2048;  break;
        case ProcMode::linearMedium:   base = 4096;  break;
        case ProcMode::linearHigh:     base = 8192;  break;
        case ProcMode::linearVeryHigh: base = 16384; break;
        case ProcMode::linearMax:      base = 32768; break;
        // Natural's latency is a fixed pre-delay, so its length costs CPU and design time, not latency. It sets how
        // long a resonance may ring (and the bin spacing): 16384 at 48 kHz brings a +12 dB 30 Hz Q 4 bell within
        // 0.35 dB (8192: 1 dB short). 32768 would be exact, but one kernel then takes 32 ms to design, longer than
        // the 21 ms between target commits, so dynamics and moving bands would update the sound less often (16384:
        // 11 ms for one kernel, 16 ms for two), and with dynamics acting it costs a third more CPU (measured, 8
        // bells + 2 dynamic: 4.5 / 6.1 % of a core at 48 kHz, 7.4 / 10.3 % at 96 kHz).
        case ProcMode::natural:        base = 16384; break;
        case ProcMode::zeroLatency:
        case ProcMode::numModes:       return 0;
    }
    const double scale = std::max (0.5, sampleRate / 48000.0);
    int len = base;
    while ((double) len < (double) base * scale * 0.999) len *= 2;
    // above the longest kernel a mode keeps that length (Linear Maximum at 176.4 kHz and up has Very High's
    // resolution) instead of asking for one FirEngine would quietly cut down
    return std::min (len, kMaxFirKernel);
}

/** Runs the numerically refined band designs (dsp::designDigital with refinement: up to a few milliseconds each)
    off the audio thread. One job slot per band, handed over without locks: the audio thread fills a free slot and
    marks it queued, the worker designs it and marks it done, the audio thread takes the result and frees it. */
class RefineWorker
{
public:
    enum : int { kFree = 0, kQueued = 1, kDone = 2 };
    struct Job
    {
        std::atomic<int> state { kFree };
        uint32_t ticket = 0;                    // which request of its band this is (a newer one makes it stale)
        int64_t due = 0;                        // the sample it is switched in at (the worker takes the earliest)
        dsp::BandSpec spec;
        double sampleRate = 48000.0;
        dsp::SectionList result;
    };

    ~RefineWorker() { stop(); }

    void start()
    {
        if (thread.joinable()) return;
        quit.store (false);
        thread = std::thread ([this] { run(); });
    }

    void stop()
    {
        quit.store (true);
        if (thread.joinable()) thread.join();
        for (auto& j : jobs) j.state.store (kFree);
        for (auto& t : latest) t.store (0);
    }

    bool running() const noexcept { return thread.joinable(); }

    std::array<Job, kNumBands> jobs;
    std::array<std::atomic<uint32_t>, kNumBands> latest {};   // each band's current ticket (the audio thread's)

private:
    void run()
    {
        // polls (the audio thread never signals: no syscall on its side). 2 ms while bands are being edited,
        // 20 ms once nothing has been asked for a while (many idle instances cost next to nothing). Jobs go
        // earliest-due first; one its band has moved on from is handed back undone.
        int idle = 0;
        while (! quit.load (std::memory_order_relaxed))
        {
            Job* next = nullptr;
            size_t band = 0;
            for (size_t b = 0; b < jobs.size(); ++b)
                if (jobs[b].state.load (std::memory_order_acquire) == kQueued && (next == nullptr || jobs[b].due < next->due))
                {
                    next = &jobs[b];
                    band = b;
                }
            if (next == nullptr)
            {
                idle = std::min (idle + 1, 1000);
                std::this_thread::sleep_for (std::chrono::milliseconds (idle < 250 ? 2 : 20));
                continue;
            }
            idle = 0;
            if (latest[band].load (std::memory_order_relaxed) == next->ticket)
                dsp::designDigital (next->spec, next->sampleRate, next->result, true);
            next->state.store (kDone, std::memory_order_release);
        }
    }

    std::thread thread;
    std::atomic<bool> quit { false };
};

class EqEngine
{
public:
    static constexpr int kControl = 32;          // samples between coefficient / dynamics updates
    static constexpr int kHistory = 4096;        // per band and path: recent filter input, to pre-roll a new design
    static constexpr int kCrossfade = 64;        // samples to cross-fade from one band design to the next
    static constexpr int kMaxPreRoll = 1024;     // the longest pre-roll (the decay of the new design's slowest pole)
    static constexpr int kGrid = 2048;           // log-frequency grid for the FIR target

    void prepare (double sampleRate, int maxBlock, int numChannels, ProcMode m)
    {
        sr = sampleRate > 0.0 ? sampleRate : 48000.0;
        maxBlockSize = std::max (1, maxBlock);
        numCh = std::max (1, std::min (2, numChannels));
        procMode = m;

        dry.assign ((size_t) numCh, std::vector<float> ((size_t) maxBlockSize, 0.0f));
        history.assign ((size_t) kNumBands * 2 * kHistory, 0.0f);
        scratchIn.assign ((size_t) 2, std::vector<double> ((size_t) maxBlockSize, 0.0));

        // at least two host blocks, so the worker always gets a whole block period, whatever the block size
        refineDelay = (int) std::ceil (std::max (kRefineDelaySeconds * sr, 2.0 * maxBlockSize + kControl) / kControl) * kControl;
        refineSpacing = (int) std::ceil (kRefineSlotSeconds * sr / kControl) * kControl;
        worker.stop();   // no job in flight may carry the old rate
        for (auto& b : bands) b = BandState {};
        agInputs = AutoGainInputs {};   // evaluated at the old rate
        for (auto& d : dyn) { d.prepare (sr); d.reset(); }
        if (! synchronousRefine) worker.start();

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

    /** Where refined designs are made. Either way a band switches to its refined design at the same sample (a
        fixed delay after its parameters came to rest), so the output never depends on thread timing.
        Real time (the default): a worker thread makes them during that delay; should it fall behind, the audio
        thread makes the design itself when it is due. Offline (synchronous): always made in place when due, no
        thread. Call from the message thread (e.g. before prepare). */
    void setSynchronousRefine (bool shouldBeSynchronous)
    {
        if (shouldBeSynchronous == synchronousRefine) return;
        synchronousRefine = shouldBeSynchronous;
        if (synchronousRefine) worker.stop();
        else if (! dry.empty()) worker.start();   // prepared: start now (else prepare starts it)
        for (auto& b : bands) b.jobPending = false;
    }
    bool isSynchronousRefine() const noexcept { return synchronousRefine; }

    /** Bands running a refined design now (tests; call between blocks, on the thread that processes). */
    int refinedBandCount() const noexcept
    {
        int n = 0;
        for (const auto& b : bands) n += (b.mix > 0.0 && b.design.refined) ? 1 : 0;
        return n;
    }

    ProcMode mode() const noexcept { return procMode; }
    int latencySamples() const noexcept { return latency; }
    double sampleRate() const noexcept { return sr; }
    bool isFir() const noexcept { return procMode != ProcMode::zeroLatency; }

    void reset() noexcept
    {
        for (auto& b : bands)
        {
            resetBand (b);
            for (auto& st : b.detState) st.reset();
            b.initialised = false;
            b.mix = b.mixTarget = 0.0;
        }
        for (auto& st : soloState) for (auto& s : st) s.reset();
        soloDesigned = -1;
        for (auto& d : dyn) d.reset();
        for (auto& line : delayLine) std::fill (line.begin(), line.end(), 0.0f);
        delayWrite = 0;
        if (fir) fir->reset();
        firstBlock = true;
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
        combined curve over 20 Hz - 20 kHz with equal weight per octave (pink-noise programme), clamped to
        +-kMaxAutoGainDb. Only the tonal bands count (bell, shelves, tilts): a cut, notch or band pass removes
        content on purpose, and compensating it would turn the rest up (a steep band pass would ask for +100 dB). */
    static constexpr double kMaxAutoGainDb = 24.0;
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
                if (! bp.used || ! bp.on || ! dsp::usesGain (bp.spec.shape)) continue;
                auto spec = bp.spec;
                spec.gainDb *= p.gainScale;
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
        return dsp::clampd (-10.0 * std::log10 (std::max (avg, 1.0e-12)), -kMaxAutoGainDb, kMaxAutoGainDb);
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
        double committedMix = -1.0;       // the mix the FIR target was last built with (fades are committed too)
        dsp::BandSpec pendingSpec;
        Placement pendingPlace = Placement::stereo;
        dsp::SectionList design;                // the designed cascade (biquads)
        SvfList coefs;                          // ... as run
        std::array<SvfStates, 2> state {};      // two signal paths (L/R or M/S)
        // switching designs: the previous cascade keeps running (with its own state) while the new one, pre-rolled
        // over the band's recent input, fades in over kCrossfade samples
        SvfList coefsOld;
        std::array<SvfStates, 2> stateOld {};
        int crossfade = 0;                      // samples left (0: no cross-fade)
        int historyValid = 0;                   // samples of this band's input in `history` (per path)
        dsp::SectionList detDesign;
        SvfList detCoefs;
        SvfStates detState {};
        double detFreq = -1.0, detQ = -1.0; int detShape = -1;
        bool dynamic = false;                   // the dynamic offset is added to the gain (see runDetectors)
        double lastDesignedGain = 1.0e9, lastDesignedFreq = -1.0, lastDesignedQ = -1.0;
        dsp::BandSpec designSpec;               // what `design` was designed for (gain = effective gain)
        int still = 0;                          // control steps since the design inputs last changed
        bool refineTried = false;               // a refined design for designSpec was made (kept or not)
        bool jobPending = false;                // the worker's slot holds a job of this band (any ticket)
        uint32_t ticket = 0;                    // the current refinement request
        int64_t refineDue = -1;                 // sample at which the requested refined design goes in (-1: none)
        // FIR target cache
        bool gridValid = false;
        dsp::BandSpec gridSpec;
    };

    /** What autoGainCompensation reads, as last evaluated (only the tonal bands count). */
    struct AutoGainInputs
    {
        struct Band { bool tonal = false; dsp::BandSpec spec; Placement place = Placement::stereo; };
        std::array<Band, kNumBands> bands {};
        double gainScale = 0.0;
        bool valid = false;

        /** Takes p's inputs; true when they differ from the ones held (or none were). */
        bool take (const EngineParams& p) noexcept
        {
            bool changed = ! valid || ! dsp::same (gainScale, p.gainScale);
            valid = true;
            gainScale = p.gainScale;
            for (int b = 0; b < kNumBands; ++b)
            {
                const auto& bp = p.bands[(size_t) b];
                auto& h = bands[(size_t) b];
                const bool tonal = bp.used && bp.on && dsp::usesGain (bp.spec.shape);
                if (tonal != h.tonal) changed = true;
                else if (tonal)
                    changed = changed || bp.spec.shape != h.spec.shape || bp.spec.slope != h.spec.slope || bp.place != h.place
                              || ! dsp::same (bp.spec.freq, h.spec.freq) || ! dsp::same (bp.spec.gainDb, h.spec.gainDb)
                              || ! dsp::same (bp.spec.q, h.spec.q);
                h.tonal = tonal;
                h.spec = bp.spec;
                h.place = bp.place;
            }
            return changed;
        }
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
                    // coming in from silence: start from the target, no glide, detector afresh
                    s.cur = target; s.place = bp.place; resetBand (s); s.lastDesignedGain = 1.0e9;
                    dyn[(size_t) b].reset(); for (auto& st : s.detState) st.reset();
                }
                targetDirty = true;
            }
            if (discrete && active)
            {
                if (s.mix <= 0.0) { s.cur = target; s.place = bp.place; resetBand (s); s.lastDesignedGain = 1.0e9; s.mixTarget = 1.0; }
                else { s.pendingSwitch = true; s.pendingSpec = target; s.pendingPlace = bp.place; s.mixTarget = 0.0; }
                targetDirty = true;
            }
            else if (! discrete && s.pendingSwitch)
            {
                // the discrete parameters went back to what is running before the fade-out finished: cancel
                // the switch and fade back in (else the band would stay faded out for good)
                s.pendingSwitch = false;
                s.mixTarget = s.active ? 1.0 : 0.0;
            }
            if (! discrete)
            {
                // continuous parameters glide (see stepSmoothing); remember the target
                s.pendingSpec = target;
            }
            // with its dynamics switched off a band's detector has no range, so an offset left over returns to 0
            // (see runDetectors)
            auto ds = bp.dyn;
            if (! bp.dynamic) ds.rangeDb = 0.0;
            dyn[(size_t) b].setSettings (ds);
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
        for (auto& path : s.stateOld) for (auto& st : path) st.reset();
        s.crossfade = 0;
        s.historyValid = 0;
    }

    /** One control step (kControl samples): glide continuous parameters, advance band fades, apply pending switches. */
    void stepSmoothing (const EngineParams& p, int samples) noexcept
    {
        const double a = 1.0 - std::exp (-(double) samples / (0.020 * sr));   // ~20 ms glide
        const double fade = (double) samples / (0.010 * sr);                   // 10 ms fades
        // gain scale glides like the band gains it scales (a jump would snap every band's gain at once, even
        // the gain of a band that is fading out)
        if (firstBlock) gainScaleCur = p.gainScale;
        gainScaleCur += (p.gainScale - gainScaleCur) * a;
        if (std::abs (p.gainScale - gainScaleCur) < 1.0e-6) gainScaleCur = p.gainScale;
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

    /** The gain band b is designed with: its running gain plus the dynamic offset, times the gain scale. The
        designs top out at +-dsp::kMaxGainDb, so that is where a gain scale above 100 % or a dynamic range on top of
        the gain ends. 0 for the shapes that have no gain (cuts, notch, band pass). */
    double effectiveGain (int b) const noexcept
    {
        const auto& s = bands[(size_t) b];
        if (! dsp::usesGain (s.cur.shape)) return 0.0;
        // a static band's offset is 0, except while one whose dynamics were switched off returns (runDetectors)
        const double g = s.cur.gainDb + dyn[(size_t) b].offsetDb();
        return dsp::clampd (g * gainScaleCur, -dsp::kMaxGainDb, dsp::kMaxGainDb);
    }

    /** Keeps band b's filter on its running parameters. While they move, the band runs the closed-form matched
        design: continuous in the parameters and microseconds to make, so the coefficients simply follow (the
        state-variable sections stay clean under modulation). Once they have been still for kSettleSteps control
        steps, the numerically refined design (closer to the analog prototype near Nyquist, but up to milliseconds
        to make) is requested, and it goes in exactly refineDelay samples later: made meanwhile by the worker
        thread, or in place if the worker has not delivered it by then (offline: always in place). A fixed switch
        sample keeps the output independent of thread timing. Bands that settle together are given switch
        samples refineSpacing apart (a design's worst cost in real time), so the worker, taking them earliest
        first, keeps ahead of them and the audio thread does not make a pile of them in one block. The delay is
        at least two host blocks, so the worker always has a whole block period. A refined design is not continuous with its
        neighbours, so switching to or from one is a cross-fade from the running cascade to the new one, whose
        state is first rebuilt by running it over the band's recent input (pre-roll): two settled filters, mixed.
        While a cross-fade runs the next redesign waits (one switch per kCrossfade). */
    static constexpr int kSettleSteps = 4;
    static constexpr double kRefineDelaySeconds = 0.05;
    static constexpr double kRefineSlotSeconds = 0.006;   // above the costliest refined design (steep, near Nyquist)

    void updateCoefficients (int b, int pos, int numPaths) noexcept
    {
        auto& s = bands[(size_t) b];
        if (s.crossfade > 0) return;
        const double g = effectiveGain (b);
        if (std::abs (g - s.lastDesignedGain) < 0.01 && dsp::same (s.cur.freq, s.lastDesignedFreq) && dsp::same (s.cur.q, s.lastDesignedQ))
        {
            pollRefinement (b, pos, numPaths);
            return;
        }
        auto spec = s.cur;
        spec.gainDb = g;
        const bool first = s.lastDesignedGain > 1.0e8;
        s.lastDesignedGain = g; s.lastDesignedFreq = s.cur.freq; s.lastDesignedQ = s.cur.q;
        s.designSpec = spec;
        s.still = 0;
        s.refineTried = false;
        s.refineDue = -1;
        ++s.ticket;                // a job still in flight is for older inputs: dropped when it returns
        worker.latest[(size_t) b].store (s.ticket, std::memory_order_relaxed);
        dsp::SectionList d;
        dsp::designDigital (spec, sr, d, false);
        switchDesign (b, d, first, pos, numPaths);
    }

    /** The band's inputs are unchanged: request the refined design once they have settled, hand it to the worker
        when its slot is free, and put it in when it is due. */
    void pollRefinement (int b, int pos, int numPaths) noexcept
    {
        auto& s = bands[(size_t) b];
        auto& job = worker.jobs[(size_t) b];
        const auto now = (int64_t) (historyBase + (uint64_t) pos);

        // a finished job of an older request frees the slot
        if (s.jobPending && job.ticket != s.ticket && job.state.load (std::memory_order_acquire) == RefineWorker::kDone)
        {
            job.state.store (RefineWorker::kFree, std::memory_order_release);
            s.jobPending = false;
        }

        if (s.refineDue < 0)
        {
            if (s.refineTried || ++s.still < kSettleSteps) return;
            // after every switch already scheduled, one slot apart (deterministic: audio-thread state only)
            int64_t due = now + (int64_t) refineDelay;
            for (const auto& o : bands)
                if (o.refineDue >= 0) due = std::max (due, o.refineDue + (int64_t) refineSpacing);
            s.refineDue = due;
        }

        // hand the request to the worker as soon as its slot is free (real time only)
        if (! s.jobPending && ! synchronousRefine && worker.running()
            && job.state.load (std::memory_order_acquire) == RefineWorker::kFree)
        {
            job.ticket = s.ticket;
            job.due = s.refineDue;
            job.spec = s.designSpec;
            job.sampleRate = sr;
            job.state.store (RefineWorker::kQueued, std::memory_order_release);
            s.jobPending = true;
        }

        if (now < s.refineDue) return;

        // due: the worker's design if it is ready, else made here (identical either way: deterministic design)
        s.refineDue = -1;
        s.refineTried = true;
        if (s.jobPending && job.ticket == s.ticket && job.state.load (std::memory_order_acquire) == RefineWorker::kDone)
        {
            job.state.store (RefineWorker::kFree, std::memory_order_release);
            s.jobPending = false;
            if (job.result.refined) switchDesign (b, job.result, false, pos, numPaths);
            return;
        }
        if (s.jobPending && job.ticket == s.ticket)
        {
            ++s.ticket;   // the worker's late copy is dropped when it returns (or skipped if not started)
            worker.latest[(size_t) b].store (s.ticket, std::memory_order_relaxed);
        }
        dsp::SectionList d;
        dsp::designDigital (s.designSpec, sr, d, true);
        if (d.refined) switchDesign (b, d, false, pos, numPaths);
    }

    /** Puts design d in place: a plain coefficient update when both designs are closed-form (or nothing has run
        yet), else a pre-rolled cross-fade. */
    void switchDesign (int b, const dsp::SectionList& d, bool first, int pos, int numPaths) noexcept
    {
        auto& s = bands[(size_t) b];
        const bool wasRefined = s.design.refined;
        s.design = d;
        if (first || (! wasRefined && ! d.refined) || s.historyValid < kControl || numPaths == 0)
        {
            s.coefs.set (s.design);
            return;
        }
        s.coefsOld = s.coefs;
        s.stateOld = s.state;
        s.coefs.set (s.design);
        const int len = std::min ({ s.historyValid, kMaxPreRoll, preRollLength (s.design) });
        for (int path = 0; path < 2; ++path)
        {
            if (! pathUsed (s.place, path, numPaths)) continue;
            auto& st = s.state[(size_t) path];
            for (auto& x : st) x.reset();
            const float* h = history.data() + ((size_t) b * 2 + (size_t) path) * kHistory;
            for (int j = len; j >= 1; --j)
            {
                double x = h[(size_t) ((historyBase + (uint64_t) pos - (uint64_t) j) & (kHistory - 1))];
                for (int k = 0; k < s.coefs.n; ++k) x = st[(size_t) k].process (s.coefs.s[(size_t) k], x);
            }
        }
        s.crossfade = kCrossfade;
    }

    /** Samples for the slowest pole of a design to decay by ~60 dB (7 time constants), at least kControl. */
    static int preRollLength (const dsp::SectionList& d) noexcept
    {
        double rMax = 0.0;
        for (int k = 0; k < d.n; ++k)
        {
            const auto& q = d.s[(size_t) k];
            const double disc = q.a1 * q.a1 - 4.0 * q.a2;
            double r = 0.0;
            if (disc < 0.0) r = std::sqrt (std::max (0.0, q.a2));
            else { const double sq = std::sqrt (disc); r = std::max (std::abs (-q.a1 + sq), std::abs (-q.a1 - sq)) * 0.5; }
            rMax = std::max (rMax, r);
        }
        if (! (rMax < 1.0)) return kMaxPreRoll;
        if (rMax <= 0.0) return kControl;
        const double tau = -1.0 / std::log (rMax);
        return (int) std::min ((double) kMaxPreRoll, std::max ((double) kControl, std::ceil (7.0 * tau)));
    }

    /** Whether the band filters signal path 0 (L / mid / mono) or 1 (R / side) for this placement. */
    static bool pathUsed (Placement place, int path, int numPaths) noexcept
    {
        if (numPaths < 2) return path == 0 && place != Placement::side;
        switch (place)
        {
            case Placement::left: case Placement::mid: return path == 0;
            case Placement::right: case Placement::side: return path == 1;
            case Placement::stereo: case Placement::numPlacements: break;
        }
        return true;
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
            // dynamics move the gain, so a shape without one (cut, notch, band pass) is static whatever its
            // switch says: no detector, no offset to report. The running shape decides: a band fading out of a
            // shape change keeps the dynamics it had until it is silent.
            const bool dynamic = bp.dynamic && dsp::usesGain (s.cur.shape);
            s.dynamic = dynamic;
            // switched off while acting (and audible): the detector runs on with no range (applyBandChanges), so
            // the offset returns to 0 at the band's release, within the range glide (kRangeGlideSeconds), instead
            // of snapping there. Switched back on meanwhile, the dynamics carry on from that offset: an offset
            // folded into the running gain would add to the fresh one and go past the range.
            const bool returning = ! dynamic && s.mix > 0.0 && std::abs (dyn[(size_t) b].offsetDb()) > 0.0;
            if (! bp.used || ! bp.on || ! (dynamic || returning))
            {
                // a static band has no offset; a band that is out (faded to silence) starts its detector afresh
                // when it comes back, instead of from whatever offset it held under its old settings
                if (! (dynamic || returning) || s.mix <= 0.0) { dyn[(size_t) b].reset(); for (auto& st : s.detState) st.reset(); }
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
            telemetryLevel[(size_t) b].store (dynamic ? (float) dyn[(size_t) b].levelDb() : -120.0f, std::memory_order_relaxed);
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
                updateCoefficients (b, pos, ch > 1 ? 2 : 1);
                runBand (b, s, io, ch, pos, len);
            }
            pos += len;
        }
        historyBase += (uint64_t) n;
        for (auto& s : bands)
        {
            for (auto& path : s.state) for (auto& st : path) st.sanitise();
            if (s.crossfade > 0) for (auto& path : s.stateOld) for (auto& st : path) st.sanitise();
        }
    }

    void runBand (int b, BandState& s, float* const* io, int ch, int pos, int len) noexcept
    {
        const auto& c = s.coefs;
        const auto& co = s.coefsOld;
        const double mix = s.mix;
        const int fadeStart = s.crossfade;
        float* hist0 = history.data() + (size_t) b * 2 * kHistory;
        float* hist1 = hist0 + kHistory;
        // i: sample index in the block; path: 0 / 1
        auto filter = [&] (int path, int i, double x) noexcept
        {
            (path == 0 ? hist0 : hist1)[(size_t) ((historyBase + (uint64_t) i) & (kHistory - 1))] = (float) x;
            auto& st = s.state[(size_t) path];
            double y = x;
            for (int k = 0; k < c.n; ++k) y = st[(size_t) k].process (c.s[(size_t) k], y);
            const int left = fadeStart - (i - pos);
            if (left > 0)
            {
                auto& so = s.stateOld[(size_t) path];
                double yo = x;
                for (int k = 0; k < co.n; ++k) yo = so[(size_t) k].process (co.s[(size_t) k], yo);
                const double w = 1.0 - (double) left / kCrossfade;   // weight of the new design
                y = yo + (y - yo) * w;
            }
            return mix >= 1.0 ? y : x + (y - x) * mix;
        };
        s.crossfade = std::max (0, s.crossfade - len);
        s.historyValid = std::min (kHistory, s.historyValid + len);

        float* L = io[0];
        float* R = ch > 1 ? io[1] : nullptr;
        Placement place = s.place;
        if (R == nullptr)   // mono: everything but Side acts on the one channel
        {
            if (place == Placement::side) return;
            for (int i = pos; i < pos + len; ++i) L[i] = (float) filter (0, i, L[i]);
            return;
        }
        switch (place)
        {
            case Placement::left:
                for (int i = pos; i < pos + len; ++i) L[i] = (float) filter (0, i, L[i]);
                break;
            case Placement::right:
                for (int i = pos; i < pos + len; ++i) R[i] = (float) filter (1, i, R[i]);
                break;
            case Placement::mid:
            case Placement::side:
                for (int i = pos; i < pos + len; ++i)
                {
                    double m = 0.5 * ((double) L[i] + R[i]), d = 0.5 * ((double) L[i] - R[i]);
                    if (place == Placement::mid) m = filter (0, i, m); else d = filter (1, i, d);
                    L[i] = (float) (m + d); R[i] = (float) (m - d);
                }
                break;
            case Placement::stereo:
            case Placement::numPlacements:
                for (int i = pos; i < pos + len; ++i)
                {
                    L[i] = (float) filter (0, i, L[i]);
                    R[i] = (float) filter (1, i, R[i]);
                }
                break;
        }
    }

    // ------------------------------------------------------------------ natural / linear phase
    void buildGridTables()
    {
        const int N = fir->kernelLength();   // the kernel actually built: bin k is k * sr / N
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
        gridMag.assign ((size_t) kGrid, 0.0); gridPhase.assign ((size_t) kGrid, 0.0); gridDir.assign ((size_t) kGrid, {});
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
        if (refreshGrid (due) && (due || firstBlock))
        {
            commitFirTarget (p);
            firCountdown = std::max (512, (int) (0.021 * sr));   // at most every ~21 ms
        }
        fir->process (io, ch, n);
    }

    /** Re-evaluates the cached responses of bands that changed. Returns true when the target changed. */
    bool refreshGrid (bool allowDynamic) noexcept
    {
        bool changed = targetDirty;
        const bool natural = procMode == ProcMode::natural;
        for (int b = 0; b < kNumBands; ++b)
        {
            auto& s = bands[(size_t) b];
            const bool contributes = s.mix > 0.0 || s.mixTarget > 0.0;
            if (! contributes) { if (s.gridValid) { s.gridValid = false; changed = true; } continue; }
            if (! dsp::same (s.mix, s.committedMix)) changed = true;   // a fade in progress (or just finished)
            auto spec = s.cur;
            spec.gainDb = effectiveGain (b);
            const bool isDyn = s.dynamic;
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
            auto& s = bands[(size_t) b];
            if (! s.gridValid) continue;
            const double mix = s.mix;
            s.committedMix = mix;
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
            // natural: magnitude and phase separately (phase along the shorter arc), so steep phase turns stay
            // round. The polar form of each grid point is taken once here, not per bin (a long kernel has tens of
            // thousands of bins per commit, a few per grid interval)
            if (natural)
                for (int g = 0; g < kGrid; ++g)
                {
                    const auto v = m[(size_t) g];
                    const double mag = std::sqrt (std::norm (v));
                    gridMag[(size_t) g] = mag;
                    gridPhase[(size_t) g] = std::arg (v);
                    gridDir[(size_t) g] = mag > 0.0 ? v / mag : std::complex<double> (1.0, 0.0);   // exp (j arg v)
                }
            for (int k = 0; k < bins && k < (int) out.size(); ++k)
            {
                const auto i0 = (size_t) binIndex[(size_t) k];
                const double fr = binFrac[(size_t) k];
                if (! natural)
                {
                    const double a = m[i0].real(), b = m[i0 + 1].real();
                    out[(size_t) k] = std::complex<double> (a + (b - a) * fr, 0.0);
                    continue;
                }
                double dp = gridPhase[i0 + 1] - gridPhase[i0];
                if (dp > dsp::kPi) dp -= dsp::kTwoPi;
                else if (dp < -dsp::kPi) dp += dsp::kTwoPi;
                const double mag = gridMag[i0] + (gridMag[i0 + 1] - gridMag[i0]) * fr;
                out[(size_t) k] = gridDir[i0] * unitRotation (dp * fr) * mag;   // = polar (mag, arg + dp fr)
            }
        };
        interp (matLL, t.ll);
        if (! identical) interp (matRR, t.rr);
        if (! diagonal) { interp (matLR, t.lr); interp (matRL, t.rl); }
        fir->commitTarget();
    }

    /** exp (j x) without trigonometry where |x| <= pi / 4 (Taylor polynomials, error below 4e-7), std::polar
        beyond: most bins of a commit turn by a small fraction of a radian from their grid point. */
    static std::complex<double> unitRotation (double x) noexcept
    {
        if (std::abs (x) > 0.25 * dsp::kPi) return std::polar (1.0, x);
        const double x2 = x * x;
        return { 1.0 - x2 / 2.0 * (1.0 - x2 / 12.0 * (1.0 - x2 / 30.0 * (1.0 - x2 / 56.0))),
                 x * (1.0 - x2 / 6.0 * (1.0 - x2 / 20.0 * (1.0 - x2 / 42.0))) };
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
        // auto gain (static curve), smoothed; looked at every ~10 ms (at once when switched on) and re-evaluated
        // only when one of its inputs changed: it costs up to ~2 ms with costly shapes (48 points x 24 analog
        // responses), too much to spend on a curve that stands still
        if (p.autoGain)
        {
            agCountdown -= n;
            if (agCountdown <= 0 || firstBlock)
            {
                if (agInputs.take (p)) agValue = autoGainCompensation (p, sr);
                agCountdown = (int) (0.010 * sr);
            }
            agTarget = agValue;
        }
        else
        {
            agTarget = 0.0;
            agCountdown = 0;
        }

        // solo: the soloed band's audition filter on the aligned dry. Another band or shape is a discrete change:
        // the audition fades out (20 ms) on its last design and state, and only then takes the new one and fades
        // in, so neither un-soloing nor switching jumps between the audition and the mix. Frequency and Q glide,
        // and the design follows them in place. (designAudition does not depend on the slope.)
        const int solo = p.soloBand >= 0 && p.soloBand < kNumBands && p.bands[(size_t) p.soloBand].used ? p.soloBand : -1;
        const auto auditioning = [this] (int b)
        {
            return b >= 0 && b == soloDesigned && bands[(size_t) b].cur.shape == soloSpec.shape;
        };
        const auto designSolo = [this] (int b)
        {
            soloSpec = bands[(size_t) b].cur;
            dsp::designAudition (soloSpec, sr, soloDesign);
            soloCoefs.set (soloDesign);
        };
        if (soloDesigned >= 0 && ! auditioning (solo) && soloMix <= 0.0) soloDesigned = -1;   // faded out
        if (soloDesigned < 0 && solo >= 0)
        {
            designSolo (solo);
            for (auto& st : soloState) for (auto& s : st) s.reset();
            soloDesigned = solo;
        }
        else if (auditioning (solo) && (! dsp::same (bands[(size_t) solo].cur.freq, soloSpec.freq) || ! dsp::same (bands[(size_t) solo].cur.q, soloSpec.q)))
            designSolo (solo);

        const double outTarget = dsp::dbToGain (p.outGainDb + agTarget) * (p.polarity ? -1.0 : 1.0);
        // pan balances two channels: one channel has nothing to balance against (a mono instance given a stereo
        // track's state keeps its level)
        const double pan = ch > 1 ? dsp::clampd (p.outPan, -1.0, 1.0) : 0.0;
        const double panL = pan > 0.0 ? 1.0 - pan : 1.0, panR = pan < 0.0 ? 1.0 + pan : 1.0;
        const double gStep = 1.0 - std::exp (-1.0 / (0.020 * sr));
        const double fadeStep = 1.0 / (0.020 * sr);
        const double soloTarget = auditioning (solo) ? 1.0 : 0.0, deltaTarget = p.delta ? 1.0 : 0.0, bypassTarget = p.bypass ? 1.0 : 0.0;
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
    int firCountdown = 0, agCountdown = 0;

    std::array<BandState, kNumBands> bands {};
    std::array<dsp::DynamicBand, kNumBands> dyn {};
    std::array<std::atomic<float>, kNumBands> telemetryOffset {}, telemetryLevel {};
    std::atomic<float> autoGainShown { 0.0f };

    std::vector<std::vector<float>> dry;
    std::vector<std::vector<double>> scratchIn;
    std::vector<std::vector<float>> delayLine;
    int delayLen = 1, delayWrite = 0;

    std::unique_ptr<dsp::FirEngine> fir;
    std::vector<double> gridFreq;
    std::vector<int> binIndex;
    std::vector<float> binFrac;
    std::vector<std::vector<std::complex<double>>> bandGrid;
    std::vector<std::complex<double>> matLL, matLR, matRL, matRR;
    std::vector<double> gridMag, gridPhase;           // natural: one matrix entry in polar form (commitFirTarget)
    std::vector<std::complex<double>> gridDir;

    dsp::SectionList soloDesign;
    SvfList soloCoefs;
    std::array<SvfStates, 2> soloState {};
    int soloDesigned = -1;                  // the band whose audition soloDesign is (-1: none)
    dsp::BandSpec soloSpec;                 // what soloDesign was designed for

    double outGain = 1.0, gainL = 1.0, gainR = 1.0, soloMix = 0.0, deltaMix = 0.0, bypassMix = 0.0;
    double agTarget = 0.0, agShown = 0.0;
    double agValue = 0.0;                   // autoGainCompensation of agInputs
    AutoGainInputs agInputs;
    double gainScaleCur = 1.0;              // the gain scale as running (glides toward EngineParams::gainScale)
    bool synchronousRefine = false;
    int refineDelay = 2400;              // samples from a refinement request to its switch (kRefineDelaySeconds)
    int refineSpacing = 288;             // samples between switches scheduled together (kRefineSlotSeconds)
    RefineWorker worker;
    std::vector<float> history;  // [band][path][kHistory] ring of each band's filter input (zero-latency path)
    uint64_t historyBase = 0;    // ring position of sample 0 of the current block
};
} // namespace vernier
