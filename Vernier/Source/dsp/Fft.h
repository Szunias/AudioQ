#pragma once

// VERNIER DSP: real FFT (radix-2, iterative), pure C++17, no JUCE.
//
//   RealFft<double> fft; fft.prepare (order);          // N = 2^order (2 .. 2^20), allocates
//   fft.forward (in, spec);   // in: N reals            -> spec: N/2 + 1 complex bins, interleaved (re, im)
//   fft.inverse (spec, out);  // spec: N/2 + 1 bins     -> out: N reals, scaled by 1/N (inverse(forward(x)) == x)
//
// The real transform runs a complex FFT of size N/2 on the packed input and splits it. forward() and inverse()
// never allocate; `in` / `out` may not alias the spectrum. Not thread-safe per instance (one scratch buffer).

#include <cmath>
#include <complex>
#include <vector>

namespace vernier::dsp
{
template <typename T>
class RealFft
{
public:
    using Complex = std::complex<T>;

    void prepare (int order)
    {
        order = std::max (1, std::min (20, order));
        n = 1 << order;
        half = n / 2;

        // bit-reversal table and twiddles for the half-size complex FFT
        bitrev.assign ((size_t) half, 0);
        int bits = 0;
        while ((1 << bits) < half) ++bits;
        for (int i = 0; i < half; ++i)
        {
            int r = 0;
            for (int b = 0; b < bits; ++b)
                if (i & (1 << b)) r |= 1 << (bits - 1 - b);
            bitrev[(size_t) i] = r;
        }
        twiddle.resize ((size_t) std::max (1, half / 2));
        for (int i = 0; i < (int) twiddle.size(); ++i)
            twiddle[(size_t) i] = std::polar ((T) 1, (T) (-2.0 * 3.14159265358979323846 * i / (double) std::max (1, half)));

        // split twiddles for the real <-> half-size complex conversion: exp(-j 2 pi k / N)
        split.resize ((size_t) half + 1);
        for (int k = 0; k <= half; ++k)
            split[(size_t) k] = std::polar ((T) 1, (T) (-2.0 * 3.14159265358979323846 * k / (double) n));

        work.assign ((size_t) std::max (1, half), Complex {});
    }

    int size() const noexcept { return n; }
    int numBins() const noexcept { return half + 1; }

    /** in: n reals; out: (n/2 + 1) complex bins as interleaved (re, im) = 2 * (n/2 + 1) values. */
    void forward (const T* in, T* out) noexcept
    {
        if (n < 2) return;
        if (half == 1)
        {
            out[0] = in[0] + in[1]; out[1] = 0;
            out[2] = in[0] - in[1]; out[3] = 0;
            return;
        }
        for (int i = 0; i < half; ++i)
            work[(size_t) bitrev[(size_t) i]] = Complex (in[2 * i], in[2 * i + 1]);
        fftInPlace (false);

        // X[k] = (Z[k] + conj(Z[N/2 - k])) / 2 + W^k (Z[k] - conj(Z[N/2 - k])) / (2j)
        auto* o = reinterpret_cast<Complex*> (out);
        const Complex z0 = work[0];
        o[0] = Complex (z0.real() + z0.imag(), 0);
        o[half] = Complex (z0.real() - z0.imag(), 0);
        for (int k = 1; k < half; ++k)
        {
            const Complex zk = work[(size_t) k], zc = std::conj (work[(size_t) (half - k)]);
            const Complex even = (zk + zc) * (T) 0.5;
            const Complex odd = (zk - zc) * Complex (0, (T) -0.5);
            o[k] = even + split[(size_t) k] * odd;
        }
    }

    /** in: (n/2 + 1) complex bins interleaved; out: n reals, scaled by 1/n. The imaginary parts of the DC and
        Nyquist bins are ignored (a real signal has none). */
    void inverse (const T* in, T* out) noexcept
    {
        if (n < 2) return;
        const auto* x = reinterpret_cast<const Complex*> (in);
        if (half == 1)
        {
            out[0] = (x[0].real() + x[1].real()) * (T) 0.5;
            out[1] = (x[0].real() - x[1].real()) * (T) 0.5;
            return;
        }
        // Z[k] = (X[k] + conj(X[N/2 - k])) + j conj(W^k) ... (inverse of the split above)
        for (int k = 0; k < half; ++k)
        {
            const Complex xk = k == 0 ? Complex (x[0].real(), 0) : x[k];
            const Complex xc = std::conj (k == 0 ? Complex (x[half].real(), 0) : x[half - k]);
            const Complex even = (xk + xc);
            const Complex odd = (xk - xc) * std::conj (split[(size_t) k]);
            const Complex z = (even + Complex (0, 1) * odd) * (T) 0.5;
            work[(size_t) bitrev[(size_t) k]] = std::conj (z);   // inverse via conjugated forward transform
        }
        fftInPlace (false);
        const T scale = (T) 1 / (T) half;
        for (int i = 0; i < half; ++i)
        {
            const Complex v = std::conj (work[(size_t) i]) * scale;
            out[2 * i] = v.real();
            out[2 * i + 1] = v.imag();
        }
    }

private:
    void fftInPlace (bool) noexcept
    {
        // iterative radix-2 decimation in time on bit-reversed `work`
        for (int len = 2; len <= half; len <<= 1)
        {
            const int step = half / len;
            const int h = len / 2;
            for (int i = 0; i < half; i += len)
                for (int j = 0; j < h; ++j)
                {
                    const Complex w = twiddle[(size_t) (j * step)];
                    const Complex a = work[(size_t) (i + j)];
                    const Complex b = work[(size_t) (i + j + h)] * w;
                    work[(size_t) (i + j)] = a + b;
                    work[(size_t) (i + j + h)] = a - b;
                }
        }
    }

    int n = 0, half = 0;
    std::vector<int> bitrev;
    std::vector<Complex> twiddle, split, work;
};
} // namespace vernier::dsp
