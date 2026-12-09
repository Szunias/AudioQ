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
// Levels (dB) are 10 log10 of a calibrated power: a sine of peak amplitude A reads 20 log10 A (a full-scale sine
// reads 0 dB) at any frequency; broadband content reads twice its power within a 3-bin bandwidth (white noise of
// RMS s reads 10 log10 (12 s^2 / N)), so noise sits 3 dB lower per FFT order, as on any sine-calibrated analyser.
//
// Per frame (N = 2^fftOrder samples, hop N/4: 75 % overlap, Welch 1967):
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
//     1.25 bins = 7.3 Hz at order 13 and 48 kHz, but 59 Hz at order 12 and 192 kHz).
//  3. Peak-preserving fractional-octave smoothing. A plain band mean over [f 2^-s/2, f 2^s/2] (Hatziantoniou and
//     Mourjopoulos, "Generalized fractional-octave smoothing of audio and acoustic responses", JAES 2000) keeps
//     broadband levels but dilutes a tone by 3 / (band width in bins). So the spectrum is split as in a
//     deterministic plus stochastic model (Serra and Smith, SMS, 1990): a bin is tonal when its 3-bin mean stands
//     above the mean of its surroundings (the bins 3 .. 8 away on both sides; a tone's 3-bin readings stay within
//     +-2 bins), by 8 .. 14 dB on a short average of the power (3 frames) or by 16 .. 22 dB in the current frame
//     (a moving tone); the weight w fades in over each range (smoothstep) and the larger one counts. On
//     Hann-windowed noise (neighbouring bins correlate by -2/3, so tails are heavy) a single frame exceeds 14 dB
//     with p = 3e-6 per bin and the 3-frame average exceeds 8 dB with p = 7e-6 and 10 dB with p < 2e-7 (measured),
//     so noise keeps its band mean even where a display point spans a thousand bins. The reading is
//     band + w max(0, narrow - band): tones keep their calibrated level at any smoothing. renderRaw's band is the
//     band's whole power (a tone also lifts its band: what EQ match and collisions need); render's band is the
//     residual: every bin within 8 bins of a tone (its main lobe and the Hann sidelobes down to -66 dB) is
//     replaced, by the tone's weight, with the quieter of its two far surroundings (the bins 9 .. 20 away on
//     each side; the quieter one, so a neighbouring tone on one side does not leak in). The display so draws a
//     tone as a clean line over the true floor instead of over a smoothing skirt of its own leakage: 23 Hz
//     beside a full-scale tone (order 15, 1/6 octave) it reads -86 dB, against -63 dB with only the main lobe
//     replaced and -33 dB with nothing replaced (measured).
//  4. Display ballistics, per bin in dB: D = max(D - decay * elapsed, new frame); peak hold H = max(H, D).
// render() / renderRaw() take, for each requested point, the largest value of the interpolated per-bin curve over
// the point's cell (half-way to its neighbours on a log axis), so a tone between sparse display points is not
// missed; the display adds the tilt tiltDbPerOct * log2(f / 1 kHz).
//
// Resonances: an exponentially averaged power spectrum (time constant 1 s: persistent peaks, not transients) is
// read on a 1/48-octave grid with 1/24-octave smoothing, every 0.1 s of audio; the baseline is a running median
// over one octave (a 1-octave smoothing that ignores the narrow peaks it is meant to measure). Peaks are local
// maxima of the prominence (level - baseline) whose half-prominence points lie within an octave on both sides;
// their Q is sqrt(f_lo f_hi) / (f_hi - f_lo): for VERNIER's bell (u^2 + u A/Q + 1) / (u^2 + u / (A Q) + 1) the
// half-gain points in dB satisfy |1/w - w| = 1/Q for any gain, so a bell with that Q covers the peak. Peaks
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
    static constexpr int kMinOrder = 10;             // 1024 points
    static constexpr int kMaxOrder = 16;             // 65536 points
    static constexpr float kFloorDb = -180.0f;       // the reading of silence (and of anything quieter)
    static constexpr double kTiltPivotHz = 1000.0;   // the display tilt turns around 1 kHz

    /** Allocates every buffer (and one FFT per order kMinOrder .. maxFftOrder) and resets. */
    void prepare (double sampleRate, int maxFftOrder)
    {
        fs = std::isfinite (sampleRate) && sampleRate > 0.0 ? sampleRate : 48000.0;
        maxOrder = std::clamp (maxFftOrder, kMinOrder, kMaxOrder);
        const size_t nMax = (size_t) 1 << maxOrder, bins = nMax / 2 + 1;

        ffts.assign ((size_t) (maxOrder - kMinOrder + 1), RealFft<float> {});
        for (int o = kMinOrder; o <= maxOrder; ++o)
            ffts[(size_t) (o - kMinOrder)].prepare (o);

        ring.assign (2 * nMax, 0.0f);   // holds a full frame at the largest order plus as much again of backlog
        ringMask = (uint64_t) ring.size() - 1;
        window.assign (nMax, 0.0f);
        frame.assign (nMax, 0.0f);
        spectrum.assign (nMax + 2, 0.0f);
        for (auto* v : { &power, &recent, &residual, &avg })
            v->assign (bins, 0.0);
        tonal.assign (bins, 0.0f);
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
        const int keep = std::min (n, (int) ring.size());   // older samples would be overwritten before use
        written += n - keep;
        for (int i = n - keep; i < n; ++i)
        {
            float x = mono[i];
            x = std::isfinite (x) ? std::clamp (x, -kMaxSample, kMaxSample) : 0.0f;
            ring[(size_t) ((uint64_t) written & ringMask)] = std::abs (x) < 1.0e-30f ? 0.0f : x;
            ++written;
        }
    }

    /** Applies the display decay for the elapsed time, then computes a frame for every hop of pushed audio still
        in the ring (if the caller fell behind by more than the ring, the oldest frames are skipped). True when
        anything shown may have changed. */
    bool update (double elapsedSeconds) noexcept
    {
        if (! prepared) return false;
        bool changed = false;

        const double dt = std::isfinite (elapsedSeconds) ? std::clamp (elapsedSeconds, 0.0, 60.0) : 0.0;
        if (displayActive && dt > 0.0 && active.decayDbPerSec > 0.0)
        {
            const float drop = (float) (active.decayDbPerSec * dt);
            bool any = false;
            for (int k = 0; k <= lastBin; ++k)
            {
                display[(size_t) k] = std::max (kFloorDb, display[(size_t) k] - drop);
                any = any || display[(size_t) k] > kFloorDb;
            }
            displayActive = any;
            changed = true;
        }

        const int64_t oldest = written - (int64_t) ring.size();
        if (nextFrameEnd - frameSize < oldest)
            nextFrameEnd += (oldest - (nextFrameEnd - frameSize) + hopSize - 1) / hopSize * hopSize;
        int frames = 0;
        for (; nextFrameEnd <= written; nextFrameEnd += hopSize, ++frames)
            processFrame (nextFrameEnd);
        if (frames > 0)
        {
            changed = true;
            if (sinceAnalysis >= (int64_t) (kResIntervalSeconds * fs))
            {
                analyseResonances();
                sinceAnalysis = 0;
            }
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
        written = 0;
        nextFrameEnd = hopSize;
        clearSpectra();
    }

private:
    static constexpr float kMaxSample = 1.0e6f;
    // tonality (step 3): power ratios of the 3-bin mean over the mean of the bins 3 .. 8 away
    static constexpr int kRingInner = 3, kRingOuter = 8;
    static constexpr int kSkirt = 8, kFarOuter = 20;   // a tone's skirt (+-8 bins) and its far surroundings (9 .. 20)
    static constexpr double kRecentCoef = 1.0 / 3.0;                     // the short average (about 3 frames)
    static constexpr double kSteadyLow = 6.30957, kSteadyHigh = 25.1189;     //  8 .. 14 dB on the short average
    static constexpr double kInstantLow = 39.8107, kInstantHigh = 158.489;   // 16 .. 22 dB in the current frame
    // resonance finder
    static constexpr int kGridPerOct = 48, kMaxGrid = 512, kMaxPeaks = 32, kMaxCandidates = kMaxGrid / 2;
    static constexpr double kResLowHz = 20.0, kResHighHz = 20000.0, kResSmoothingOct = 1.0 / 24.0;
    static constexpr double kResTauSeconds = 1.0, kResIntervalSeconds = 0.1;
    static constexpr double kMinCandidateDb = 3.0, kMinResonanceQ = 2.0, kPeakSeparationOct = 1.0 / 6.0;

    static AnalyzerSettings sanitise (AnalyzerSettings s, int maxOrderAllowed) noexcept
    {
        const AnalyzerSettings d;
        s.fftOrder = std::clamp (s.fftOrder, kMinOrder, maxOrderAllowed);
        s.tiltDbPerOct = std::isfinite (s.tiltDbPerOct) ? std::clamp (s.tiltDbPerOct, -12.0, 12.0) : d.tiltDbPerOct;
        s.smoothingOct = std::isfinite (s.smoothingOct) ? std::clamp (s.smoothingOct, 0.0, 2.0) : d.smoothingOct;
        s.decayDbPerSec = std::isfinite (s.decayDbPerSec) ? std::clamp (s.decayDbPerSec, 0.0, 2000.0) : d.decayDbPerSec;
        return s;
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
        order = active.fftOrder;
        frameSize = 1 << order;
        hopSize = frameSize / 4;
        lastBin = frameSize / 2;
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
        avgCoef = 1.0 - std::exp (-hopSize / (fs * kResTauSeconds));
        nextFrameEnd = std::max ((int64_t) hopSize, written);   // the next update shows the newest audio
        clearSpectra();
    }

    void clearSpectra() noexcept
    {
        std::fill (rawPower.begin(), rawPower.end(), 0.0f);
        std::fill (display.begin(), display.end(), kFloorDb);
        std::fill (held.begin(), held.end(), kFloorDb);
        std::fill (recent.begin(), recent.end(), 0.0);
        std::fill (avg.begin(), avg.end(), 0.0);
        numPeaks = 0;
        sinceAnalysis = 0;
        displayActive = false;
    }

    //==================================================================================================================
    // per-bin densities: bin k covers [k - 0.5, k + 0.5); c is the prefix sum of p (c[0] = 0, c[k + 1] = sum p_0..k)

    void prefixSum (const std::vector<double>& p, std::vector<double>& c) const noexcept
    {
        c[0] = 0.0;
        for (int k = 0; k <= lastBin; ++k)
            c[(size_t) k + 1] = c[(size_t) k] + p[(size_t) k];
    }

    /** Sum of the bins a .. b (clamped to the spectrum) and how many there are. */
    double binSum (const double* c, int a, int b, int& count) const noexcept
    {
        a = std::max (a, 0);
        b = std::min (b, lastBin);
        count = std::max (0, b - a + 1);
        return count > 0 ? c[b + 1] - c[a] : 0.0;
    }

    /** Mean of the 3 bins around k (the narrowband reading, before scaling) and of the bins 3 .. 8 away. */
    void localMeans (const double* c, int k, double& centre, double& around) const noexcept
    {
        int n0, n1, n2;
        centre = std::max (0.0, binSum (c, k - 1, k + 1, n0)) / std::max (1, n0);
        const double ringSum = binSum (c, k - kRingOuter, k - kRingInner, n1) + binSum (c, k + kRingInner, k + kRingOuter, n2);
        around = std::max (0.0, ringSum) / std::max (1, n1 + n2);
    }

    /** Integral of the density from -0.5 to y. */
    double integral (const double* p, const double* c, double y) const noexcept
    {
        const double u = std::clamp (y + 0.5, 0.0, (double) lastBin + 1.0);
        const int j = std::min (lastBin, (int) u);
        return c[j] + (u - j) * p[j];
    }

    /** Mean density over [a, b], clamped to the spectrum. */
    double bandMean (const double* p, const double* c, double a, double b) const noexcept
    {
        a = std::max (-0.5, a);
        b = std::min (lastBin + 0.5, b);
        if (b - a <= 1.0e-9) return p[std::clamp ((int) std::lround (a), 0, lastBin)];
        return std::max (0.0, integral (p, c, b) - integral (p, c, a)) / (b - a);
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
        ffts[(size_t) (order - kMinOrder)].forward (frame.data(), spectrum.data());
        for (int k = 0; k <= lastBin; ++k)
        {
            const double re = spectrum[(size_t) (2 * k)], im = spectrum[(size_t) (2 * k + 1)];
            const double pk = norm * (re * re + im * im);
            power[(size_t) k] = pk;
            // the short average (tonality) and the resonance finder's long one, flushed so that a long silence
            // does not end in denormals
            double& r = recent[(size_t) k];
            r += kRecentCoef * (pk - r);
            if (r < 1.0e-30) r = 0.0;
            double& a = avg[(size_t) k];
            a += avgCoef * (pk - a);
            if (a < 1.0e-30) a = 0.0;
        }
        prefixSum (power, prefix);
        prefixSum (recent, recentPrefix);
        smoothFrame();
        sinceAnalysis += hopSize;
    }

    /** Steps 2 .. 4 of the header: the raw (band energy) and display (residual floor) readings of this frame. */
    void smoothFrame() noexcept
    {
        const double* p = power.data();
        const double* c = prefix.data();

        // tonality of every bin (the larger of the steady and the current-frame rule), and each tone's skirt: its
        // weight spread over +-kSkirt bins
        std::fill (skirt.begin(), skirt.begin() + lastBin + 1, 0.0f);
        for (int k = 0; k <= lastBin; ++k)
        {
            double nowMean, nowAround, recentMean, recentAround;
            localMeans (c, k, nowMean, nowAround);
            localMeans (recentPrefix.data(), k, recentMean, recentAround);
            const float w = (float) std::max (tonalWeight (recentMean, recentAround, kSteadyLow, kSteadyHigh),
                                              tonalWeight (nowMean, nowAround, kInstantLow, kInstantHigh));
            tonal[(size_t) k] = w;
            if (w > 0.0f)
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
                const double left = binSum (c, k - kFarOuter, k - kSkirt - 1, nl), right = binSum (c, k + kSkirt + 1, k + kFarOuter, nr);
                const double far = nl > 0 && nr > 0 ? std::min (left / nl, right / nr) : (nl > 0 ? left / nl : (nr > 0 ? right / nr : p[k]));
                r -= s * std::max (0.0, p[k] - std::max (0.0, far));
            }
            residual[(size_t) k] = r;
        }
        prefixSum (residual, residualPrefix);

        const double halfRatio = std::exp2 (0.5 * active.smoothingOct);
        bool any = false;
        for (int k = 0; k <= lastBin; ++k)
        {
            double lo, hi;
            band (k, halfRatio, lo, hi);
            int n3;
            const double nb = powerScale * std::max (0.0, binSum (c, k - 1, k + 1, n3)) / std::max (1, n3), w = tonal[(size_t) k];
            const double energy = powerScale * bandMean (p, c, lo, hi);
            const double floorLevel = powerScale * bandMean (residual.data(), residualPrefix.data(), lo, hi);
            rawPower[(size_t) k] = (float) (energy + w * std::max (0.0, nb - energy));

            const float db = toDb (floorLevel + w * std::max (0.0, nb - floorLevel));
            float& d = display[(size_t) k];
            d = std::max (d, db);
            any = any || d > kFloorDb;
            if (active.peakHold)
                held[(size_t) k] = std::max (held[(size_t) k], d);
        }
        displayActive = displayActive || any;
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
        const double nyquist = 0.5 * fs, binHz = fs / frameSize;
        const double tilt = raw ? 0.0 : active.tiltDbPerOct;
        const float* curve = raw ? rawPower.data() : (active.peakHold ? held : display).data();
        for (int i = 0; i < num; ++i)
        {
            const double f = freqs != nullptr ? freqs[i] : 0.0;
            if (! prepared || ! (f > 0.0) || f > nyquist)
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
            const double x0 = lo / binHz, x1 = std::min (hi, nyquist) / binHz;
            const float level = raw ? toDb (cellMax (curve, x0, x1)) : cellMax (curve, x0, x1);
            out[i] = level + (float) (tilt * std::log2 (f / kTiltPivotHz));
        }
    }

    //==================================================================================================================
    void analyseResonances() noexcept
    {
        numPeaks = 0;
        prefixSum (avg, avgPrefix);
        const double binHz = fs / frameSize;
        const double fLow = std::max (kResLowHz, 4.0 * binHz), fHigh = std::min (kResHighHz, 0.45 * fs);
        if (fHigh <= 2.0 * fLow) return;
        const int g = std::min (kMaxGrid, (int) std::floor (std::log2 (fHigh / fLow) * kGridPerOct) + 1);
        const auto gridHz = [fLow] (double x) { return fLow * std::exp2 (x / kGridPerOct); };

        // level on the grid (1/24-octave band means of the average) and its 1-octave running median
        const double halfRatio = std::exp2 (0.5 * kResSmoothingOct);
        for (int i = 0; i < g; ++i)
        {
            double lo, hi;
            band (gridHz (i) / binHz, halfRatio, lo, hi);
            gridDb[(size_t) i] = toDb (powerScale * bandMean (avg.data(), avgPrefix.data(), lo, hi));
        }
        for (int i = 0; i < g; ++i)
        {
            const int h = std::min ({ kGridPerOct / 2, i, g - 1 - i });   // symmetric: unbiased on a slope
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
    double fs = 48000.0;
    int maxOrder = kMinOrder, order = kMinOrder, frameSize = 1 << kMinOrder, hopSize = frameSize / 4, lastBin = frameSize / 2;
    bool prepared = false, displayActive = false;
    AnalyzerSettings requested, active;
    double norm = 0.0, powerScale = 0.0, avgCoef = 0.0;

    std::vector<RealFft<float>> ffts;
    std::vector<float> ring, window, frame, spectrum;
    uint64_t ringMask = 0;
    int64_t written = 0, nextFrameEnd = 0, sinceAnalysis = 0;

    std::vector<double> power, recent, residual, avg;
    std::vector<float> tonal, skirt;
    std::vector<double> prefix, recentPrefix, residualPrefix, avgPrefix;
    std::vector<float> rawPower, display, held;

    std::array<float, kMaxGrid> gridDb {}, gridBase {};
    std::array<float, kGridPerOct + 1> medianScratch {};
    std::array<Peak, kMaxCandidates> candidates {};
    std::array<Peak, kMaxPeaks> peaks {};
    int numPeaks = 0;
};
} // namespace vernier::dsp
