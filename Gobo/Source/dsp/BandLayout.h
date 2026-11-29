#pragma once

#include <juce_core/juce_core.h>
#include <array>
#include <cmath>
#include <vector>

/**
    BandLayout

    Auditory band grid on top of an FFT: band centres are spaced uniformly on
    the ERB-rate scale (Glasberg & Moore), and every FFT bin is shared between
    its two neighbouring bands with piecewise-linear (triangular) weights that
    form a partition of unity. The same weights are used to
      - pool bin powers into band powers (analysis), and
      - interpolate band gains back onto bins (synthesis),
    so a flat band gain curve always produces an exactly flat bin gain curve.
*/
struct BandLayout
{
    static constexpr int kMaxBands = 64;

    static double hzToErbRate (double hz) noexcept { return 21.4 * std::log10 (1.0 + 0.00437 * hz); }
    static double erbRateToHz (double e) noexcept  { return (std::pow (10.0, e / 21.4) - 1.0) / 0.00437; }
    static double hzToBark (double hz) noexcept
    {
        // Traunmüller (1990) with the low/high end corrections
        double z = 26.81 * hz / (1960.0 + hz) - 0.53;
        if (z < 2.0)   z += 0.15 * (2.0 - z);
        if (z > 20.1)  z += 0.22 * (z - 20.1);
        return z;
    }

    /** Builds the grid. Allocates: call from prepareToPlay, never from the audio thread. */
    void build (double sampleRate, int fftSize, double lowHz = 20.0, double highHz = 20000.0,
                double spacingErb = 1.0, double minSpacingBins = 1.0)
    {
        numBins = fftSize / 2 + 1;
        binHz   = sampleRate / (double) fftSize;

        const double top = juce::jmin (highHz, 0.45 * sampleRate);
        const double e0  = hzToErbRate (lowHz);
        const double e1  = hzToErbRate (top);

        numBands = 0;
        double lastBin = -1.0e9;

        for (double e = e0; e <= e1 + 1.0e-9 && numBands < kMaxBands; e += spacingErb)
        {
            const double hz  = erbRateToHz (e);
            const double bin = hz / binHz;

            if (bin - lastBin < minSpacingBins)
                continue;

            centreHz[(size_t) numBands]  = (float) hz;
            centreBin[(size_t) numBands] = (float) bin;
            erbRate[(size_t) numBands]   = (float) e;
            bark[(size_t) numBands]      = (float) hzToBark (hz);
            lastBin = bin;
            ++numBands;
        }

        jassert (numBands >= 2);

        lowBand.assign ((size_t) numBins, 0);
        lowWeight.assign ((size_t) numBins, 1.0f);

        for (int k = 0; k < numBins; ++k)
        {
            const double e = hzToErbRate (k * binHz);

            if (e <= erbRate[0])
            {
                lowBand[(size_t) k] = 0;
                lowWeight[(size_t) k] = 1.0f;
                continue;
            }

            if (e >= erbRate[(size_t) numBands - 1])
            {
                lowBand[(size_t) k] = numBands - 2;
                lowWeight[(size_t) k] = 0.0f;   // all weight on the last band
                continue;
            }

            int b = 0;
            while (b < numBands - 2 && e >= erbRate[(size_t) b + 1])
                ++b;

            const double t = (e - erbRate[(size_t) b]) / (erbRate[(size_t) b + 1] - erbRate[(size_t) b]);
            lowBand[(size_t) k]   = b;
            lowWeight[(size_t) k] = (float) (1.0 - t);
        }

        // Effective number of bins in each band (sum of weights) for normalisation / display
        std::fill (binCount.begin(), binCount.end(), 0.0f);
        for (int k = 0; k < numBins; ++k)
        {
            const int b = lowBand[(size_t) k];
            binCount[(size_t) b]     += lowWeight[(size_t) k];
            binCount[(size_t) b + 1] += 1.0f - lowWeight[(size_t) k];
        }
    }

    /** Pools per-bin power into band power (sum of weighted bin powers). */
    void pool (const float* binPower, float* bandPower) const noexcept
    {
        std::fill (bandPower, bandPower + numBands, 0.0f);
        for (int k = 0; k < numBins; ++k)
        {
            const int   b = lowBand[(size_t) k];
            const float w = lowWeight[(size_t) k];
            bandPower[b]     += w * binPower[k];
            bandPower[b + 1] += (1.0f - w) * binPower[k];
        }
    }

    /** Interpolates a band curve onto bins (linear in whatever domain the curve is in). */
    void interpolate (const float* bandValue, float* binValue) const noexcept
    {
        for (int k = 0; k < numBins; ++k)
        {
            const int   b = lowBand[(size_t) k];
            const float w = lowWeight[(size_t) k];
            binValue[k] = w * bandValue[b] + (1.0f - w) * bandValue[b + 1];
        }
    }

    int numBands = 0;
    int numBins  = 0;
    double binHz = 1.0;

    std::array<float, kMaxBands> centreHz {}, centreBin {}, erbRate {}, bark {}, binCount {};
    std::vector<int>   lowBand;
    std::vector<float> lowWeight;
};
