#pragma once

#include <cmath>
#include <vector>

/**
    RealFFT

    Power-of-two real FFT computed as one half-size complex FFT plus the
    standard split post-processing. Drop-in for juce::dsp::FFT's real
    transforms (same buffer layout and scaling):

      forward (data): data[0..N) real input  ->  data[0..N+2) = N/2+1 complex
                      bins, interleaved (re, im); unnormalised.
      inverse (data): data[0..N+2) = N/2+1 complex bins  ->  data[0..N) real,
                      scaled by 1/N (inverse(forward(x)) == x).

    The buffer must hold at least N + 2 floats (2N, as JUCE requires, is fine).
    No allocation after construction; all methods are real-time safe and const.
*/
class RealFFT
{
public:
    explicit RealFFT (int order)
        : n (1 << order), h (n / 2)
    {
        // bit-reversal permutation for the half-size complex FFT
        int bits = 0;
        while ((1 << bits) < h) ++bits;
        bitrev.resize ((size_t) h);
        for (int i = 0; i < h; ++i)
        {
            int r = 0;
            for (int b = 0; b < bits; ++b)
                if (i & (1 << b)) r |= 1 << (bits - 1 - b);
            bitrev[(size_t) i] = r;
        }

        // twiddles exp(-2 pi i k / h), k < h/2
        twr.resize ((size_t) juce_max (1, h / 2));
        twi.resize ((size_t) juce_max (1, h / 2));
        for (int k = 0; k < h / 2; ++k)
        {
            const double a = -2.0 * pi * k / h;
            twr[(size_t) k] = (float) std::cos (a);
            twi[(size_t) k] = (float) std::sin (a);
        }

        // split twiddles exp(-2 pi i k / N), k <= h
        sr.resize ((size_t) h + 1);
        si.resize ((size_t) h + 1);
        for (int k = 0; k <= h; ++k)
        {
            const double a = -2.0 * pi * k / n;
            sr[(size_t) k] = (float) std::cos (a);
            si[(size_t) k] = (float) std::sin (a);
        }
    }

    int getSize() const noexcept { return n; }

    void forward (float* d) const noexcept
    {
        // z[m] = x[2m] + i x[2m+1] is exactly the interleaved input
        complexFft (d, false);

        // X[k] = (Z[k] + conj Z[h-k]) / 2  -  i/2 W^k (Z[k] - conj Z[h-k]),  W = exp(-2 pi i / N)
        const float z0r = d[0], z0i = d[1];
        d[0] = z0r + z0i;  d[1] = 0.0f;           // X[0]
        d[n] = z0r - z0i;  d[n + 1] = 0.0f;       // X[h]

        for (int k = 1; k <= h / 2; ++k)
        {
            const int j = h - k;
            const float ar = d[2 * k], ai = d[2 * k + 1];
            const float br = d[2 * j], bi = d[2 * j + 1];

            // even = (Z[k] + conj Z[j]) / 2, odd = (Z[k] - conj Z[j]) / 2
            const float er = 0.5f * (ar + br), ei = 0.5f * (ai - bi);
            const float or_ = 0.5f * (ar - br), oi = 0.5f * (ai + bi);

            // t = -i W^k odd
            const float wr = sr[(size_t) k], wi = si[(size_t) k];
            const float pr = wr * or_ - wi * oi, pi_ = wr * oi + wi * or_;
            const float tr = pi_, ti = -pr;

            d[2 * k]     = er + tr;  d[2 * k + 1] = ei + ti;
            if (j != k)
            {
                // X[j] = conj(even) + conj(t') where for j the roles mirror:
                // X[h-k] = conj(E) - conj(t) using W^(h-k) = -conj(W^k)
                d[2 * j]     = er - tr;  d[2 * j + 1] = -(ei - ti);
            }
        }
    }

    void inverse (float* d) const noexcept
    {
        // Z[k] = (X[k] + conj X[h-k]) / 2  +  i/2 conj(W^k) (X[k] - conj X[h-k])
        const float x0 = d[0], xh = d[n];
        d[0] = 0.5f * (x0 + xh);
        d[1] = 0.5f * (x0 - xh);

        for (int k = 1; k <= h / 2; ++k)
        {
            const int j = h - k;
            const float ar = d[2 * k], ai = d[2 * k + 1];
            const float br = d[2 * j], bi = d[2 * j + 1];

            const float er = 0.5f * (ar + br), ei = 0.5f * (ai - bi);
            const float or_ = 0.5f * (ar - br), oi = 0.5f * (ai + bi);

            // t = i conj(W^k) odd
            const float wr = sr[(size_t) k], wi = -si[(size_t) k];
            const float pr = wr * or_ - wi * oi, pi_ = wr * oi + wi * or_;
            const float tr = -pi_, ti = pr;

            d[2 * k]     = er + tr;  d[2 * k + 1] = ei + ti;
            if (j != k)
            {
                d[2 * j]     = er - tr;  d[2 * j + 1] = -(ei - ti);
            }
        }

        complexFft (d, true);

        const float scale = 1.0f / (float) h;
        for (int i = 0; i < n; ++i)
            d[i] *= scale;
    }

private:
    static constexpr double pi = 3.14159265358979323846;
    static int juce_max (int a, int b) { return a > b ? a : b; }

    /** In-place iterative radix-2 complex FFT of size h on interleaved data. */
    void complexFft (float* d, bool inverseDir) const noexcept
    {
        for (int i = 0; i < h; ++i)
        {
            const int r = bitrev[(size_t) i];
            if (r > i)
            {
                float t = d[2 * i]; d[2 * i] = d[2 * r]; d[2 * r] = t;
                t = d[2 * i + 1]; d[2 * i + 1] = d[2 * r + 1]; d[2 * r + 1] = t;
            }
        }

        const float sgn = inverseDir ? -1.0f : 1.0f;

        // first stage (len 2): no twiddles
        for (int i = 0; i < h; i += 2)
        {
            const float ar = d[2 * i], ai = d[2 * i + 1], br = d[2 * i + 2], bi = d[2 * i + 3];
            d[2 * i] = ar + br; d[2 * i + 1] = ai + bi;
            d[2 * i + 2] = ar - br; d[2 * i + 3] = ai - bi;
        }

        for (int len = 4; len <= h; len <<= 1)
        {
            const int half = len >> 1;
            const int step = h / len;
            for (int i = 0; i < h; i += len)
            {
                float* a = d + 2 * i;
                float* b = d + 2 * (i + half);
                for (int k = 0; k < half; ++k)
                {
                    const float wr = twr[(size_t) (k * step)];
                    const float wi = sgn * twi[(size_t) (k * step)];
                    const float br = b[2 * k], bi = b[2 * k + 1];
                    const float tr = br * wr - bi * wi;
                    const float ti = br * wi + bi * wr;
                    const float ar = a[2 * k], ai = a[2 * k + 1];
                    a[2 * k] = ar + tr; a[2 * k + 1] = ai + ti;
                    b[2 * k] = ar - tr; b[2 * k + 1] = ai - ti;
                }
            }
        }
    }

    int n, h;
    std::vector<int> bitrev;
    std::vector<float> twr, twi, sr, si;
};
