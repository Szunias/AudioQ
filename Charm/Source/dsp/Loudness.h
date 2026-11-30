#pragma once

#include "Common.h"
#include <atomic>
#include <cmath>
#include <vector>

/**
    CHARM loudness: ITU-R BS.1770 short-term loudness meter and loudness-matching auto-gain.

    LoudnessMeter
      K-weighting = pre-filter (high shelf, +4 dB) followed by the RLB high-pass, evaluated in double
      precision. Coefficients are derived for any sample rate from the fs-independent parameterisation
      of the two analog prototypes (bilinear transform pre-warped at f0):
          shelf: f0 = 1681.974 Hz, G = +3.99984 dB, Q = 0.7071752   (Vb = Vh^0.49967)
          RLB  : f0 =   38.1355 Hz,                 Q = 0.5003270   (numerator 1, -2, 1)
      At 48 kHz this reproduces the coefficient tables of BS.1770-4 exactly (to double rounding). The RLB
      numerator is scaled so that its pass-band gain equals that of the 48 kHz reference at every rate
      (an unscaled 1,-2,1 numerator would drift by up to a few hundredths of a dB away from 48 kHz).

      Loudness = -0.691 + 10 log10 (sum over channels of the K-weighted mean square), channel weight 1.0
      for L and R, over a sliding window (default 400 ms). The window is kept as 10 ms partial sums, so the
      reading updates every 10 ms and never drifts (no running add/subtract accumulator).

      Reference readings (BS.1770 / EBU Tech 3341 conventions):
          1 kHz sine, -20 dBFS, ONE channel (or processMono)      -> -23.0 LUFS
          1 kHz sine, -23 dBFS, BOTH channels                     -> -23.0 LUFS
          1 kHz sine, -20 dBFS, BOTH channels                     -> -20.0 LUFS (powers of L and R add)

      Real-time safe: prepare() allocates, process*() never allocates or locks. shortTermLufs() may be
      read from any thread (atomic).

    AutoGain
      Make-up gain that keeps the output as loud as the input: target = clamp (inLufs - outLufs, +-12 dB),
      where outLufs is the loudness of the processed signal BEFORE this gain is applied (open loop, no
      feedback through the meter). The gain moves towards the target with a one-pole in the dB domain
      (tau 1.5 s, sample-accurate for any block size) and is frozen (held) while the input is below
      -50 LUFS, so tails and pauses never pump the gain. Audio-thread only, no allocation.
*/
namespace charm
{
class LoudnessMeter
{
public:
    static constexpr float kFloorLufs = -100.0f;   ///< reading for silence / before the first 10 ms

    struct Coeffs { double b0, b1, b2, a1, a2; };

    /** BS.1770 stage 1 (high shelf, head acoustic model) for sample rate fs. */
    static Coeffs preFilterCoeffs (double fs) noexcept
    {
        const double f0 = 1681.974450955533, G = 3.999843853973347, Q = 0.7071752369554196;
        const double K  = std::tan (kPiD * f0 / fs);
        const double Vh = std::pow (10.0, G / 20.0);
        const double Vb = std::pow (Vh, 0.4996667741545416);
        const double a0 = 1.0 + K / Q + K * K;
        return { (Vh + Vb * K / Q + K * K) / a0,
                 2.0 * (K * K - Vh) / a0,
                 (Vh - Vb * K / Q + K * K) / a0,
                 2.0 * (K * K - 1.0) / a0,
                 (1.0 - K / Q + K * K) / a0 };
    }

    /** BS.1770 stage 2 (RLB high-pass) for sample rate fs. */
    static Coeffs rlbCoeffs (double fs) noexcept
    {
        const double f0 = 38.13547087602444, Q = 0.5003270373238773;
        auto a0Of = [=] (double rate) { const double k = std::tan (kPiD * f0 / rate); return 1.0 + k / Q + k * k; };
        const double K  = std::tan (kPiD * f0 / fs);
        const double a0 = a0Of (fs);
        const double g  = a0Of (48000.0) / a0;      // == 1 at 48 kHz: pass-band gain of the reference filter
        return { g, -2.0 * g, g, 2.0 * (K * K - 1.0) / a0, (1.0 - K / Q + K * K) / a0 };
    }

    /** Linear magnitude of the complete K-weighting at hz (for tests / UI curves). */
    static double kWeightingMagnitude (double hz, double fs) noexcept
    {
        auto mag = [&] (const Coeffs& c)
        {
            const double w = 2.0 * kPiD * hz / fs;
            const double cr = std::cos (w), ci = -std::sin (w), c2r = std::cos (2 * w), c2i = -std::sin (2 * w);
            const double nr = c.b0 + c.b1 * cr + c.b2 * c2r, ni = c.b1 * ci + c.b2 * c2i;
            const double dr = 1.0 + c.a1 * cr + c.a2 * c2r, di = c.a1 * ci + c.a2 * c2i;
            return std::sqrt ((nr * nr + ni * ni) / (dr * dr + di * di));
        };
        return mag (preFilterCoeffs (fs)) * mag (rlbCoeffs (fs));
    }

    void prepare (double sampleRate, double windowSeconds = 0.4)
    {
        fs = sampleRate > 0 ? sampleRate : 48000.0;
        const Coeffs pre = preFilterCoeffs (fs), rlb = rlbCoeffs (fs);
        for (int ch = 0; ch < 2; ++ch) { stage1[ch].set (pre); stage2[ch].set (rlb); }

        chunkLen  = std::max (1, (int) std::lround (fs * 0.01));
        numChunks = std::max (1, (int) std::lround (std::max (0.01, windowSeconds) / 0.01));
        chunks.assign ((size_t) numChunks, 0.0);
        reset();
    }

    void reset() noexcept
    {
        for (int ch = 0; ch < 2; ++ch) { stage1[ch].reset(); stage2[ch].reset(); }
        std::fill (chunks.begin(), chunks.end(), 0.0);
        acc = 0.0; chunkPos = 0; head = 0; filled = 0; ms = 0.0;
        lufs.store (kFloorLufs, std::memory_order_relaxed);
    }

    /** Stereo block (L, R both K-weighted, powers summed). right == nullptr measures left as mono. */
    void process (const float* left, const float* right, int n) noexcept
    {
        if (right == nullptr) { processMono (left, n); return; }
        for (int i = 0; i < n; ++i)
        {
            const double l = stage2[0].process (stage1[0].process ((double) left[i]));
            const double r = stage2[1].process (stage1[1].process ((double) right[i]));
            acc += l * l + r * r;
            if (++chunkPos == chunkLen) completeChunk();
        }
    }

    /** Single-channel signal (one channel of weight 1.0). */
    void processMono (const float* x, int n) noexcept
    {
        for (int i = 0; i < n; ++i)
        {
            const double y = stage2[0].process (stage1[0].process ((double) x[i]));
            acc += y * y;
            if (++chunkPos == chunkLen) completeChunk();
        }
    }

    /** Loudness of the last window (LUFS); partial windows (start-up) average what has been seen. Thread-safe. */
    float shortTermLufs() const noexcept { return lufs.load (std::memory_order_relaxed); }

    /** K-weighted channel-summed mean square of the last window (audio thread). */
    double meanSquare() const noexcept { return ms; }

    double windowSeconds() const noexcept { return (double) numChunks * chunkLen / fs; }

    static float lufsFromMeanSquare (double meanSq) noexcept
    {
        if (! (meanSq > 1.0e-15)) return kFloorLufs;
        return std::max (kFloorLufs, (float) (-0.691 + 10.0 * std::log10 (meanSq)));
    }

private:
    static constexpr double kPiD = 3.14159265358979323846;

    struct Section   // transposed direct form II, double precision
    {
        double b0 = 1, b1 = 0, b2 = 0, a1 = 0, a2 = 0, z1 = 0, z2 = 0;
        void set (const Coeffs& c) noexcept { b0 = c.b0; b1 = c.b1; b2 = c.b2; a1 = c.a1; a2 = c.a2; }
        double process (double x) noexcept
        {
            const double y = b0 * x + z1;
            z1 = b1 * x - a1 * y + z2;
            z2 = b2 * x - a2 * y;
            return y;
        }
        void flush() noexcept
        {
            if (! (std::abs (z1) > 1.0e-30)) z1 = 0;   // also clears NaN
            if (! (std::abs (z2) > 1.0e-30)) z2 = 0;
        }
        void reset() noexcept { z1 = z2 = 0; }
    };

    void completeChunk() noexcept
    {
        if (! std::isfinite (acc)) { acc = 0; for (int ch = 0; ch < 2; ++ch) { stage1[ch].reset(); stage2[ch].reset(); } }
        for (int ch = 0; ch < 2; ++ch) { stage1[ch].flush(); stage2[ch].flush(); }

        chunks[(size_t) head] = acc;
        head = (head + 1) % numChunks;
        filled = std::min (filled + 1, numChunks);
        acc = 0.0;
        chunkPos = 0;

        double sum = 0.0;
        for (int c = 0; c < numChunks; ++c) sum += chunks[(size_t) c];
        ms = sum / ((double) filled * (double) chunkLen);
        lufs.store (lufsFromMeanSquare (ms), std::memory_order_relaxed);
    }

    double fs = 48000.0;
    Section stage1[2], stage2[2];
    std::vector<double> chunks;
    double acc = 0.0, ms = 0.0;
    int chunkLen = 480, numChunks = 40, chunkPos = 0, head = 0, filled = 0;
    std::atomic<float> lufs { kFloorLufs };
};

class AutoGain
{
public:
    /** blockSize is only the default for update() calls that do not pass numSamples. */
    void prepare (double sampleRate, int blockSize = 512) noexcept
    {
        fs = sampleRate > 0 ? sampleRate : 48000.0;
        defaultBlock = std::max (1, blockSize);
        reset();
    }

    void reset (float initialGainDb = 0.0f) noexcept
    {
        currentDb = targetGainDb = clampf (initialGainDb, -rangeDb, rangeDb);
        applied = dbToGain (currentDb);
        isFrozen = true;
    }

    void setTimeConstant (float seconds) noexcept   { tau = std::max (0.01f, seconds); }
    void setRange (float maxAbsDb) noexcept          { rangeDb = std::max (0.0f, maxAbsDb); }
    void setFreezeThreshold (float lufs) noexcept    { freezeLufs = lufs; }

    /** Call once per block with the current short-term readings (outLufs measured before this gain). */
    void update (float inLufs, float outLufs, int numSamples = 0) noexcept
    {
        const int n = numSamples > 0 ? numSamples : defaultBlock;
        if (! std::isfinite (inLufs) || ! std::isfinite (outLufs) || inLufs < freezeLufs)
        {
            isFrozen = true;     // hold the current gain through silence, tails and pauses
            return;
        }
        isFrozen = false;
        targetGainDb = clampf (inLufs - outLufs, -rangeDb, rangeDb);
        const double a = 1.0 - std::exp (-(double) n / ((double) tau * fs));
        currentDb += (float) a * (targetGainDb - currentDb);
        currentDb = clampf (currentDb, -rangeDb, rangeDb);
    }

    float gain() const noexcept     { return dbToGain (currentDb); }
    float gainDb() const noexcept   { return currentDb; }
    float targetDb() const noexcept { return targetGainDb; }
    bool  frozen() const noexcept   { return isFrozen; }

    /** Optional helper: applies the gain in place with a linear ramp from the previously applied value. */
    void apply (float* left, float* right, int n) noexcept
    {
        if (n <= 0) return;
        const float g1 = gain();
        const float step = (g1 - applied) / (float) n;
        float g = applied;
        for (int i = 0; i < n; ++i)
        {
            g += step;
            if (left)  left[i] *= g;
            if (right && right != left) right[i] *= g;
        }
        applied = g1;
    }

private:
    double fs = 48000.0;
    int defaultBlock = 512;
    float tau = 1.5f, rangeDb = 12.0f, freezeLufs = -50.0f;
    float currentDb = 0.0f, targetGainDb = 0.0f, applied = 1.0f;
    bool isFrozen = true;
};
} // namespace charm
