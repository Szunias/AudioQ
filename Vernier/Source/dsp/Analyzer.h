#pragma once

// VERNIER DSP: spectrum analyser (UI thread), pure C++17, no JUCE.
//
//   SpectrumAnalyzer a; a.prepare (fs, 15);     // allocates everything, for every FFT order up to 15
//   a.setSettings (s);                           // no allocation, also when the order changes
//   a.push (mono, n); a.update (dt);             // once per display frame
//   a.render (freqs, num, db);                   // display: tilted, smoothed, decayed, held
//   a.renderRaw (freqs, num, db);                // calibrated, smoothed, untilted, no decay (EQ match, collisions)
//   a.findResonances (peaks, 6);                 // strongest narrow peaks above the 1-octave baseline
//
// One thread owns an instance (the processor hands it the audio through its own FIFO). Nothing allocates, locks
// or throws after prepare(); a non-finite sample, time step, frequency or setting never reaches the state.
//
// Sample rate. Every setting means the same at every host rate. From 128 kHz up the audio is decimated by
// D = 2, 4, 8 .. to an analysis rate fa = fs / D in [64, 128) kHz (88.2 or 96 kHz at the usual rates) by a cascade
// of half-band FIRs (Kaiser-windowed, designed for 130 dB, passband to 0.36 fa = 31.8 kHz at 88.2 kHz; a decimated
// analysis reads the floor above that and its smoothing bands end there, so that no ultrasonic tone reads more than
// -120 dB inside it: measured), and fftOrder is the frame length at 48 kHz: N = 2^(fftOrder + e) at fa,
// e = round (log2 (fa / 48 kHz)) (0 at 44.1 .. 64 kHz, 1 at 88.2 .. 120 kHz, -1 at 32 kHz). The bin width (5.4 ..
// 5.9 Hz at order 13), the frame period, the calibration down to 20 Hz, the statistics of noise and the resonance
// finder so do not depend on the rate; the cost per second is about 2.3 times the 48 kHz cost from 88.2 kHz up, where
// the analysis also covers the display's 20 .. 30 kHz (measured in the unit test).
//
// Levels (dB) are 10 log10 of a calibrated power: a sine of peak amplitude A reads 20 log10 A (a full-scale sine
// reads 0 dB) at any frequency; broadband content reads twice its power within a 3-bin bandwidth (white noise of
// RMS s at rate fs reads 10 log10 (12 s^2 / (D N))), so noise sits 3 dB lower per FFT order, as on any
// sine-calibrated analyser.
//
// Per frame (hop N/4: 75 % overlap, Welch 1967):
//  1. Periodic Hann window, real FFT, one-sided power p_k = 4 |X_k|^2 / (sum w)^2 (a bin-centred sine reads A^2).
//  2. Narrowband reading, scalloping compensated by power summing: n_k = (p_{k-1} + p_k + p_{k+1}) / ENBW, ENBW =
//     N sum w^2 / (sum w)^2 = 1.5 bins (Harris, "On the use of windows for harmonic analysis with the DFT", Proc.
//     IEEE 1978). By Parseval a tone's leakage over all bins sums to ENBW (|W(0)| = 1); the periodic Hann lobe puts
//     all of it within +-1 bin for a bin-centred tone and 98 % for a tone half-way, so n_k reads A^2 within 0.1 dB.
//     Between bins the reading is the linear interpolation of n_k, which equals a trapezoidal power-sum kernel
//     (flat over +-1 bin, tapering to 0 at +-2) whose integer-offset weights sum to 3 for every position: a tone
//     reads within 0.1 dB at any frequency and white noise reads the same everywhere. The one limit is physical:
//     a real tone near DC or Nyquist shares its main lobe with its mirror image, so its reading depends on its
//     phase: within 0.12 dB from 1.375 bins away, 0.45 dB at 1.25 bins, -4 .. +5 dB at half a bin (measured;
//     1.25 bins = 7.3 Hz at order 13, 14.6 Hz at order 12, at any rate).
//  3. Peak-preserving fractional-octave smoothing. A plain band mean over [f 2^-s/2, f 2^s/2] (Hatziantoniou and
//     Mourjopoulos, "Generalized fractional-octave smoothing of audio and acoustic responses", JAES 2000) keeps
//     broadband levels but dilutes a tone by 3 / (band width in bins). So the spectrum is split as in a
//     deterministic plus stochastic model (Serra and Smith, SMS, 1990): a tone is a local maximum of the 3-bin mean
//     (or of the bin power with a 2x dip towards its louder neighbour: a weaker tone 3 bins from a stronger one) that
//     stands above its surroundings, the quietest of four one-sided means: the bins 3 .. 8 away on either side
//     and the bins 9 .. 20 away on either side (a tone's own 3-bin reading reaches 2.5 bins at most, -17 dB there;
//     one quiet side keeps a neighbouring tone from hiding it, and a quiet far ring the symmetric sidebands of a
//     tremolo or vibrato), by 9.5 .. 15.5 dB on a short average of the power (3 frames) or by 17.5 .. 23.5 dB in the
//     current frame (a moving tone); the weight w fades in over each range (smoothstep), the larger one counts, and
//     it covers the peak bin and 2 bins on each side (the tone's reading: -0.8 dB 1 bin from the tone, -7.8 dB 2 bins
//     away, and the peak bin is within half a bin of the tone). The maximum rules keep a strong tone's own sidelobes
//     (monotonic beyond the main lobe) from counting as tones. On
//     Hann-windowed noise (neighbouring bins correlate by -2/3, so tails are heavy) a bin passes 9.5 dB on the short
//     average with p = 7e-6 per bin and frame and 11.5 dB with p < 1e-7, and 17.5 dB in one frame with p = 5e-6
//     (measured over 8.6e7 bin-frames at orders 13 and 15), so noise keeps its band mean even where a display point
//     spans a thousand bins (the unit test measures the rate of visible spikes this leaves on white noise). The
//     reading is band + w max(0, narrow - band): tones keep their calibrated level at any smoothing, also two equal
//     tones 3 bins apart, a tone 10 dB under a neighbour 3 bins away, 20 dB under one 4 bins away or 40 dB under one
//     6 bins away (measured; closer, a much weaker tone lies under the stronger one's reading, which spans +-2.5 bins,
//     and makes no maximum: the unit test prints where the limit lies). renderRaw's band is the band's
//     whole power (a tone also lifts its band: what EQ match and collisions need); render's band is the residual:
//     every bin within 8 bins of a tone (its main lobe and the Hann sidelobes down to -66 dB) is replaced, by the
//     tone's weight, with the quieter of its two far surroundings (the bins 9 .. 20 away on each side; the quieter
//     one, so a neighbouring tone on one side does not leak in). The display so draws a tone as a clean line over the
//     true floor instead of over a smoothing skirt of its own leakage: 23 Hz beside a full-scale tone (order 15,
//     1/6 octave) it reads -86 dB, against -63 dB with only the main lobe replaced and -33 dB with nothing replaced.
//  4. Display ballistics in audio time, per bin in dB: each frame D = max(D - decay * hop / fa, frame), so a steady
//     signal draws a steady line whatever the update rate or the host's block size; peak hold H = max(H, D). When
//     the audio stops, update()'s wall clock takes over: once it runs more than a hop plus 0.2 s ahead of the
//     analysed audio (slack for the host's blocks), the display falls at the decay rate for the excess time.
// render() / renderRaw() take, for each requested point, the largest value of the interpolated per-bin curve over
// the point's cell (half-way to its neighbours on a log axis), so a tone between sparse display points is not
// missed; the display adds the tilt tiltDbPerOct * log2(f / 1 kHz).
//
// Resonances: a long-term power spectrum (exponential averages: persistent peaks, not transients) is read on a
// 1/48-octave grid with 1/24-octave smoothing, every 0.1 s of audio. Its resolution does not depend on the display
// order. Above 2 kHz it is the display frames' power, averaged with a time constant of 1 s. Below, it comes from a
// low band: the audio decimated to fl = fa / 2^(3 + e) (6 kHz at 48 and 96 kHz) by the same kind of half-band
// cascade and analysed with 8192-point Hann frames (0.67 .. 0.98 Hz bins, hop 1/8), averaged over 3 s (a finer
// resolution needs a longer look for the same statistical quality): room modes at 45 .. 250 Hz, a few Hz wide, are
// resolved at any display order. Both are read as densities (power per Hz, continuous across the crossover for
// noise) and bias-corrected for their start (the correction of a zero-initialised exponential average of Kingma and
// Ba, "Adam", ICLR 2015); the finder waits for 0.5 s of frames full of audio in each. The baseline is a running
// median over +-1 octave (a 2-octave smoothing that ignores the narrow peaks it is meant to measure; a wide bell
// lifts it by part of its own skirt, so a +12 dB bell reads 9 .. 10 dB of prominence at Q 4, 10 .. 12 dB at Q 10).
// Peaks are local maxima of the prominence (level - baseline) whose half-prominence points lie within an octave on
// both sides; their Q is sqrt(f_lo f_hi) / (f_hi - f_lo): for VERNIER's bell (u^2 + u A/Q + 1) / (u^2 + u / (A Q) + 1)
// the half-gain points in dB satisfy |1/w - w| = 1/Q for any gain, so a bell with that Q covers the peak. Peaks
// closer than 1/6 octave keep the more prominent one.

#include "Common.h"
#include "Fft.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <vector>

namespace vernier::dsp
{
struct AnalyzerSettings { int fftOrder = 13; double tiltDbPerOct = 4.5; double smoothingOct = 1.0 / 6.0; double decayDbPerSec = 30; bool peakHold = false; };

class SpectrumAnalyzer
{
public:
    static constexpr int kMinOrder = 10;             // 1024 points at 48 kHz
    static constexpr int kMaxOrder = 16;             // 65536 points at 48 kHz
    static constexpr float kFloorDb = -180.0f;       // the reading of silence (and of anything quieter)
    static constexpr double kTiltPivotHz = 1000.0;   // the display tilt turns around 1 kHz
    static constexpr double kReferenceRate = 48000.0;   // fftOrder is the frame length at this rate

    /** Allocates every buffer (and one FFT per order kMinOrder .. maxFftOrder) and resets. */
    void prepare (double sampleRate, int maxFftOrder)
    {
        fs = std::isfinite (sampleRate) && sampleRate > 0.0 ? std::clamp (sampleRate, 1000.0, 4.0e6) : 48000.0;
        maxOrder = std::clamp (maxFftOrder, kMinOrder, kMaxOrder);

        // the analysis rate (decimation by a power of two from 128 kHz up) and the order offset
        int stagesMain = 0;
        while (fs / (double) (1 << stagesMain) >= 128000.0) ++stagesMain;
        fa = fs / (double) (1 << stagesMain);
        orderOffset = (int) std::lround (std::log2 (fa / kReferenceRate));
        topHz = stagesMain > 0 ? kPassFraction * fa : 0.5 * fa;
        mainStages.assign ((size_t) stagesMain, HalfBand {});
        for (int s = 0; s < stagesMain; ++s)
            mainStages[(size_t) s].prepare (topHz / (fs / (double) (1 << s)), kMainStopDb);

        // the resonance finder's low band
        const int stagesLow = std::clamp (3 + orderOffset, 0, 12);
        lowRate = fa / (double) (1 << stagesLow);
        lowStages.assign ((size_t) stagesLow, HalfBand {});
        for (int s = 0; s < stagesLow; ++s)
            lowStages[(size_t) s].prepare (kLowPassHz / (fa / (double) (1 << s)), kLowStopDb);
        lowFft.prepare (kLowOrder);
        lowRing.assign ((size_t) 2 << kLowOrder, 0.0f);
        lowWindow.assign ((size_t) 1 << kLowOrder, 0.0f);
        lowFrame.assign ((size_t) 1 << kLowOrder, 0.0f);
        lowSpectrum.assign (((size_t) 1 << kLowOrder) + 2, 0.0f);
        lowAvg.assign (((size_t) 1 << (kLowOrder - 1)) + 1, 0.0);
        lowAvgPrefix.assign (lowAvg.size() + 1, 0.0);
        double sumW = 0.0;
        for (int i = 0; i < (1 << kLowOrder); ++i)
        {
            const double w = 0.5 - 0.5 * std::cos (kTwoPi * i / (1 << kLowOrder));
            lowWindow[(size_t) i] = (float) w;
            sumW += w;
        }
        lowNorm = 4.0 / (sumW * sumW);
        lowAvgCoef = 1.0 - std::exp (-kLowHop / (lowRate * kLowTauSeconds));

        // the display analysis, for every order up to maxOrder
        const size_t nMax = (size_t) 1 << internalOrder (maxOrder), bins = nMax / 2 + 1;
        ffts.assign ((size_t) (maxOrder - kMinOrder + 1), RealFft<float> {});
        for (int o = kMinOrder; o <= maxOrder; ++o)
            ffts[(size_t) (o - kMinOrder)].prepare (internalOrder (o));

        ring.assign (2 * nMax, 0.0f);   // holds a full frame at the largest order plus as much again of backlog
        ringMask = (uint64_t) ring.size() - 1;
        window.assign (nMax, 0.0f);
        frame.assign (nMax, 0.0f);
        spectrum.assign (nMax + 2, 0.0f);
        for (auto* v : { &power, &recent, &residual, &avg, &nowMean, &recentMean })
            v->assign (bins, 0.0);
        tonal.assign (bins, 0.0f);
        peakWeight.assign (bins, 0.0f);
        skirt.assign (bins, 0.0f);
        for (auto* v : { &prefix, &recentPrefix, &residualPrefix, &avgPrefix })
            v->assign (bins + 1, 0.0);
        rawPower.assign (bins, 0.0f);
        display.assign (bins, kFloorDb);
        held.assign (bins, kFloorDb);

        prepared = true;
        active = sanitise (requested, maxOrder);
        configure();
        reset();
    }

    /** Takes effect at once: the tilt on the next render, the rest on the next frame. A new order keeps the audio
        history (the next update() shows the new resolution at once) but restarts the spectra. */
    void setSettings (const AnalyzerSettings& s)
    {
        requested = sanitise (s, kMaxOrder);
        if (! prepared) { active = requested; return; }
        const AnalyzerSettings before = active;
        active = sanitise (s, maxOrder);
        if (active.fftOrder != before.fftOrder)
            configure();
        else if (active.peakHold != before.peakHold)
            std::copy (display.begin(), display.end(), held.begin());   // hold starts from what is shown
    }

    /** The newest samples. Non-finite samples count as silence; anything beyond +-1e6 (+120 dBFS) is clipped. */
    void push (const float* mono, int n) noexcept
    {
        if (! prepared || mono == nullptr || n <= 0) return;
        for (int i = 0; i < n; ++i)
        {
            float x = mono[i];
            x = std::isfinite (x) ? std::clamp (x, -kMaxSample, kMaxSample) : 0.0f;
            if (std::abs (x) < 1.0e-30f) x = 0.0f;
            bool ready = true;
            for (auto& st : mainStages)
                if (! (ready = st.process (x, x))) break;
            if (! ready) continue;
            ring[(size_t) ((uint64_t) written & ringMask)] = x;
            ++written;
            for (auto& st : lowStages)
                if (! (ready = st.process (x, x))) break;
            if (! ready) continue;
            lowRing[(size_t) ((uint64_t) lowWritten & (uint64_t) (lowRing.size() - 1))] = x;
            ++lowWritten;
        }
    }

    /** elapsedSeconds: the wall-clock time since the last call. Lets the display fall for the time by which the
        audio is overdue (step 4), then computes a frame for every hop of pushed audio still in the ring (if the
        caller fell behind by more than the ring, the oldest frames are skipped). True when anything shown may have
        changed. */
    bool update (double elapsedSeconds) noexcept
    {
        if (! prepared) return false;
        const double dt = std::isfinite (elapsedSeconds) ? std::clamp (elapsedSeconds, 0.0, 60.0) : 0.0;

        const int64_t oldest = written - (int64_t) ring.size();
        if (nextFrameEnd - frameSize < oldest)
            nextFrameEnd += (oldest - (nextFrameEnd - frameSize) + hopSize - 1) / hopSize * hopSize;
        const int pending = nextFrameEnd <= written ? (int) ((written - nextFrameEnd) / hopSize) + 1 : 0;

        // wall clock: how far it runs ahead of the analysed audio (never behind: a backlog does not bank time). The
        // excess beyond the slack is time in which no audio arrived: the display falls for it, before the new frames
        // (the newest audio is drawn at its level)
        bool changed = pending > 0;
        const double hopSeconds = hopSize / fa;
        lag = std::max (0.0, lag + dt - pending * hopSeconds);
        const double slack = hopSeconds + kClockSlackSeconds;
        if (lag > slack)
        {
            const float drop = (float) (active.decayDbPerSec * (lag - slack));
            lag = slack;
            if (displayActive && drop > 0.0f)
            {
                bool any = false;
                for (int k = 0; k <= lastBin; ++k)
                {
                    display[(size_t) k] = std::max (kFloorDb, display[(size_t) k] - drop);
                    any = any || display[(size_t) k] > kFloorDb;
                }
                displayActive = any;
                changed = true;
            }
        }

        for (int f = 0; f < pending; ++f, nextFrameEnd += hopSize)
            processFrame (nextFrameEnd);
        const int lowFrames = processLowFrames();

        if ((pending > 0 || lowFrames > 0) && written - analysedAt >= (int64_t) (kResIntervalSeconds * fa))
        {
            analyseResonances();
            analysedAt = written;
        }
        return changed;
    }

    /** Display values in dB at the given frequencies (Hz, ascending): tilted, smoothed, decayed, held. */
    void render (const double* freqs, int numPoints, float* outDb) const noexcept { sample (freqs, numPoints, outDb, false); }

    /** Calibrated values in dB (a full-scale sine reads 0 dB): smoothed, untilted, the latest frame (no decay). */
    void renderRaw (const double* freqs, int numPoints, float* outDb) const noexcept { sample (freqs, numPoints, outDb, true); }

    /** freq in Hz; db: the display level at the peak (as render() draws it, tilt included); prominenceDb: height
        above the 1-octave baseline; q: the Q of a bell that covers the peak (from its half-prominence width). */
    struct Peak { double freq; float db; float prominenceDb; float q; };

    /** The most prominent narrow peaks (strongest first) of the averaged spectrum; returns how many. */
    int findResonances (Peak* out, int maxPeaks, double minProminenceDb = 6.0) const noexcept
    {
        if (out == nullptr || maxPeaks <= 0) return 0;
        if (! std::isfinite (minProminenceDb)) minProminenceDb = 6.0;
        int count = 0;
        for (int i = 0; i < numPeaks && count < maxPeaks; ++i)
        {
            Peak p = peaks[(size_t) i];
            if (p.prominenceDb < minProminenceDb) continue;
            sample (&p.freq, 1, &p.db, false);
            out[count++] = p;
        }
        return count;
    }

    /** Forgets the audio and every spectrum (the settings stay). */
    void reset() noexcept
    {
        std::fill (ring.begin(), ring.end(), 0.0f);
        std::fill (lowRing.begin(), lowRing.end(), 0.0f);
        for (auto* chain : { &mainStages, &lowStages })
            for (auto& st : *chain) st.reset();
        written = lowWritten = analysedAt = 0;
        nextFrameEnd = hopSize;
        nextLowEnd = 1 << kLowOrder;   // the low band averages only frames full of audio
        clearLowBand();
        clearSpectra();
    }

private:
    static constexpr float kMaxSample = 1.0e6f;
    // sample rate independence
    static constexpr double kPassFraction = 0.36, kMainStopDb = 130.0;   // decimated analysis: valid up to 0.36 fa
    static constexpr int kMinInternalOrder = 6, kMaxInternalOrder = 20;
    // tonality (step 3): power ratios of a peak's 3-bin mean over its quietest one-sided ring (3 .. 8 or 9 .. 20 away)
    static constexpr int kRingInner = 3, kRingOuter = 8;
    static constexpr double kBinPeakDip = 2.0;         // a bin-power maximum counts with a 2x dip towards the louder side
    static constexpr int kToneHalfWidth = 2;           // a tone's reading: +-2 bins around its peak (the trapezoid)
    static constexpr int kSkirt = 8, kFarOuter = 20;   // a tone's skirt (+-8 bins) and its far surroundings (9 .. 20)
    static constexpr double kRecentCoef = 1.0 / 3.0;                         // the short average (about 3 frames)
    static constexpr double kSteadyLow = 8.91251, kSteadyHigh = 35.4813;     //  9.5 .. 15.5 dB on the short average
    static constexpr double kInstantLow = 56.2341, kInstantHigh = 223.872;   // 17.5 .. 23.5 dB in the current frame
    // ballistics (step 4): how far the wall clock may run ahead of the analysed audio, beyond a hop
    static constexpr double kClockSlackSeconds = 0.2;
    // resonance finder
    static constexpr int kGridPerOct = 48, kMaxGrid = 512, kMaxPeaks = 32, kMaxCandidates = kMaxGrid / 2;
    static constexpr double kResLowHz = 20.0, kResHighHz = 20000.0, kResSmoothingOct = 1.0 / 24.0;
    static constexpr double kResTauSeconds = 1.0, kResIntervalSeconds = 0.1, kResWarmupSeconds = 0.5;
    static constexpr double kMinCandidateDb = 3.0, kMinResonanceQ = 2.0, kPeakSeparationOct = 1.0 / 6.0;
    static constexpr int kLowOrder = 13, kLowHop = (1 << kLowOrder) / 8;   // the low band's frames (0.73 Hz bins at 6 kHz)
    static constexpr double kLowTauSeconds = 3.0;                          // its average: 2 .. 3 frame lengths
    static constexpr double kResCrossoverHz = 2000.0, kLowPassHz = 2200.0, kLowStopDb = 100.0;

    //==================================================================================================================
    /** Decimation by 2: a linear-phase half-band FIR, the ideal half-band (cutoff at a quarter of the input rate)
        under a Kaiser window. Every even tap but the centre one is zero, so it costs (L + 1) / 4 multiplies per
        output sample; it is symmetric about a quarter of the input rate (pass edge p, stop edge 0.5 - p) with equal
        ripples, so its passband ripple is its stopband level (3e-7 at 130 dB: flat). */
    struct HalfBand
    {
        std::vector<double> coef;   // the taps at odd offsets 1, 3, 5 .. from the centre (symmetric; centre 0.5)
        std::vector<float> hist;    // the last L inputs, stored twice (hist[i] == hist[i + L]): a contiguous window
        int len = 3, centre = 1, pos = 0;
        bool odd = false;

        /** passEdge (and the stop edge 0.5 - passEdge) in units of the input rate. Kaiser's estimate (Kaiser,
            "Nonrecursive digital filter design using the I0-sinh window function", ISCAS 1974): length
            1 + (A - 7.95) / (14.36 df), beta = 0.1102 (A - 8.7) for A > 50 dB. */
        void prepare (double passEdge, double stopDb)
        {
            const double df = std::max (0.02, 0.5 - 2.0 * passEdge);
            const int estimate = (int) std::ceil ((stopDb - 7.95) / (14.36 * df)) + 1;
            const int m = std::max (0, estimate / 4);   // length 4 m + 3: the end taps are odd offsets (non-zero)
            len = 4 * m + 3;
            centre = 2 * m + 1;
            const double beta = 0.1102 * (stopDb - 8.7), i0Beta = besselI0 (beta);
            coef.assign ((size_t) m + 1, 0.0);
            double sum = 0.0;
            for (int j = 0; j <= m; ++j)
            {
                const int n = 2 * j + 1;
                const double r = (double) n / centre;
                const double w = besselI0 (beta * std::sqrt (std::max (0.0, 1.0 - r * r))) / i0Beta;
                coef[(size_t) j] = (j % 2 == 0 ? 1.0 : -1.0) / (kPi * n) * w;   // sin (pi n / 2) / (pi n)
                sum += 2.0 * coef[(size_t) j];
            }
            for (auto& c : coef) c *= 0.5 / sum;   // DC gain exactly 1
            hist.assign ((size_t) (2 * len), 0.0f);
            reset();
        }

        void reset() noexcept { std::fill (hist.begin(), hist.end(), 0.0f); pos = 0; odd = false; }

        /** Takes one input; true (and the output in y) on every second one. y may alias x. */
        bool process (float x, float& y) noexcept
        {
            pos = pos > 0 ? pos - 1 : len - 1;
            hist[(size_t) pos] = hist[(size_t) (pos + len)] = x;
            odd = ! odd;
            if (odd) return false;
            const float* h = hist.data() + pos;   // h[0]: the newest input, h[len - 1]: the oldest
            double acc = 0.5 * h[centre];
            for (int j = 0; j < (int) coef.size(); ++j)
                acc += coef[(size_t) j] * ((double) h[centre - 2 * j - 1] + (double) h[centre + 2 * j + 1]);
            y = std::abs (acc) < 1.0e-30 ? 0.0f : (float) acc;
            return true;
        }
    };

    /** Modified Bessel function of the first kind, order 0 (power series; x <= 13 here). */
    static double besselI0 (double x) noexcept
    {
        double sum = 1.0, term = 1.0;
        const double q = 0.25 * x * x;
        for (int k = 1; k < 100 && term > 1.0e-17 * sum; ++k)
        {
            term *= q / ((double) k * k);
            sum += term;
        }
        return sum;
    }

    //==================================================================================================================
    static AnalyzerSettings sanitise (AnalyzerSettings s, int maxOrderAllowed) noexcept
    {
        const AnalyzerSettings d;
        s.fftOrder = std::clamp (s.fftOrder, kMinOrder, maxOrderAllowed);
        s.tiltDbPerOct = std::isfinite (s.tiltDbPerOct) ? std::clamp (s.tiltDbPerOct, -12.0, 12.0) : d.tiltDbPerOct;
        s.smoothingOct = std::isfinite (s.smoothingOct) ? std::clamp (s.smoothingOct, 0.0, 2.0) : d.smoothingOct;
        s.decayDbPerSec = std::isfinite (s.decayDbPerSec) ? std::clamp (s.decayDbPerSec, 0.0, 2000.0) : d.decayDbPerSec;
        return s;
    }

    int internalOrder (int userOrder) const noexcept
    {
        return std::clamp (userOrder + orderOffset, kMinInternalOrder, kMaxInternalOrder);
    }

    static float toDb (double powerValue) noexcept
    {
        return powerValue > 1.0e-18 ? (float) (10.0 * std::log10 (powerValue)) : kFloorDb;
    }

    /** Fade-in weight of a tone at `level` over surroundings at `around`: 0 up to a power ratio of lo, 1 from hi
        (smoothstep between). */
    static double tonalWeight (double level, double around, double lo, double hi) noexcept
    {
        if (! (level > lo * around)) return 0.0;   // also 0 / 0
        const double t = std::min (1.0, (level / around - lo) / (hi - lo));
        return t * t * (3.0 - 2.0 * t);
    }

    /** Sets up the current order (window, scales, schedule) and restarts the spectra; keeps the audio. */
    void configure() noexcept
    {
        frameSize = 1 << internalOrder (active.fftOrder);
        hopSize = frameSize / 4;
        lastBin = frameSize / 2;
        binHz = fa / frameSize;
        bandLast = std::min (lastBin, (int) std::floor (topHz / binHz));
        double sumW = 0.0, sumW2 = 0.0;
        for (int i = 0; i < frameSize; ++i)
        {
            const double w = 0.5 - 0.5 * std::cos (kTwoPi * i / frameSize);   // periodic Hann (DFT-even)
            window[(size_t) i] = (float) w;
            sumW += w;
            sumW2 += w * w;
        }
        norm = 4.0 / (sumW * sumW);
        powerScale = 3.0 / (frameSize * sumW2 / (sumW * sumW));   // 3 bins / ENBW
        avgCoef = 1.0 - std::exp (-hopSize / (fa * kResTauSeconds));
        nextFrameEnd = std::max ((int64_t) hopSize, written);   // the next update shows the newest audio
        clearSpectra();
    }

    /** The display analysis' spectra and the resonance finder's high band (not the audio, not the low band). */
    void clearSpectra() noexcept
    {
        std::fill (rawPower.begin(), rawPower.end(), 0.0f);
        std::fill (display.begin(), display.end(), kFloorDb);
        std::fill (held.begin(), held.end(), kFloorDb);
        std::fill (recent.begin(), recent.end(), 0.0);
        std::fill (avg.begin(), avg.end(), 0.0);
        avgWeight = avgSeconds = 0.0;
        numPeaks = 0;
        displayActive = false;
        lag = 0.0;
    }

    void clearLowBand() noexcept
    {
        std::fill (lowAvg.begin(), lowAvg.end(), 0.0);
        lowAvgWeight = lowAvgSeconds = 0.0;
    }

    //==================================================================================================================
    // per-bin densities: bin k covers [k - 0.5, k + 0.5); c is the prefix sum of p (c[0] = 0, c[k + 1] = sum p_0..k)

    static void prefixSum (const std::vector<double>& p, std::vector<double>& c, int last) noexcept
    {
        c[0] = 0.0;
        for (int k = 0; k <= last; ++k)
            c[(size_t) k + 1] = c[(size_t) k] + p[(size_t) k];
    }

    /** Sum of the bins a .. b (clamped to 0 .. last) and how many there are. */
    static double binSum (const double* c, int a, int b, int last, int& count) noexcept
    {
        a = std::max (a, 0);
        b = std::min (b, last);
        count = std::max (0, b - a + 1);
        return count > 0 ? std::max (0.0, c[b + 1] - c[a]) : 0.0;
    }

    /** Mean of the 3 bins around k (the narrowband reading, before scaling). */
    double centreMean (const double* c, int k) const noexcept
    {
        int n;
        const double s = binSum (c, k - 1, k + 1, lastBin, n);
        return s / std::max (1, n);
    }

    /** The surroundings of bin k: the quieter of the mean of the bins 3 .. 8 away on one side and of the bins
        9 .. 20 away on one side (one side at the ends). */
    double surroundings (const double* c, int k) const noexcept
    {
        const auto quieterSide = [this, c, k] (int inner, int outer)
        {
            int n1, n2;
            const double l = binSum (c, k - outer, k - inner, lastBin, n1), r = binSum (c, k + inner, k + outer, lastBin, n2);
            return n1 > 0 && n2 > 0 ? std::min (l / n1, r / n2) : (l + r) / std::max (1, n1 + n2);
        };
        return std::min (quieterSide (kRingInner, kRingOuter), quieterSide (kRingOuter + 1, kFarOuter));
    }

    /** Integral of the density from -0.5 to y. */
    static double integral (const double* p, const double* c, double y, int last) noexcept
    {
        const double u = std::clamp (y + 0.5, 0.0, (double) last + 1.0);
        const int j = std::min (last, (int) u);
        return c[j] + (u - j) * p[j];
    }

    /** Mean density over [a, b], clamped to the spectrum 0 .. last. */
    static double bandMean (const double* p, const double* c, double a, double b, int last) noexcept
    {
        a = std::max (-0.5, a);
        b = std::min (last + 0.5, b);
        if (b - a <= 1.0e-9) return p[std::clamp ((int) std::lround (a), 0, last)];
        return std::max (0.0, integral (p, c, b, last) - integral (p, c, a, last)) / (b - a);
    }

    /** The fractional-octave band around bin position x (geometric), widened to at least the 3-bin reading. */
    static void band (double x, double halfRatio, double& lo, double& hi) noexcept
    {
        lo = x / halfRatio;
        hi = x * halfRatio;
        if (hi - lo < 3.0)
        {
            const double mid = 0.5 * (lo + hi);
            lo = mid - 1.5;
            hi = mid + 1.5;
        }
    }

    //==================================================================================================================
    void processFrame (int64_t end) noexcept
    {
        const int64_t start = end - frameSize;
        for (int i = 0; i < frameSize; ++i)
            frame[(size_t) i] = ring[(size_t) ((uint64_t) (start + i) & ringMask)] * window[(size_t) i];
        ffts[(size_t) (active.fftOrder - kMinOrder)].forward (frame.data(), spectrum.data());
        // the resonance finder's average takes only frames full of audio (none of the silence before a reset)
        const bool full = end >= frameSize;
        for (int k = 0; k <= lastBin; ++k)
        {
            const double re = spectrum[(size_t) (2 * k)], im = spectrum[(size_t) (2 * k + 1)];
            const double pk = norm * (re * re + im * im);
            power[(size_t) k] = pk;
            // the short average (tonality) and the long one, flushed so that a long silence ends in no denormals
            double& r = recent[(size_t) k];
            r += kRecentCoef * (pk - r);
            if (r < 1.0e-30) r = 0.0;
            if (full)
            {
                double& a = avg[(size_t) k];
                a += avgCoef * (pk - a);
                if (a < 1.0e-30) a = 0.0;
            }
        }
        if (full)
        {
            avgWeight += avgCoef * (1.0 - avgWeight);
            avgSeconds += hopSize / fa;
        }
        prefixSum (power, prefix, lastBin);
        prefixSum (recent, recentPrefix, lastBin);
        smoothFrame();
    }

    /** Frames of the resonance finder's low band for every hop of it pushed; returns how many. */
    int processLowFrames() noexcept
    {
        constexpr int n = 1 << kLowOrder;
        const uint64_t mask = (uint64_t) lowRing.size() - 1;
        const int64_t oldest = lowWritten - (int64_t) lowRing.size();
        if (nextLowEnd - n < oldest)
            nextLowEnd += (oldest - (nextLowEnd - n) + kLowHop - 1) / kLowHop * kLowHop;
        int frames = 0;
        for (; nextLowEnd <= lowWritten; nextLowEnd += kLowHop, ++frames)
        {
            const int64_t start = nextLowEnd - n;
            for (int i = 0; i < n; ++i)
                lowFrame[(size_t) i] = lowRing[(size_t) ((uint64_t) (start + i) & mask)] * lowWindow[(size_t) i];
            lowFft.forward (lowFrame.data(), lowSpectrum.data());
            for (int k = 0; k <= n / 2; ++k)
            {
                const double re = lowSpectrum[(size_t) (2 * k)], im = lowSpectrum[(size_t) (2 * k + 1)];
                double& a = lowAvg[(size_t) k];
                a += lowAvgCoef * (lowNorm * (re * re + im * im) - a);
                if (a < 1.0e-30) a = 0.0;
            }
            lowAvgWeight += lowAvgCoef * (1.0 - lowAvgWeight);
            lowAvgSeconds += kLowHop / lowRate;
        }
        return frames;
    }

    /** Steps 2 .. 4 of the header: the raw (band energy) and display (residual floor) readings of this frame. */
    void smoothFrame() noexcept
    {
        const double* p = power.data();
        const double* c = prefix.data();
        const double* rc = recentPrefix.data();

        // tonality: the weight of every local maximum of the 3-bin mean (the larger of the steady and the
        // current-frame rule, each on its own spectrum), then spread over the peak's neighbours
        for (int k = 0; k <= lastBin; ++k)
        {
            nowMean[(size_t) k] = centreMean (c, k);
            recentMean[(size_t) k] = centreMean (rc, k);
        }
        const auto isPeak = [this] (const std::vector<double>& m, int k)
        {
            return (k == 0 || m[(size_t) k] >= m[(size_t) k - 1]) && (k == lastBin || m[(size_t) k] >= m[(size_t) k + 1]);
        };
        // a weaker tone 3 bins from a stronger one makes no maximum of the 3-bin mean (the stronger one's 3-bin
        // reading spans +-2.5 bins) but a maximum of the bin power with a dip of 2x towards the stronger one; a
        // tone's own leakage falls monotonically and noise on it seldom makes such a dip (measured)
        const auto isBinPeak = [this] (const std::vector<double>& q, const std::vector<double>& m, int k)
        {
            if (k == 0 || k == lastBin || q[(size_t) k] < q[(size_t) k - 1] || q[(size_t) k] < q[(size_t) k + 1]) return false;
            const int towards = m[(size_t) k - 1] > m[(size_t) k + 1] ? k - 1 : k + 1;
            return q[(size_t) k] >= kBinPeakDip * q[(size_t) towards];
        };
        for (int k = 0; k <= lastBin; ++k)
        {
            double w = 0.0;
            if (isPeak (recentMean, k) || isBinPeak (recent, recentMean, k))
                w = tonalWeight (recentMean[(size_t) k], surroundings (rc, k), kSteadyLow, kSteadyHigh);
            if (w < 1.0 && (isPeak (nowMean, k) || isBinPeak (power, nowMean, k)))
                w = std::max (w, tonalWeight (nowMean[(size_t) k], surroundings (c, k), kInstantLow, kInstantHigh));
            peakWeight[(size_t) k] = (float) w;
        }
        std::fill (skirt.begin(), skirt.end(), 0.0f);
        for (int k = 0; k <= lastBin; ++k)
        {
            float w = 0.0f;
            for (int j = std::max (0, k - kToneHalfWidth), e = std::min (lastBin, k + kToneHalfWidth); j <= e; ++j)
                w = std::max (w, peakWeight[(size_t) j]);
            tonal[(size_t) k] = w;
            if (w > 0.0f)   // the tone's skirt: its weight spread over +-kSkirt bins
                for (int j = std::max (0, k - kSkirt), e = std::min (lastBin, k + kSkirt); j <= e; ++j)
                    skirt[(size_t) j] = std::max (skirt[(size_t) j], w);
        }

        // the residual (the floor): skirts replaced by the quieter far surroundings
        for (int k = 0; k <= lastBin; ++k)
        {
            const double s = skirt[(size_t) k];
            double r = p[k];
            if (s > 0.0)
            {
                int nl, nr;
                const double left = binSum (c, k - kFarOuter, k - kSkirt - 1, lastBin, nl), right = binSum (c, k + kSkirt + 1, k + kFarOuter, lastBin, nr);
                const double far = nl > 0 && nr > 0 ? std::min (left / nl, right / nr) : (nl > 0 ? left / nl : (nr > 0 ? right / nr : p[k]));
                r -= s * std::max (0.0, p[k] - far);
            }
            residual[(size_t) k] = r;
        }
        prefixSum (residual, residualPrefix, lastBin);

        // smoothing (bands end at the analysis top: above it a decimated spectrum holds the transition band's
        // aliases), and the ballistics in audio time
        const double halfRatio = std::exp2 (0.5 * active.smoothingOct);
        const float frameDrop = (float) (active.decayDbPerSec * hopSize / fa);
        bool any = false;
        for (int k = 0; k <= lastBin; ++k)
        {
            double lo, hi;
            band (k, halfRatio, lo, hi);
            const double nb = powerScale * nowMean[(size_t) k], w = tonal[(size_t) k];
            const double energy = powerScale * bandMean (p, c, lo, hi, bandLast);
            const double floorLevel = powerScale * bandMean (residual.data(), residualPrefix.data(), lo, hi, bandLast);
            rawPower[(size_t) k] = (float) (energy + w * std::max (0.0, nb - energy));

            const float db = toDb (floorLevel + w * std::max (0.0, nb - floorLevel));
            float& d = display[(size_t) k];
            d = std::max (std::max (kFloorDb, d - frameDrop), db);
            any = any || d > kFloorDb;
            if (active.peakHold)
                held[(size_t) k] = std::max (held[(size_t) k], d);
        }
        displayActive = any;
    }

    //==================================================================================================================
    /** Largest value of the linearly interpolated per-bin curve v over the bin interval [x0, x1]. */
    float cellMax (const float* v, double x0, double x1) const noexcept
    {
        const auto at = [this, v] (double x)
        {
            x = std::clamp (x, 0.0, (double) lastBin);
            const int j = std::min ((int) x, lastBin - 1);
            return (float) (v[j] + (x - j) * (v[j + 1] - v[j]));
        };
        float best = std::max (at (x0), at (x1));
        const int lastKnot = (int) std::min ((double) lastBin, std::ceil (x1) - 1.0);   // knots strictly inside
        for (int k = (int) std::floor (x0) + 1; k <= lastKnot; ++k)
            best = std::max (best, v[k]);
        return best;
    }

    void sample (const double* freqs, int num, float* out, bool raw) const noexcept
    {
        if (out == nullptr || num <= 0) return;
        const double tilt = raw ? 0.0 : active.tiltDbPerOct;
        const float* curve = raw ? rawPower.data() : (active.peakHold ? held : display).data();
        for (int i = 0; i < num; ++i)
        {
            const double f = freqs != nullptr ? freqs[i] : 0.0;
            if (! prepared || ! (f > 0.0) || f > topHz)
            {
                out[i] = kFloorDb;
                continue;
            }
            // the point's cell: half-way to its neighbours on a log axis (mirrored at the ends)
            double lo = f, hi = f;
            if (num > 1)
            {
                const double prev = i > 0 ? freqs[i - 1] : f * f / freqs[i + 1];
                const double next = i + 1 < num ? freqs[i + 1] : f * f / freqs[i - 1];
                if (prev > 0.0 && prev < f) lo = std::sqrt (prev * f);
                if (next > f && std::isfinite (next)) hi = std::sqrt (next * f);
            }
            const double x0 = lo / binHz, x1 = std::min (hi, topHz) / binHz;
            const float level = raw ? toDb (cellMax (curve, x0, x1)) : cellMax (curve, x0, x1);
            out[i] = level + (float) (tilt * std::log2 (f / kTiltPivotHz));
        }
    }

    //==================================================================================================================
    void analyseResonances() noexcept
    {
        numPeaks = 0;
        if (avgSeconds < kResWarmupSeconds || lowAvgSeconds < kResWarmupSeconds || ! (avgWeight > 0.0) || ! (lowAvgWeight > 0.0))
            return;
        prefixSum (avg, avgPrefix, lastBin);
        const int lowLast = (int) lowAvg.size() - 1;
        prefixSum (lowAvg, lowAvgPrefix, lowLast);
        const double lowBinHz = lowRate / (1 << kLowOrder);
        const double fLow = std::max (kResLowHz, 4.0 * lowBinHz), fHigh = std::min ({ kResHighHz, 0.45 * fa, topHz });
        if (fHigh <= 2.0 * fLow) return;
        const int g = std::min (kMaxGrid, (int) std::floor (std::log2 (fHigh / fLow) * kGridPerOct) + 1);
        const auto gridHz = [fLow] (double x) { return fLow * std::exp2 (x / kGridPerOct); };

        // level on the grid (1/24-octave band means of the bias-corrected averages, as densities) and its running
        // median over +-1 octave
        const double halfRatio = std::exp2 (0.5 * kResSmoothingOct);
        for (int i = 0; i < g; ++i)
        {
            const double f = gridHz (i);
            const bool low = f < kResCrossoverHz;
            const double bw = low ? lowBinHz : binHz;
            double lo, hi;
            band (f / bw, halfRatio, lo, hi);
            const double mean = low ? bandMean (lowAvg.data(), lowAvgPrefix.data(), lo, hi, lowLast) / lowAvgWeight
                                    : bandMean (avg.data(), avgPrefix.data(), lo, hi, lastBin) / avgWeight;
            gridDb[(size_t) i] = toDb (powerScale * mean / bw);
        }
        for (int i = 0; i < g; ++i)
        {
            const int h = std::min ({ kGridPerOct, i, g - 1 - i });   // symmetric: unbiased on a slope
            std::copy (gridDb.begin() + (i - h), gridDb.begin() + (i + h + 1), medianScratch.begin());
            std::nth_element (medianScratch.begin(), medianScratch.begin() + h, medianScratch.begin() + (2 * h + 1));
            gridBase[(size_t) i] = medianScratch[(size_t) h];
        }
        const auto prom = [this] (int i) { return (double) gridDb[(size_t) i] - gridBase[(size_t) i]; };

        int numCandidates = 0;
        for (int i = 1; i + 1 < g && numCandidates < kMaxCandidates; ++i)
        {
            const double pr = prom (i);
            if (pr < kMinCandidateDb || ! (pr > prom (i - 1) && pr >= prom (i + 1))) continue;
            if (gridDb[(size_t) i] < kFloorDb + 40.0f) continue;   // nothing to cut in near-silence

            // half-prominence points, within an octave on each side
            const double half = 0.5 * pr;
            int j = i;
            while (j > 0 && i - j < kGridPerOct && prom (j) > half) --j;
            int k = i;
            while (k + 1 < g && k - i < kGridPerOct && prom (k) > half) ++k;
            if (prom (j) > half || prom (k) > half) continue;   // not a narrow peak
            const double xl = j + (half - prom (j)) / (prom (j + 1) - prom (j));
            const double xr = k - 1 + (prom (k - 1) - half) / (prom (k - 1) - prom (k));
            const double fl = gridHz (xl), fh = gridHz (xr);
            const double q = std::sqrt (fl * fh) / std::max (1.0e-9, fh - fl);
            if (q < kMinResonanceQ) continue;

            // vertex of the parabola through the level at i - 1, i, i + 1
            const double l0 = gridDb[(size_t) i - 1], l1 = gridDb[(size_t) i], l2 = gridDb[(size_t) i + 1];
            const double curv = l0 - 2.0 * l1 + l2;
            const double d = curv < 0.0 ? std::clamp (0.5 * (l0 - l2) / curv, -0.5, 0.5) : 0.0;
            const double top = l1 - 0.25 * (l0 - l2) * d;
            candidates[(size_t) numCandidates++] = Peak { gridHz (i + d), 0.0f, (float) (top - gridBase[(size_t) i]), (float) q };
        }

        std::sort (candidates.begin(), candidates.begin() + numCandidates,
                   [] (const Peak& a, const Peak& b) { return a.prominenceDb > b.prominenceDb; });
        for (int c = 0; c < numCandidates && numPeaks < kMaxPeaks; ++c)
        {
            bool clear = true;
            for (int a = 0; a < numPeaks && clear; ++a)
                clear = std::abs (std::log2 (candidates[(size_t) c].freq / peaks[(size_t) a].freq)) >= kPeakSeparationOct;
            if (clear) peaks[(size_t) numPeaks++] = candidates[(size_t) c];
        }
    }

    //==================================================================================================================
    double fs = 48000.0, fa = 48000.0, topHz = 24000.0, lowRate = 6000.0, binHz = 48000.0 / (1 << kMinOrder);
    int orderOffset = 0, maxOrder = kMinOrder, frameSize = 1 << kMinOrder, hopSize = frameSize / 4, lastBin = frameSize / 2, bandLast = lastBin;
    bool prepared = false, displayActive = false;
    AnalyzerSettings requested, active;
    double norm = 0.0, powerScale = 0.0, avgCoef = 0.0, lag = 0.0;

    std::vector<HalfBand> mainStages, lowStages;
    std::vector<RealFft<float>> ffts;
    std::vector<float> ring, window, frame, spectrum;
    uint64_t ringMask = 0;
    int64_t written = 0, nextFrameEnd = 0, analysedAt = 0;

    std::vector<double> power, recent, residual, avg, nowMean, recentMean;
    std::vector<float> tonal, peakWeight, skirt;
    std::vector<double> prefix, recentPrefix, residualPrefix, avgPrefix;
    std::vector<float> rawPower, display, held;
    double avgWeight = 0.0, avgSeconds = 0.0;

    // the resonance finder's low band
    RealFft<float> lowFft;
    std::vector<float> lowRing, lowWindow, lowFrame, lowSpectrum;
    std::vector<double> lowAvg, lowAvgPrefix;
    int64_t lowWritten = 0, nextLowEnd = 0;
    double lowNorm = 0.0, lowAvgCoef = 0.0, lowAvgWeight = 0.0, lowAvgSeconds = 0.0;

    std::array<float, kMaxGrid> gridDb {}, gridBase {};
    std::array<float, 2 * kGridPerOct + 1> medianScratch {};
    std::array<Peak, kMaxCandidates> candidates {};
    std::array<Peak, kMaxPeaks> peaks {};
    int numPeaks = 0;
};
} // namespace vernier::dsp
