#pragma once

#include <juce_dsp/juce_dsp.h>
#include <atomic>
#include <vector>

/**
    Coarse offset finder (GCC-PHAT).

    Finds gross misalignment between the reference and the bleed it causes in
    the mic, such as DAW record-offset errors, which are far beyond what the
    adaptive filter models. The audio thread captures a few seconds of mic and
    reference, decimated to ~12 kHz, while the reference is active. A background
    thread then computes the phase-transform-weighted cross-correlation and
    reports the lag of its peak with a peak-to-sidelobe ratio.

    Threading: push() is audio thread (wait-free); arm()/cancel()/status() and
    analyse() are other threads.  The capture buffers are only read after the
    audio thread has published "captured".
*/
class OffsetFinder
{
public:
    enum class Stage : int { idle = 0, capturing, analysing, found, notFound };

    struct Status
    {
        Stage  stage    = Stage::idle;
        float  progress = 0.0f;   // capture progress 0..1
        double lagMs    = 0.0;    // bleed arrival relative to the reference (+ = bleed later)
        double psrDb    = 0.0;    // peak-to-sidelobe ratio
    };

    static constexpr double kCaptureSeconds = 6.0;
    static constexpr double kMaxActiveWait  = 15.0;
    static constexpr double kMinLagMs = -10.0, kMaxLagMs = 500.0;

    void prepare (double sampleRate)
    {
        const juce::ScopedLock sl (bufferLock);   // analyse() copies the buffers under the same lock
        sr = sampleRate;
        decim = juce::jmax (1, (int) std::floor (sr / 12000.0));
        srd = sr / decim;
        capLen = (int) std::ceil (kCaptureSeconds * srd);
        mic.assign ((size_t) capLen, 0.0f);
        ref.assign ((size_t) capLen, 0.0f);

        // 31-tap windowed-sinc lowpass at 0.45 * srd
        const int taps = 31;
        lp.assign ((size_t) taps, 0.0f);
        const double fc = 0.45 * srd / sr;
        double sum = 0.0;
        for (int i = 0; i < taps; ++i)
        {
            const double x = i - (taps - 1) * 0.5;
            const double s = std::abs (x) < 1e-9 ? 2.0 * fc : std::sin (2.0 * juce::MathConstants<double>::pi * fc * x) / (juce::MathConstants<double>::pi * x);
            const double w = 0.5 - 0.5 * std::cos (2.0 * juce::MathConstants<double>::pi * (i + 0.5) / taps);
            lp[(size_t) i] = (float) (s * w);
            sum += s * w;
        }
        for (auto& v : lp) v = (float) (v / sum);
        histMic.assign ((size_t) taps, 0.0f);
        histRef.assign ((size_t) taps, 0.0f);

        stage.store ((int) Stage::idle);
        writeIdx = 0;
    }

    /** Any thread: start a capture. */
    void arm() noexcept
    {
        if (stage.load() == (int) Stage::capturing || stage.load() == (int) Stage::analysing) return;
        armRequest.store (true);
    }

    void cancel() noexcept
    {
        armRequest.store (false);
        stage.store ((int) Stage::idle);
    }

    /** Audio thread: raw (undelayed) mic and reference. */
    void push (const float* m, const float* r, int n, bool refActive) noexcept
    {
        if (armRequest.exchange (false))
        {
            writeIdx = 0;
            phase = 0;
            waited = 0;
            stage.store ((int) Stage::capturing);
        }

        if (stage.load() != (int) Stage::capturing)
            return;

        const int taps = (int) lp.size();
        for (int i = 0; i < n; ++i)
        {
            // shift history (short FIR, cheap)
            for (int t = taps - 1; t > 0; --t)
            {
                histMic[(size_t) t] = histMic[(size_t) t - 1];
                histRef[(size_t) t] = histRef[(size_t) t - 1];
            }
            histMic[0] = m[i];
            histRef[0] = r[i];

            if (++phase < decim)
                continue;
            phase = 0;

            if (++waited > (int) (kMaxActiveWait * srd) + capLen)
            {
                stage.store ((int) Stage::notFound);
                return;
            }

            if (! refActive)
                continue;

            float am = 0.0f, ar = 0.0f;
            for (int t = 0; t < taps; ++t)
            {
                am += lp[(size_t) t] * histMic[(size_t) t];
                ar += lp[(size_t) t] * histRef[(size_t) t];
            }
            mic[(size_t) writeIdx] = am;
            ref[(size_t) writeIdx] = ar;
            progress.store ((float) writeIdx / (float) capLen);

            if (++writeIdx >= capLen)
            {
                stage.store ((int) Stage::analysing);
                return;
            }
        }
    }

    /** True when a capture is waiting for analyse(). */
    bool needsAnalysis() const noexcept { return stage.load() == (int) Stage::analysing; }

    /** Background thread: GCC-PHAT over the captured buffers. */
    void analyse()
    {
        // Snapshot the capture under the lock (prepare() may reallocate it); the FFTs run outside.
        int order = 1, n = 2;
        double rateD = 1.0;
        std::vector<float> a, b;
        {
            const juce::ScopedLock sl (bufferLock);
            if (stage.load() != (int) Stage::analysing)
                return;
            rateD = srd;
            while ((1 << order) < 2 * capLen) ++order;
            n = 1 << order;
            a.assign ((size_t) n * 2, 0.0f);
            b.assign ((size_t) n * 2, 0.0f);
            std::copy (mic.begin(), mic.end(), a.begin());
            std::copy (ref.begin(), ref.end(), b.begin());
        }
        juce::dsp::FFT fft (order);
        fft.performRealOnlyForwardTransform (a.data(), true);
        fft.performRealOnlyForwardTransform (b.data(), true);

        // R = M * conj(X) / |M * conj(X)|
        for (int k = 0; k <= n / 2; ++k)
        {
            const float mr = a[(size_t) (2 * k)], mi = a[(size_t) (2 * k + 1)];
            const float xr = b[(size_t) (2 * k)], xi = b[(size_t) (2 * k + 1)];
            float cr = mr * xr + mi * xi;
            float ci = mi * xr - mr * xi;
            const float mag = std::sqrt (cr * cr + ci * ci) + 1.0e-20f;
            a[(size_t) (2 * k)] = cr / mag;
            a[(size_t) (2 * k + 1)] = ci / mag;
        }
        fft.performRealOnlyInverseTransform (a.data());

        const int minLag = (int) std::floor (kMinLagMs * 0.001 * rateD);
        const int maxLag = (int) std::ceil (kMaxLagMs * 0.001 * rateD);
        auto at = [&] (int lag) { return a[(size_t) ((lag % n + n) % n)]; };

        int best = 0;
        float bestV = -1.0e30f;
        for (int lag = minLag; lag <= maxLag; ++lag)
            if (at (lag) > bestV) { bestV = at (lag); best = lag; }

        double frac = 0.0;
        {
            const double ym = at (best - 1), y0 = at (best), yp = at (best + 1);
            const double den = ym - 2.0 * y0 + yp;
            if (std::abs (den) > 1.0e-12)
                frac = juce::jlimit (-0.5, 0.5, 0.5 * (ym - yp) / den);
        }

        // Peak-to-sidelobe ratio. Room reflections arrive after the direct path and correlate with
        // the reference too, so the window right after the peak (early reflections, 30 ms) is not
        // counted as a rival; before the peak only +-2 ms is excluded.
        const int exclBefore = (int) std::ceil (0.002 * rateD);
        const int exclAfter  = (int) std::ceil (0.030 * rateD);
        double side = 0.0;
        for (int lag = minLag; lag <= maxLag; ++lag)
            if (lag < best - exclBefore || lag > best + exclAfter)
                side = juce::jmax (side, (double) std::abs (at (lag)));

        const double psr = 20.0 * std::log10 (std::abs ((double) bestV) / juce::jmax (side, 1.0e-12));
        // Publish only if nobody cancelled, re-armed or re-prepared meanwhile.
        int expected = (int) Stage::analysing;
        const int result = (int) (psr > 6.0 ? Stage::found : Stage::notFound);
        if (stage.load() == expected)
        {
            resultLagMs.store ((best + frac) / rateD * 1000.0);
            resultPsr.store (psr);
        }
        stage.compare_exchange_strong (expected, result);
    }

    Status getStatus() const noexcept
    {
        Status s;
        s.stage = (Stage) stage.load();
        s.progress = progress.load();
        s.lagMs = resultLagMs.load();
        s.psrDb = resultPsr.load();
        return s;
    }

private:
    double sr = 48000.0, srd = 12000.0;
    int decim = 4, capLen = 1, writeIdx = 0, phase = 0, waited = 0;
    std::vector<float> mic, ref, lp, histMic, histRef;
    std::atomic<int> stage { (int) Stage::idle };
    juce::CriticalSection bufferLock;   // prepare() vs analyse(); never taken by push()
    std::atomic<bool> armRequest { false };
    std::atomic<float> progress { 0.0f };
    std::atomic<double> resultLagMs { 0.0 }, resultPsr { 0.0 };
};
