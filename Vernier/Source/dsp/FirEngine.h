#pragma once

// VERNIER DSP: FIR engine for the Linear Phase and Natural Phase modes (pure C++17, no JUCE).
//
//   FirEngine fir;
//   fir.prepare (48000.0, 512, 16384, FirMode::linear, 2);      // allocates; target = identity
//   auto& t = fir.editTarget();                                   // t.ll / lr / rl / rr sized numBins()
//   ... fill t (bin k is frequency k * fs / kernelLength) ...
//   fir.commitTarget();                                           // designs and crossfades, RT-safe
//   fir.process (channels, 2, numSamples);                        // any numSamples, any chunking
//
// Convolution: uniformly partitioned overlap-save (UPOLS; Stockham 1966, Soo & Pang 1990, Wefers 2015,
// "Partitioned convolution algorithms for real-time auralization", ch. 5). The input is cut into blocks of B
// samples (the partition, 256 or 512); every block is transformed once (FFT of 2B real points: the previous and
// the current block) and pushed into a frequency-domain delay line (FDL). The kernel is cut into partitions of
// B taps, each zero-padded to 2B and transformed once at design time. One output block is
//     Y = sum_p X[m - p] . H[p]        (complex multiply-accumulate per bin)
// followed by one inverse FFT whose second half is the linear convolution (overlap-save discards the wrapped
// first half). A block can only be computed once all of its B input samples are in, so UPOLS itself delays by
// B samples. That delay is absorbed into the kernel: the kernel g (which carries the whole latency) is loaded
// as h[j] = g[B + j], so the engine's output is exactly g * x and an impulse in appears at exactly
// latencySamples() (no extra block delay on top).
//
//   Linear:  latency L = N / 2. g is the zero-phase target shifted to L and windowed by a symmetric window
//            centred on L (a flattened Kaiser, see kernel design). Taps before g[B] cannot be reached through
//            the partition delay, so the window spans [B + 1, N - B - 1] (2 (L - B) - 1 taps, symmetric about L,
//            the tail fits N / B - 2 partitions): exactly linear phase. The effective FIR is 2B taps shorter than
//            N (6 % at N = 16384, 25 % at the 1024 minimum).
//   Natural: latency P = a small pre-delay (64 .. 256 samples, 64 at <= 48 kHz, scaled with fs). Since P < B
//            the first B taps g[0..B) are computed directly in the time domain (a "head"; Gardner 1995,
//            "Efficient convolution without input-output delay"), the rest g[B..N) by UPOLS as above.
//
// Kernel design (commitTarget): the target spectrum for bins k = 0..N/2 is multiplied by the latency's phase
// ramp exp(-j 2 pi k D / N) (D = L or P), inverse transformed (N points, double), windowed, split into the head /
// partitions and transformed (2B points each). Windows:
//   Linear:  w = 1 - (1 - k)^2 with k a Kaiser window (beta 12) over the symmetric span. Windowing the
//            frequency-sampled impulse response smooths the target (spectral convolution with W); one
//            Van Cittert correction step (design, measure, add the error back, design again) is exactly this
//            window, so it is applied directly. It keeps the Kaiser's far side lobes (x2) but is much flatter
//            around the centre. Measured when choosing it (N 16384, 48 kHz): a +12 dB bell 10 bins wide is off
//            by 0.25 dB (plain Kaiser beta 10: 0.58 dB), a brickwall low cut keeps a -102 dB stop band (-100 dB).
//   Natural: one-sided half-Hann taper over the second half of the kernel (the causal response is never
//            touched before N/2). The acausal pre-ringing kept in front of the pre-delay (sampling the analog
//            response up to Nyquist leaves a phase step there, hence a two-sided Nyquist ripple) is faded in
//            over its first half, [0, P/2): cutting it off abruptly at -P was the dominant error (10x lower
//            complex error up to 0.45 fs with the fade, measured).
//
// Channel matrix (stereo): out_L = H_LL in_L + H_LR in_R, out_R = H_RL in_L + H_RR in_R. Fast paths:
//   diagonal && identicalLR   one kernel (ll) for both channels
//   diagonal                  ll and rr (cross kernels skipped)
//   identicalLR, not diagonal symmetric matrix (H_RR = H_LL, H_RL = H_LR, the mid/side case): it is diagonal in
//                             mid / side, so the engine designs H_LL + H_LR (mid) and H_LL - H_LR (side) and
//                             runs two convolutions on M = (L + R) / 2 and S = (L - R) / 2: same cost as
//                             diagonal stereo. rr / rl are not read.
//   neither                   full 2x2 matrix, four kernels
// Mono (numChannels 1) uses ll only. Linear mode reads the real part of the targets (zero phase, may be
// negative); natural mode reads them as complex.
//
// Crossfade: a committed target is designed at once into a spare kernel set; at the next partition boundary
// the engine computes one block with the old and the new set and blends them with a raised-cosine fade over
// that one block (B samples), then continues with the new set. Commits that arrive during a fade wait for it
// to end (the latest one wins), so any commit rate is click-free. A commit with no audio history (after
// prepare() or reset(), before the next process()) takes effect at once: there is nothing to fade from.
//
// Threading: process(), commitTarget() and reset() must not run concurrently (call them from the audio thread,
// or serialise them). After prepare() nothing allocates, locks or throws. Non-finite input samples are read as
// 0 and |x| is limited to 1e6, non-finite target bins as 0 and |target| to 1e6 (+120 dB), so the state is
// always finite. Processing is deterministic and independent of how the host chunks the audio.

#include "Common.h"

#include <algorithm>
#include <cmath>
#include <complex>
#include <cstring>
#include <vector>

namespace vernier::dsp
{
enum class FirMode : int { linear = 0, natural };

// The target: complex response per FFT bin k = 0..N/2 (frequency k * fs / N) for the 2x2 channel matrix
// out_L = H_LL * in_L + H_LR * in_R ; out_R = H_RL * in_L + H_RR * in_R. For linear phase the targets are real
// (zero phase, may be negative); for natural phase they are complex (the analog response, causal).
struct FirTarget
{
    std::vector<std::complex<double>> ll, lr, rl, rr;
    bool diagonal = true;
    bool identicalLR = true;
};

namespace firdetail
{
/** Real FFT on split (re / im) arrays: N = 2^order real points <-> N/2 + 1 bins. Same conventions as RealFft
    (forward unscaled, inverse scaled by 1/N, imaginary parts of the DC and Nyquist bins ignored by inverse),
    but ~20x faster: the half-size complex FFT is an iterative radix-2 decimation in time on split arrays, the
    first two stages fused into one twiddle-free radix-4 pass, later stages fused in pairs (radix-2^2: half the
    passes over memory) and running over contiguous twiddle tables (vectorisable). Real <-> half-size complex
    packing as in RealFft (z[n] = x[2n] + j x[2n+1]). */
template <typename T>
class SplitRealFft
{
public:
    void prepare (int order)
    {
        order = std::max (3, std::min (20, order));
        n = 1 << order;
        m = n / 2;
        const int bits = order - 1;
        bitrev.assign ((size_t) m, 0);
        for (int i = 0; i < m; ++i)
        {
            int r = 0;
            for (int b = 0; b < bits; ++b)
                if (i & (1 << b)) r |= 1 << (bits - 1 - b);
            bitrev[(size_t) i] = r;
        }
        // stage twiddles exp(-j pi j / h) for the stages of half-length h = 4, 8, .. m/2, stored at [h + j]
        twr.assign ((size_t) m, (T) 0);
        twi.assign ((size_t) m, (T) 0);
        for (int h = 4; h < m; h <<= 1)
            for (int j = 0; j < h; ++j)
            {
                const double a = -kPi * (double) j / (double) h;
                twr[(size_t) (h + j)] = (T) std::cos (a);
                twi[(size_t) (h + j)] = (T) std::sin (a);
            }
        // split twiddles exp(-j 2 pi k / N), k = 0..m
        spr.assign ((size_t) m + 1, (T) 0);
        spi.assign ((size_t) m + 1, (T) 0);
        for (int k = 0; k <= m; ++k)
        {
            const double a = -kTwoPi * (double) k / (double) n;
            spr[(size_t) k] = (T) std::cos (a);
            spi[(size_t) k] = (T) std::sin (a);
        }
        wr.assign ((size_t) m, (T) 0);
        wi.assign ((size_t) m, (T) 0);
    }

    int size() const noexcept { return n; }

    /** in: n reals -> outRe / outIm: n/2 + 1 bins each. `in` may not alias the outputs. */
    void forward (const T* in, T* outRe, T* outIm) noexcept
    {
        T* re = wr.data();
        T* im = wi.data();
        for (int i = 0; i < m; ++i)
        {
            const int r = bitrev[(size_t) i];
            re[r] = in[2 * i];
            im[r] = in[2 * i + 1];
        }
        complexFft (re, im);

        // X[k] = E[k] + W^k O[k], E = (Z[k] + conj Z[m-k]) / 2, O = (Z[k] - conj Z[m-k]) / 2j, W = exp(-j 2 pi / n).
        // E[m-k] = conj E[k], O[m-k] = conj O[k] and W^(m-k) = -conj W^k, so X[m-k] = conj (E[k] - W^k O[k]):
        // one evaluation per pair (k, m - k).
        outRe[0] = re[0] + im[0]; outIm[0] = 0;
        outRe[m] = re[0] - im[0]; outIm[m] = 0;
        for (int k = 1; k <= m / 2; ++k)
        {
            const int c = m - k;
            const T er = (T) 0.5 * (re[k] + re[c]), ei = (T) 0.5 * (im[k] - im[c]);
            const T orr = (T) 0.5 * (im[k] + im[c]), oi = (T) -0.5 * (re[k] - re[c]);
            const T cr = spr[(size_t) k], ci = spi[(size_t) k];
            const T pr = cr * orr - ci * oi, pi = cr * oi + ci * orr;
            outRe[k] = er + pr; outIm[k] = ei + pi;
            if (c != k) { outRe[c] = er - pr; outIm[c] = pi - ei; }
        }
    }

    /** inRe / inIm: n/2 + 1 bins -> out: n reals scaled by 1/n. The inputs may not alias `out`. */
    void inverse (const T* inRe, const T* inIm, T* out) noexcept
    {
        T* re = wr.data();
        T* im = wi.data();
        // Z[k] = E + j O with E = (X[k] + conj X[m-k]) / 2 and O = (X[k] - conj X[m-k]) conj(W^k) / 2 (the 1/2 is
        // folded into the final scale). The inverse complex FFT runs as conj (FFT (conj Z)). With a = X[k] +
        // conj X[m-k], p = conj(W^k) (X[k] - conj X[m-k]): Z[k] = a + j p and Z[m-k] = conj a + j conj p.
        {
            const T a = inRe[0] + inRe[m], d = inRe[0] - inRe[m];   // DC and Nyquist are real
            re[0] = a;
            im[0] = -d;
        }
        for (int k = 1; k <= m / 2; ++k)
        {
            const int c = m - k;
            const T xr = inRe[k], xi = inIm[k], yr = inRe[c], yi = -inIm[c];   // X[k], conj X[m-k]
            const T ar = xr + yr, ai = xi + yi;
            const T dr = xr - yr, di = xi - yi;
            const T wcr = spr[(size_t) k], wci = spi[(size_t) k];
            const T pr = wcr * dr + wci * di, pi = wcr * di - wci * dr;
            const int rk = bitrev[(size_t) k];
            re[rk] = ar - pi;       // Re (a + j p)
            im[rk] = -(ai + pr);    // -Im (a + j p): conjugated input
            if (c != k)
            {
                const int rc = bitrev[(size_t) c];
                re[rc] = ar + pi;   // Re (conj a + j conj p)
                im[rc] = ai - pr;   // -Im (conj a + j conj p)
            }
        }
        complexFft (re, im);
        const T scale = (T) 1 / (T) n;
        for (int i = 0; i < m; ++i)
        {
            out[2 * i] = re[i] * scale;
            out[2 * i + 1] = -im[i] * scale;
        }
    }

private:
    static void butterflies (T* __restrict ar, T* __restrict ai, T* __restrict br, T* __restrict bi,
                             const T* __restrict cr, const T* __restrict ci, int h) noexcept
    {
        for (int j = 0; j < h; j += 4)          // h is a multiple of 4: fixed inner trip count vectorises at -O2
            for (int q = 0; q < 4; ++q)
            {
                const int i = j + q;
                const T tr = br[i] * cr[i] - bi[i] * ci[i], ti = br[i] * ci[i] + bi[i] * cr[i];
                const T xr = ar[i], xi = ai[i];
                ar[i] = xr + tr; ai[i] = xi + ti;
                br[i] = xr - tr; bi[i] = xi - ti;
            }
    }

    /** Two radix-2 stages at once (half-lengths h and 2h) on the four quarters of one group of 4h points:
        stage h pairs (0, 1) and (2, 3) with twiddle W_2h^j, stage 2h pairs (0, 2) with W_4h^j and (1, 3) with
        W_4h^(j+h) = -j W_4h^j. */
    static void butterflies2 (T* __restrict r0, T* __restrict i0, T* __restrict r1, T* __restrict i1,
                              T* __restrict r2, T* __restrict i2, T* __restrict r3, T* __restrict i3,
                              const T* __restrict c1r, const T* __restrict c1i,
                              const T* __restrict c2r, const T* __restrict c2i, int h) noexcept
    {
        for (int j = 0; j < h; j += 4)
            for (int q = 0; q < 4; ++q)
            {
                const int i = j + q;
                const T w1r = c1r[i], w1i = c1i[i], w2r = c2r[i], w2i = c2i[i];
                const T t1r = r1[i] * w1r - i1[i] * w1i, t1i = r1[i] * w1i + i1[i] * w1r;
                const T t3r = r3[i] * w1r - i3[i] * w1i, t3i = r3[i] * w1i + i3[i] * w1r;
                const T b0r = r0[i] + t1r, b0i = i0[i] + t1i, b1r = r0[i] - t1r, b1i = i0[i] - t1i;
                const T b2r = r2[i] + t3r, b2i = i2[i] + t3i, b3r = r2[i] - t3r, b3i = i2[i] - t3i;
                const T u2r = b2r * w2r - b2i * w2i, u2i = b2r * w2i + b2i * w2r;
                const T u3r = b3r * w2r - b3i * w2i, u3i = b3r * w2i + b3i * w2r;   // then times -j: (u3i, -u3r)
                r0[i] = b0r + u2r; i0[i] = b0i + u2i;
                r2[i] = b0r - u2r; i2[i] = b0i - u2i;
                r1[i] = b1r + u3i; i1[i] = b1i - u3r;
                r3[i] = b1r - u3i; i3[i] = b1i + u3r;
            }
    }

    /** Forward complex FFT of size m in place, input in bit-reversed order, output in natural order. */
    void complexFft (T* re, T* im) noexcept
    {
        for (int i = 0; i < m; i += 4)   // stages 1 and 2 (twiddles 1 and -j)
        {
            const T a0r = re[i] + re[i + 1], a0i = im[i] + im[i + 1];
            const T a1r = re[i] - re[i + 1], a1i = im[i] - im[i + 1];
            const T a2r = re[i + 2] + re[i + 3], a2i = im[i + 2] + im[i + 3];
            const T a3r = re[i + 2] - re[i + 3], a3i = im[i + 2] - im[i + 3];
            re[i] = a0r + a2r;     im[i] = a0i + a2i;
            re[i + 2] = a0r - a2r; im[i + 2] = a0i - a2i;
            re[i + 1] = a1r + a3i; im[i + 1] = a1i - a3r;   // a1 + (-j) a3
            re[i + 3] = a1r - a3i; im[i + 3] = a1i + a3r;   // a1 - (-j) a3
        }
        int h = 4;
        for (; 4 * h <= m; h <<= 2)
        {
            const T *c1r = twr.data() + h, *c1i = twi.data() + h, *c2r = twr.data() + 2 * h, *c2i = twi.data() + 2 * h;
            for (int i = 0; i < m; i += 4 * h)
                butterflies2 (re + i, im + i, re + i + h, im + i + h, re + i + 2 * h, im + i + 2 * h,
                              re + i + 3 * h, im + i + 3 * h, c1r, c1i, c2r, c2i, h);
        }
        if (h < m)   // one radix-2 stage left (h = m / 2)
            butterflies (re, im, re + h, im + h, twr.data() + h, twi.data() + h, h);
    }

    int n = 0, m = 0;
    std::vector<int> bitrev;
    std::vector<T> twr, twi, spr, spi, wr, wi;
};

/** acc += x * h (complex, split arrays) over n bins, n a multiple of 8. */
inline void complexMultiplyAccumulate (float* __restrict accRe, float* __restrict accIm,
                                       const float* __restrict xRe, const float* __restrict xIm,
                                       const float* __restrict hRe, const float* __restrict hIm, int n) noexcept
{
    for (int k = 0; k < n; k += 8)
        for (int q = 0; q < 8; ++q)
        {
            const int i = k + q;
            accRe[i] += xRe[i] * hRe[i] - xIm[i] * hIm[i];
            accIm[i] += xRe[i] * hIm[i] + xIm[i] * hRe[i];
        }
}

/** Dot product of n floats (n a multiple of 8), eight partial sums in a fixed order (deterministic). */
inline float dot (const float* __restrict a, const float* __restrict b, int n) noexcept
{
    float acc[8] = {};
    for (int i = 0; i < n; i += 8)
        for (int q = 0; q < 8; ++q)
            acc[q] += a[i + q] * b[i + q];
    return ((acc[0] + acc[4]) + (acc[1] + acc[5])) + ((acc[2] + acc[6]) + (acc[3] + acc[7]));
}

/** Modified Bessel function of the first kind, order 0 (power series; converges for the arguments used). */
inline double besselI0 (double x) noexcept
{
    double sum = 1.0, term = 1.0;
    const double q = 0.25 * x * x;
    for (int k = 1; k < 200; ++k)
    {
        term *= q / ((double) k * (double) k);
        sum += term;
        if (term < sum * 1.0e-17) break;
    }
    return sum;
}
} // namespace firdetail

class FirEngine
{
public:
    /** Kaiser parameter of the linear-phase window before flattening (see the header comment). */
    static constexpr double kKaiserBeta = 12.0;

    void prepare (double sampleRate, int maxBlockSize, int kernelLength /*power of 2, 1024..65536*/, FirMode mode,
                  int numChannels /*1 or 2*/)
    {
        prepared = false;
        (void) maxBlockSize;   // any numSamples works: the engine buffers one partition internally
        fs = (std::isfinite (sampleRate) && sampleRate > 0.0) ? sampleRate : 48000.0;
        firMode = mode == FirMode::natural ? FirMode::natural : FirMode::linear;
        chans = numChannels >= 2 ? 2 : 1;

        // kernel length: the next power of two >= the request, within 1024..65536
        int order = 10;
        while (order < 16 && (1 << order) < kernelLength) ++order;
        nKernel = 1 << order;

        // partition: linear 256 up to N = 4096 (keeps the window loss 2B / N <= 1/8), else 512; natural 256 up to
        // N = 16384, else 512 (balances the B-tap time-domain head against the N / B partition products)
        if (firMode == FirMode::linear) blockSize = nKernel <= 4096 ? 256 : 512;
        else                            blockSize = nKernel <= 16384 ? 256 : 512;
        numBinsBlock = blockSize + 1;
        kStride = blockSize + 8;                 // multiple of 8 (vector loops); bins > B stay 0
        useHead = firMode == FirMode::natural;

        if (firMode == FirMode::linear)
        {
            latency = nKernel / 2;
            numParts = nKernel / blockSize - 2;      // taps g[B + 1 .. N - B - 1]
        }
        else
        {
            latency = (int) std::lround (64.0 * fs / 48000.0);
            latency = std::max (64, std::min (256, latency));
            numParts = nKernel / blockSize - 1;      // taps g[B .. N - 1]
        }

        const int order2B = (blockSize == 256) ? 9 : 10;
        blockFft.prepare (order2B);
        designBlockFft.prepare (order2B);
        designFft.prepare (order);

        const size_t S = (size_t) kStride, B = (size_t) blockSize;
        const size_t half = (size_t) nKernel / 2 + 1;
        const int numKernels = chans == 2 ? 4 : 1;
        for (auto& ks : sets)
        {
            ks.re.assign ((size_t) numKernels * (size_t) numParts * S, 0.0f);
            ks.im.assign ((size_t) numKernels * (size_t) numParts * S, 0.0f);
            ks.head.assign (useHead ? (size_t) numKernels * B : 0, 0.0f);
            ks.topo = Topo::mono;
        }

        numDomains = chans == 2 ? 4 : 1;      // L (R, M, S): spectra of M / S are formed from L / R per block
        numTimeDomains = (chans == 2 && useHead) ? 4 : chans;
        for (int d = 0; d < 4; ++d)
            inBuf[d].assign (d < numTimeDomains ? 2 * B : 0, 0.0f);
        fdlRe.assign ((size_t) numDomains * (size_t) numParts * S, 0.0f);
        fdlIm.assign ((size_t) numDomains * (size_t) numParts * S, 0.0f);
        for (int c = 0; c < 2; ++c)
        {
            outBuf[c].assign (B, 0.0f);
            fadeOut[c].assign (B, 0.0f);
            headCur[c].assign (B, 0.0f);
            headNext[c].assign (B, 0.0f);
            accRe[c].assign (S, 0.0f);
            accIm[c].assign (S, 0.0f);
        }
        ifftBuf.assign (2 * B, 0.0f);
        partIn.assign (2 * B, 0.0f);

        fadeWin.resize (B);
        for (size_t i = 0; i < B; ++i)
            fadeWin[i] = (float) (0.5 - 0.5 * std::cos (kPi * ((double) i + 0.5) / (double) B));

        specRe.assign (half, 0.0);
        specIm.assign (half, 0.0);
        designIr.assign ((size_t) nKernel, 0.0);

        if (firMode == FirMode::linear)
        {
            // symmetric Kaiser over m = -Hw..Hw around L, Hw = L - B - 1; stored for m = 0..Hw
            const int hw = latency - blockSize - 1;
            window.assign ((size_t) hw + 1, 0.0);
            const double i0b = firdetail::besselI0 (kKaiserBeta);
            for (int mm = 0; mm <= hw; ++mm)
            {
                const double r = (double) mm / (double) hw;
                const double k = firdetail::besselI0 (kKaiserBeta * std::sqrt (std::max (0.0, 1.0 - r * r))) / i0b;
                window[(size_t) mm] = 1.0 - (1.0 - k) * (1.0 - k);
            }
            fadeIn.clear();
            rotRe.clear(); rotIm.clear();
        }
        else
        {
            // one-sided half-Hann taper over the second half of the kernel: w = 1 before N/2, -> 0 at N
            taperStart = nKernel / 2;
            const int len = nKernel - taperStart;
            window.assign ((size_t) len, 0.0);
            for (int i = 0; i < len; ++i)
                window[(size_t) i] = 0.5 + 0.5 * std::cos (kPi * (double) (i + 1) / (double) (len + 1));
            // rising half-Hann over the first half of the pre-delay (the earliest pre-ringing)
            const int fadeLen = latency / 2;
            fadeIn.resize ((size_t) fadeLen);
            for (int i = 0; i < fadeLen; ++i)
                fadeIn[(size_t) i] = 0.5 - 0.5 * std::cos (kPi * ((double) i + 0.5) / (double) fadeLen);
            // pre-delay phase ramp exp(-j 2 pi k P / N) (angle reduced mod N for accuracy)
            rotRe.resize (half);
            rotIm.resize (half);
            for (size_t k = 0; k < half; ++k)
            {
                const long long ph = ((long long) k * (long long) latency) % (long long) nKernel;
                const double a = -kTwoPi * (double) ph / (double) nKernel;
                rotRe[k] = std::cos (a);
                rotIm[k] = std::sin (a);
            }
        }

        // the target starts as identity
        target.ll.assign (half, std::complex<double> (1.0, 0.0));
        target.rr.assign (half, std::complex<double> (1.0, 0.0));
        target.lr.assign (half, std::complex<double> (0.0, 0.0));
        target.rl.assign (half, std::complex<double> (0.0, 0.0));
        target.diagonal = true;
        target.identicalLR = true;

        prepared = true;
        cur = 0; next = -1; pend = -1; fading = false;
        designSet (sets[0]);
        reset();
    }

    /** Linear: kernelLength / 2; natural: a fixed small pre-delay (64 .. 256 samples, scaled with fs). */
    int latencySamples() const noexcept { return latency; }
    int numBins() const noexcept { return nKernel / 2 + 1; }
    int kernelLength() const noexcept { return nKernel; }
    int partitionSize() const noexcept { return blockSize; }
    int numPartitions() const noexcept { return numParts; }
    /** Taps computed directly in the time domain (natural mode: the partition size; linear: 0). */
    int headLength() const noexcept { return useHead ? blockSize : 0; }
    FirMode mode() const noexcept { return firMode; }
    /** True while a committed target has not yet fully replaced the previous one. */
    bool isTransitioning() const noexcept { return fading || pend >= 0; }

    FirTarget& editTarget() noexcept { return target; }

    /** Designs new kernels from the target (RT-safe, no allocation) and crossfades to them over the next
        partition-aligned block. */
    void commitTarget() noexcept
    {
        if (! prepared) return;
        int slot = pend;
        if (slot < 0)
            for (int s = 0; s < 3; ++s)
                if (s != cur && ! (fading && s == next)) { slot = s; break; }
        designSet (sets[slot]);
        if (fresh) cur = slot;    // no audio history yet: nothing to fade from
        else pend = slot;
    }

    void process (float* const* channels, int numChannels, int numSamples) noexcept
    {
        if (! prepared || channels == nullptr || numChannels <= 0 || numSamples <= 0) return;
        fresh = false;
        float* ch0 = channels[0];
        float* ch1 = (chans == 2 && numChannels >= 2) ? channels[1] : nullptr;

        int done = 0;
        while (done < numSamples)
        {
            const int len = std::min (numSamples - done, blockSize - pos);
            writeInput (ch0, ch1, done, len);
            writeOutput (ch0, ch1, done, len);
            pos += len;
            done += len;
            if (pos == blockSize)
            {
                blockBoundary();
                pos = 0;
            }
        }
    }

    /** Clears the audio history. A pending or running crossfade completes at once. */
    void reset() noexcept
    {
        if (! prepared) return;
        if (pend >= 0) cur = pend;
        else if (fading) cur = next;
        pend = next = -1;
        fading = false;
        for (auto& b : inBuf) std::fill (b.begin(), b.end(), 0.0f);
        std::fill (fdlRe.begin(), fdlRe.end(), 0.0f);
        std::fill (fdlIm.begin(), fdlIm.end(), 0.0f);
        for (auto& b : outBuf) std::fill (b.begin(), b.end(), 0.0f);
        pos = 0;
        fdlPos = 0;
        fresh = true;
    }

private:
    enum class Topo : int { mono, diagIdentical, diagonal, midSide, full };

    struct KernelSet
    {
        Topo topo = Topo::mono;
        std::vector<float> re, im;   // [kernel][partition][kStride]
        std::vector<float> head;     // [kernel][B], taps reversed (natural mode)
    };

    using Cd = std::complex<double>;

    //==============================================================================================================
    // design

    Topo topologyFor (const FirTarget& t) const noexcept
    {
        if (chans == 1) return Topo::mono;
        if (t.diagonal) return t.identicalLR ? Topo::diagIdentical : Topo::diagonal;
        return t.identicalLR ? Topo::midSide : Topo::full;
    }

    void designSet (KernelSet& ks) noexcept
    {
        ks.topo = topologyFor (target);
        switch (ks.topo)
        {
            case Topo::mono:
            case Topo::diagIdentical:
                designKernel (ks, 0, target.ll, nullptr, 0.0);
                break;
            case Topo::diagonal:
                designKernel (ks, 0, target.ll, nullptr, 0.0);
                designKernel (ks, 1, target.rr, nullptr, 0.0);
                break;
            case Topo::midSide:
                designKernel (ks, 0, target.ll, &target.lr, 1.0);    // mid:  H_LL + H_LR
                designKernel (ks, 1, target.ll, &target.lr, -1.0);   // side: H_LL - H_LR
                break;
            case Topo::full:
                designKernel (ks, 0, target.ll, nullptr, 0.0);
                designKernel (ks, 1, target.lr, nullptr, 0.0);
                designKernel (ks, 2, target.rl, nullptr, 0.0);
                designKernel (ks, 3, target.rr, nullptr, 0.0);
                break;
        }
    }

    /** Non-finite -> 0, |t| limited to 1e6. One compare in the common case (runs N/2 times per kernel). */
    static Cd cleanBin (Cd t) noexcept
    {
        const double mag2 = t.real() * t.real() + t.imag() * t.imag();
        if (mag2 <= 1.0e12) return t;                                   // false for NaN
        if (! std::isfinite (t.real()) || ! std::isfinite (t.imag())) return Cd {};
        const double mx = std::max (std::abs (t.real()), std::abs (t.imag()));   // |t| without overflow
        const double re = t.real() / mx, im = t.imag() / mx;
        return t * (1.0e6 / (mx * std::sqrt (re * re + im * im)));
    }

    /** One kernel from a + bSign * b (b may be null; bins missing from a short vector read as 0). */
    void designKernel (KernelSet& ks, int kernel, const std::vector<Cd>& a, const std::vector<Cd>* b, double bSign) noexcept
    {
        const int half = nKernel / 2;
        const size_t na = a.size(), nb = b != nullptr ? b->size() : 0;

        // 1. target spectrum with the latency's phase ramp
        auto bin = [&] (int k) noexcept {
            Cd t = (size_t) k < na ? a[(size_t) k] : Cd {};
            if ((size_t) k < nb) t += bSign * (*b)[(size_t) k];
            return cleanBin (t);
        };
        if (firMode == FirMode::linear)
        {
            for (int k = 0; k <= half; ++k)   // zero phase (real part) * exp(-j pi k): centre at N/2
            {
                const double v = bin (k).real();
                specRe[(size_t) k] = (k & 1) ? -v : v;
            }
            std::fill (specIm.begin(), specIm.end(), 0.0);
        }
        else
        {
            for (int k = 0; k <= half; ++k)
            {
                const Cd t = bin (k);
                const double cr = rotRe[(size_t) k], ci = rotIm[(size_t) k];
                specRe[(size_t) k] = t.real() * cr - t.imag() * ci;
                specIm[(size_t) k] = t.real() * ci + t.imag() * cr;
            }
        }
        designFft.inverse (specRe.data(), specIm.data(), designIr.data());
        double* g = designIr.data();

        // 2. window
        if (firMode == FirMode::linear)
        {
            const int L = latency, hw = (int) window.size() - 1;
            std::fill (g, g + (L - hw), 0.0);
            std::fill (g + L + hw + 1, g + nKernel, 0.0);
            g[L] *= window[0];
            for (int mm = 1; mm <= hw; ++mm)
            {
                const double v = 0.5 * (g[L + mm] + g[L - mm]) * window[(size_t) mm];   // exact symmetry
                g[L + mm] = v;
                g[L - mm] = v;
            }
        }
        else
        {
            for (int i = taperStart; i < nKernel; ++i)
                g[i] *= window[(size_t) (i - taperStart)];
            for (size_t i = 0; i < fadeIn.size(); ++i)
                g[i] *= fadeIn[i];
            float* head = ks.head.data() + (size_t) kernel * (size_t) blockSize;
            for (int j = 0; j < blockSize; ++j)
                head[j] = (float) g[blockSize - 1 - j];
        }

        // 3. tail partitions: h[p B + j] = g[B + p B + j], each zero-padded to 2B and transformed
        const int B = blockSize;
        std::fill (partIn.begin() + B, partIn.end(), 0.0f);
        for (int p = 0; p < numParts; ++p)
        {
            const double* src = g + B + p * B;   // B + numParts * B <= N
            for (int j = 0; j < B; ++j)
                partIn[(size_t) j] = (float) src[j];
            const size_t off = ((size_t) kernel * (size_t) numParts + (size_t) p) * (size_t) kStride;
            designBlockFft.forward (partIn.data(), ks.re.data() + off, ks.im.data() + off);
        }
    }

    //==============================================================================================================
    // streaming

    static float cleanSample (float x) noexcept
    {
        if (! std::isfinite (x)) return 0.0f;
        if (std::abs (x) < 1.0e-30f) return 0.0f;
        return std::max (-1.0e6f, std::min (1.0e6f, x));
    }

    void writeInput (const float* ch0, const float* ch1, int offset, int len) noexcept
    {
        float* l = inBuf[0].data() + blockSize + pos;
        for (int i = 0; i < len; ++i)
            l[i] = ch0 != nullptr ? cleanSample (ch0[offset + i]) : 0.0f;
        if (chans < 2) return;
        float* r = inBuf[1].data() + blockSize + pos;
        for (int i = 0; i < len; ++i)
            r[i] = ch1 != nullptr ? cleanSample (ch1[offset + i]) : 0.0f;
        if (numTimeDomains < 4) return;
        float* mid = inBuf[2].data() + blockSize + pos;
        float* side = inBuf[3].data() + blockSize + pos;
        for (int i = 0; i < len; ++i)
        {
            mid[i] = 0.5f * (l[i] + r[i]);
            side[i] = 0.5f * (l[i] - r[i]);
        }
    }

    void writeOutput (float* ch0, float* ch1, int offset, int len) noexcept
    {
        const float* o0 = outBuf[0].data() + pos;
        const float* o1 = outBuf[1].data() + pos;
        if (! useHead)
        {
            if (ch0 != nullptr) std::memcpy (ch0 + offset, o0, sizeof (float) * (size_t) len);
            if (ch1 != nullptr) std::memcpy (ch1 + offset, o1, sizeof (float) * (size_t) len);
            return;
        }
        float* h0 = headCur[0].data();
        float* h1 = headCur[1].data();
        computeHead (sets[cur], len, h0, h1);
        if (fading)
        {
            float* n0 = headNext[0].data();
            float* n1 = headNext[1].data();
            computeHead (sets[next], len, n0, n1);
            const float* w = fadeWin.data() + pos;
            for (int i = 0; i < len; ++i)
            {
                h0[i] += w[i] * (n0[i] - h0[i]);
                h1[i] += w[i] * (n1[i] - h1[i]);
            }
        }
        if (ch0 != nullptr)
            for (int i = 0; i < len; ++i) ch0[offset + i] = o0[i] + h0[i];
        if (ch1 != nullptr)
            for (int i = 0; i < len; ++i) ch1[offset + i] = o1[i] + h1[i];
    }

    /** Head taps g[0..B) for the samples at pos .. pos + len - 1 (direct form; the window of B inputs ending at
        sample `pos` of the current block starts at inBuf[pos + 1]). */
    void computeHead (const KernelSet& ks, int len, float* y0, float* y1) const noexcept
    {
        const int B = blockSize;
        auto taps = [&] (int k) { return ks.head.data() + (size_t) k * (size_t) B; };
        auto in = [&] (int d, int i) { return inBuf[d].data() + pos + i + 1; };
        using firdetail::dot;
        switch (ks.topo)
        {
            case Topo::mono:
                for (int i = 0; i < len; ++i) y0[i] = dot (taps (0), in (0, i), B);
                break;
            case Topo::diagIdentical:
                for (int i = 0; i < len; ++i) { y0[i] = dot (taps (0), in (0, i), B); y1[i] = dot (taps (0), in (1, i), B); }
                break;
            case Topo::diagonal:
                for (int i = 0; i < len; ++i) { y0[i] = dot (taps (0), in (0, i), B); y1[i] = dot (taps (1), in (1, i), B); }
                break;
            case Topo::midSide:
                for (int i = 0; i < len; ++i)
                {
                    const float mid = dot (taps (0), in (2, i), B), side = dot (taps (1), in (3, i), B);
                    y0[i] = mid + side;
                    y1[i] = mid - side;
                }
                break;
            case Topo::full:
                for (int i = 0; i < len; ++i)
                {
                    y0[i] = dot (taps (0), in (0, i), B) + dot (taps (1), in (1, i), B);
                    y1[i] = dot (taps (2), in (0, i), B) + dot (taps (3), in (1, i), B);
                }
                break;
        }
    }

    float* fdlPtr (std::vector<float>& v, int domain, int slot) noexcept
    {
        return v.data() + ((size_t) domain * (size_t) numParts + (size_t) slot) * (size_t) kStride;
    }

    void blockBoundary() noexcept
    {
        if (fading) { cur = next; next = -1; fading = false; }          // the fade block has been emitted
        if (pend >= 0) { next = pend; pend = -1; fading = true; }      // the next block crossfades

        // new input block -> FDL (L, R by FFT; M, S as their linear combinations)
        fdlPos = fdlPos + 1 == numParts ? 0 : fdlPos + 1;
        for (int c = 0; c < chans; ++c)
            blockFft.forward (inBuf[c].data(), fdlPtr (fdlRe, c, fdlPos), fdlPtr (fdlIm, c, fdlPos));
        if (chans == 2)
        {
            const float *lr = fdlPtr (fdlRe, 0, fdlPos), *li = fdlPtr (fdlIm, 0, fdlPos);
            const float *rr = fdlPtr (fdlRe, 1, fdlPos), *ri = fdlPtr (fdlIm, 1, fdlPos);
            float *mr = fdlPtr (fdlRe, 2, fdlPos), *mi = fdlPtr (fdlIm, 2, fdlPos);
            float *sr = fdlPtr (fdlRe, 3, fdlPos), *si = fdlPtr (fdlIm, 3, fdlPos);
            for (int k = 0; k < numBinsBlock; ++k)
            {
                mr[k] = 0.5f * (lr[k] + rr[k]); mi[k] = 0.5f * (li[k] + ri[k]);
                sr[k] = 0.5f * (lr[k] - rr[k]); si[k] = 0.5f * (li[k] - ri[k]);
            }
        }
        for (int d = 0; d < numTimeDomains; ++d)
            std::memcpy (inBuf[d].data(), inBuf[d].data() + blockSize, sizeof (float) * (size_t) blockSize);

        // next output block (tail taps)
        computeTail (sets[cur], outBuf[0].data(), outBuf[1].data());
        if (fading)
        {
            computeTail (sets[next], fadeOut[0].data(), fadeOut[1].data());
            for (int c = 0; c < chans; ++c)
            {
                float* o = outBuf[c].data();
                const float* nw = fadeOut[c].data();
                for (int i = 0; i < blockSize; ++i)
                    o[i] += fadeWin[(size_t) i] * (nw[i] - o[i]);
            }
        }
    }

    /** acc += sum_p X_domain[m - p] . H_kernel[p] */
    void accumulate (int out, int domain, const KernelSet& ks, int kernel) noexcept
    {
        float* ar = accRe[out].data();
        float* ai = accIm[out].data();
        const float* hr = ks.re.data() + (size_t) kernel * (size_t) numParts * (size_t) kStride;
        const float* hi = ks.im.data() + (size_t) kernel * (size_t) numParts * (size_t) kStride;
        int slot = fdlPos;
        for (int p = 0; p < numParts; ++p)
        {
            firdetail::complexMultiplyAccumulate (ar, ai, fdlPtr (fdlRe, domain, slot), fdlPtr (fdlIm, domain, slot),
                                                  hr + (size_t) p * (size_t) kStride, hi + (size_t) p * (size_t) kStride, kStride);
            slot = (slot == 0 ? numParts : slot) - 1;
        }
    }

    void computeTail (const KernelSet& ks, float* out0, float* out1) noexcept
    {
        for (int c = 0; c < chans; ++c)
        {
            std::fill (accRe[c].begin(), accRe[c].end(), 0.0f);
            std::fill (accIm[c].begin(), accIm[c].end(), 0.0f);
        }
        switch (ks.topo)
        {
            case Topo::mono:          accumulate (0, 0, ks, 0); break;
            case Topo::diagIdentical: accumulate (0, 0, ks, 0); accumulate (1, 1, ks, 0); break;
            case Topo::diagonal:      accumulate (0, 0, ks, 0); accumulate (1, 1, ks, 1); break;
            case Topo::midSide:
            {
                accumulate (0, 2, ks, 0);
                accumulate (1, 3, ks, 1);
                float *mr = accRe[0].data(), *mi = accIm[0].data(), *sr = accRe[1].data(), *si = accIm[1].data();
                for (int k = 0; k < numBinsBlock; ++k)
                {
                    const float r = mr[k], i = mi[k];
                    mr[k] = r + sr[k]; mi[k] = i + si[k];     // L = M + S
                    sr[k] = r - sr[k]; si[k] = i - si[k];     // R = M - S
                }
                break;
            }
            case Topo::full:
                accumulate (0, 0, ks, 0); accumulate (0, 1, ks, 1);
                accumulate (1, 0, ks, 2); accumulate (1, 1, ks, 3);
                break;
        }
        float* outs[2] = { out0, out1 };
        for (int c = 0; c < chans; ++c)
        {
            blockFft.inverse (accRe[c].data(), accIm[c].data(), ifftBuf.data());
            std::memcpy (outs[c], ifftBuf.data() + blockSize, sizeof (float) * (size_t) blockSize);   // overlap-save
        }
    }

    //==============================================================================================================
    double fs = 48000.0;
    int chans = 1, nKernel = 0, blockSize = 256, numBinsBlock = 257, kStride = 264, numParts = 0;
    int latency = 0, taperStart = 0, numDomains = 1, numTimeDomains = 1;
    FirMode firMode = FirMode::linear;
    bool useHead = false, prepared = false;

    FirTarget target;
    firdetail::SplitRealFft<float> blockFft, designBlockFft;
    firdetail::SplitRealFft<double> designFft;
    std::vector<double> specRe, specIm, designIr, window, fadeIn, rotRe, rotIm;
    std::vector<float> partIn, fadeWin, ifftBuf;

    KernelSet sets[3];
    int cur = 0, next = -1, pend = -1;        // kernel sets: active, fading in, designed and waiting
    bool fading = false, fresh = true;        // fresh: no audio since prepare / reset

    std::vector<float> inBuf[4];            // [L, R, M, S][2B]: previous block | current block
    std::vector<float> fdlRe, fdlIm;        // [domain][partition slot][kStride]
    std::vector<float> outBuf[2], fadeOut[2], headCur[2], headNext[2], accRe[2], accIm[2];
    int pos = 0, fdlPos = 0;
};
} // namespace vernier::dsp
