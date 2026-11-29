#pragma once

#include <juce_core/juce_core.h>
#include <cmath>
#include <vector>

/**
    Reads a learned bleed path like an acoustician would: direct-path delay
    (sub-sample, parabolic peak interpolation), distance, polarity, gain, and
    RT60 from Schroeder backward integration. Pure function, message thread.
*/
struct PathAnalysis
{
    bool   valid        = false;
    double delayMs      = 0.0;    // relative to zero lag (negative = reference arrives late)
    double distanceM    = 0.0;
    bool   inverted     = false;
    double peakDb       = -120.0; // direct-path tap level
    double gainDb       = -120.0; // broadband path gain (energy)
    double rt60         = 0.0;    // seconds, 0 if not measurable
    bool   startsBeforeWindow = false;
    double clarityDb    = 0.0;    // direct-peak energy vs mean tap energy (a real path: 20..40 dB)
    bool   unclear      = false;  // no clear direct path: reference late, offset, or not the bleed source
    int    peakIndex    = 0;

    /** ir: taps (decimation already applied: tap i is at time i * decimation / sr).
        zeroLagIndex: index (in undecimated taps) of zero lag (= lookahead). */
    static PathAnalysis analyse (const float* ir, int length, int decimation, double sampleRate, int zeroLagIndex)
    {
        PathAnalysis a;
        if (ir == nullptr || length < 8)
            return a;

        int peak = 0;
        double peakAbs = 0.0, energy = 0.0;
        for (int i = 0; i < length; ++i)
        {
            const double v = ir[i];
            energy += v * v;
            if (std::abs (v) > peakAbs) { peakAbs = std::abs (v); peak = i; }
        }

        if (peakAbs < 1.0e-6)
            return a;

        // Parabolic interpolation on |h| around the peak
        double frac = 0.0;
        if (peak > 0 && peak < length - 1)
        {
            const double ym = std::abs ((double) ir[peak - 1]), y0 = peakAbs, yp = std::abs ((double) ir[peak + 1]);
            const double den = ym - 2.0 * y0 + yp;
            if (std::abs (den) > 1.0e-12)
                frac = juce::jlimit (-0.5, 0.5, 0.5 * (ym - yp) / den);
        }

        const double tapSec = (double) decimation / sampleRate;
        const double zeroLagSec = zeroLagIndex / sampleRate;

        a.valid     = true;
        a.peakIndex = peak;
        a.delayMs   = ((peak + frac) * tapSec - zeroLagSec) * 1000.0;
        a.distanceM = juce::jmax (0.0, a.delayMs) * 0.001 * 343.0;
        a.inverted  = ir[peak] < 0.0f;
        a.peakDb    = 20.0 * std::log10 (peakAbs);
        a.gainDb    = 10.0 * std::log10 (energy * decimation + 1.0e-30);
        a.clarityDb = 10.0 * std::log10 (peakAbs * peakAbs / (energy / length + 1.0e-30));
        a.unclear   = a.clarityDb < 18.0;

        // Path starts before the modelled window: the direct peak sits at the very start, or a
        // significant share of the energy lies before the direct-path region (a non-causal
        // path squeezed into a causal model smears energy towards tap 0).
        {
            const int guard = juce::jmax (1, (int) std::round (0.25e-3 * sampleRate / decimation));
            const int win = juce::jmax (1, (int) std::round (0.5e-3 * sampleRate / decimation));
            double before = 0.0;
            for (int i = 0; i < juce::jmax (0, peak - win); ++i) before += (double) ir[i] * ir[i];
            const int zeroLagTap = zeroLagIndex / juce::jmax (1, decimation);
            a.startsBeforeWindow = (peak - zeroLagTap) < guard
                                || (peak <= zeroLagTap + 4 * win && before > 0.01 * energy);
        }

        // RT60: Schroeder backward integration from the direct path, linear fit on -5..-25 dB
        std::vector<double> sch ((size_t) (length - peak), 0.0);
        double acc = 0.0;
        for (int i = length - 1; i >= peak; --i)
        {
            acc += (double) ir[i] * ir[i];
            sch[(size_t) (i - peak)] = acc;
        }
        if (acc > 0.0)
        {
            double sx = 0, sy = 0, sxx = 0, sxy = 0;
            int n = 0;
            for (size_t i = 0; i < sch.size(); ++i)
            {
                const double db = 10.0 * std::log10 (sch[i] / acc + 1.0e-30);
                if (db <= -5.0 && db >= -25.0)
                {
                    const double t = (double) i * tapSec;
                    sx += t; sy += db; sxx += t * t; sxy += t * db; ++n;
                }
            }
            if (n >= 8)
            {
                const double slope = (n * sxy - sx * sy) / (n * sxx - sx * sx);   // dB per second
                if (slope < -1.0)
                    a.rt60 = -60.0 / slope;
            }
        }
        return a;
    }
};
