#pragma once

// VERNIER DSP: FIR engine for the Linear Phase and Natural Phase modes (pure C++17, no JUCE).
//
//   FirEngine fir;
//   fir.prepare (48000.0, 512, 16384, FirMode::linear, 2);      // allocates; target = identity
//   auto& t = fir.editTarget();                                   // t.ll / lr / rl / rr sized numBins()
//   ... fill t (bin k is frequency k * fs / kernelLength) ...
//   fir.commitTarget();                                           // stages the target, RT-safe, cheap
//   fir.process (channels, 2, numSamples);                        // any numSamples, any chunking
//
// Convolution: uniformly partitioned overlap-save (UPOLS; Stockham 1966, Soo & Pang 1990, Wefers 2015,
// "Partitioned convolution algorithms for real-time auralization", ch. 5) plus a direct-form head (Gardner 1995,
// "Efficient convolution without input-output delay"). The input is cut into blocks of B samples (the partition);
// every block is transformed once (FFT of 2B real points: the previous and the current block) and pushed into a
// frequency-domain delay line (FDL). The kernel's taps from B on are cut into partitions of B taps, each zero-padded
// to 2B and transformed once at design time. One output block is
//     Y = sum_p X[m - p] . H[p]        (complex multiply-accumulate per bin)
// followed by one inverse FFT whose second half is the linear convolution (overlap-save discards the wrapped first
// half). A block can only be computed once all of its B input samples are in, so UPOLS delays by B samples: the
// partitions are loaded as h[j] = g[B + j] (taps g[B .. N), N / B - 1 partitions), which absorbs that delay, and
// the first B taps g[0 .. B) are computed directly in the time domain per sample (the head). The engine's output
// is exactly g * x for the whole designed kernel g, so an impulse in appears at exactly latencySamples().
// Partition B: 256 up to N = 16384, 512 above. Per output sample the head costs B MACs and the partitions about
// 4 N / B real MACs, so the cost is lowest near B = sqrt (4 N) (256 at N = 16384, 512 at N = 65536).
//
//   Linear:  latency L = N / 2. g is the zero-phase target shifted to L and windowed by a symmetric window centred
//            on L spanning [1, N - 1] (2L - 1 taps, the whole kernel; g[0] would pair with g[N]): exactly linear
//            phase, and the full length N sets the frequency resolution at every N.
//   Natural: latency P = a small pre-delay (64 .. 256 samples, 64 at <= 48 kHz, scaled with fs).
//
// Kernel design: the target spectrum for bins k = 0..N/2 is multiplied by the latency's phase ramp
// exp(-j 2 pi k D / N) (D = L or P), inverse transformed (N points, double), windowed, split into the head /
// partitions and transformed (2B points each). Windows:
//   Linear:  w = 1 - (1 - k)^2 with k a Kaiser window (beta 12) over the symmetric span. Windowing the
//            frequency-sampled impulse response smooths the target (spectral convolution with W); one Van Cittert
//            correction step (design, measure, add the error back, design again) is exactly this window, so it is
//            applied directly. It keeps the Kaiser's far side lobes (x2) but is much flatter around the centre
//            (measured, N 16384 at 48 kHz: a +12 dB bell 10 bins wide is off by 0.21 dB with it, 0.58 dB with a plain
//            Kaiser beta 10; a brickwall low cut keeps a stop band near -107 dB).
//   Natural: one-sided half-Hann taper over the second half of the kernel (the causal response is never touched
//            before N/2). The acausal pre-ringing kept in front of the pre-delay is faded in over its first half,
//            [0, P/2): cutting it off abruptly at -P was the dominant error (10x lower complex error up to 0.45 fs
//            with the fade, measured).
//            Nyquist: a real FIR has a real response at fs/2, but an analog target generally does not (a one-pole
//            low pass is at -88 degrees there). Feeding it as is leaves a phase jump at fs/2 in the periodic
//            spectrum (H(pi + d) = conj H(pi - d)); its two-sided ringing is cut at -P and shows up as magnitude
//            ripple over the top few percent of the band (0.66 dB at 0.47..0.49 fs, 4 dB just below fs/2, measured).
//            So the target keeps its magnitude and its phase is eased, by a raised cosine from kEaseStart (0.46 fs)
//            to fs/2, to the multiple of pi nearest its phase at Nyquist: target * exp (j w(f) delta). The phase is
//            then exact below 0.46 fs, at most 90 degrees off at fs/2, and the magnitude holds to fs/2.
//
// Design scheduling: commitTarget() copies the bins the target's topology reads into one of two staging buffers
// (so the caller may keep editing) and returns. The design runs in steps at partition boundaries inside process(),
// at most kDesignBudget of work per boundary. Steps: spectrum chunks of 4096 bins; the N-point inverse FFT in
// slices (packing and bit reversal in slices of 8192 points, then one butterfly pass each); the window; groups of
// 4096 / B partition FFTs. Each step has a fixed weight precomputed from its size (cost units of about one
// microsecond, calibrated against measured step times), so the schedule is deterministic and independent of the
// host's block size. Once a kernel set is complete it crossfades in. A commit that arrives while a design is
// running is staged and designed next (the latest staged commit wins), so a continuous stream of commits still
// updates the sound at the design rate instead of restarting forever. A commit with no audio history (after
// prepare() or reset(), before the next process()) runs up to kImmediateBudget of the design inside
// commitTarget(): when that completes the set (designCost (kernels) <= kImmediateBudget) it applies without a fade,
// as there is nothing to fade from; otherwise the rest runs at the next boundaries and fades in. reset() continues
// an outstanding design the same way. prepare() (not real time) designs the identity to completion. So every
// real-time call is bounded: kDesignBudget per boundary in process(), kImmediateBudget in commitTarget() / reset()
// (measured times in the unit test).
//
// Channel matrix (stereo): out_L = H_LL in_L + H_LR in_R, out_R = H_RL in_L + H_RR in_R. Fast paths:
//   diagonal && identicalLR   one kernel (ll) for both channels
//   diagonal                  ll and rr (cross kernels skipped)
//   identicalLR, not diagonal symmetric matrix (H_RR = H_LL, H_RL = H_LR, the mid/side case): it is diagonal in
//                             mid / side, so the engine designs H_LL + H_LR (mid) and H_LL - H_LR (side) and
//                             runs two convolutions on M = (L + R) / 2 and S = (L - R) / 2: same cost as
//                             diagonal stereo. rr / rl are not read.
//   neither                   full 2x2 matrix, four kernels
// The flags are promises the caller makes (a true flag means those bins are not read). When a flag is false the
// engine checks the bins at commit and still takes the cheaper path when it is exact: lr and rl all zero ->
// diagonal; rr == ll (and rl == lr) bit for bit -> identical / mid-side. Mono (numChannels 1) uses ll only.
// Linear mode reads the real part of the targets (zero phase, may be negative); natural mode reads them as complex.
//
// Crossfade: at the partition boundary where a new kernel set is ready, the engine computes one block (head and
// tail) with the old and the new set and blends them with a raised-cosine fade over that block (B samples), then
// continues with the new set. Because the FDL holds the input history, the new set applies to the whole history
// from then on: the fade is the only transition.
//
// Threading: process(), commitTarget() and reset() must not run concurrently (call them from the audio thread, or
// serialise them). After prepare() nothing allocates, locks or throws. Non-finite input samples are read as 0,
// |x| is limited to 1e6 and |x| < 1e-15 (-300 dBFS) is read as 0; design taps below 1e-20 are stored as 0. The
// floors keep the float FFT / multiply-accumulate path out of subnormal numbers on quiet input without relying on
// the host's flush-to-zero mode (measured, linear N 16384 stereo at 1e-29 rms input: 30 % of a core with a 1e-30 input floor and no
// tap floor, 0.5 % with these). Non-finite
// target bins read as 0 and |target| is limited to 1e6 (+120 dB), so the state is always finite. Processing is
// deterministic and independent of how the host chunks the audio.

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
    packing as in RealFft (z[n] = x[2n] + j x[2n+1]). The inverse can also run pass by pass (inverseStage), so a
    caller can spread one long transform over several calls. */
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
        tiled = m >= kTiledMin;
        parts = tiled ? std::max (1, m / 8192) : 1;
        tr.assign (tiled ? (size_t) m : 0, (T) 0);
        ti.assign (tiled ? (size_t) m : 0, (T) 0);

        // pass plan of the half-size complex FFT: stages 1-2 as one radix-4 pass, then stage pairs (h, 2h) for
        // h = 4, 16, 64, .., then one radix-2 stage h = m/2 when log2 m is odd
        passes.clear();
        passes.push_back ({ 0, 0 });
        int h = 4;
        for (; 4 * h <= m; h <<= 2) passes.push_back ({ 1, h });
        if (h < m) passes.push_back ({ 2, h });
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
        const int stages = inverseStages();
        for (int s = 0; s < stages; ++s)
            inverseStage (s, inRe, inIm, out);
    }

    /** Number of passes of inverse(): packing, for n >= 2 kTiledMin the bit-reversal permutation, the complex FFT
        passes, unpacking. Packing and permutation are cut into `parts` slices (one per 8192 complex points), so
        none of those stages costs more than one butterfly pass over the whole transform. */
    int inverseStages() const noexcept { return (int) passes.size() + 1 + (tiled ? 2 * parts : parts); }

    /** Stage s of inverse(): the first stages read the input bins, the last one writes `out`. Running the stages
        0 .. inverseStages() - 1 in order is exactly inverse(); in between, the instance may not be used for
        anything else (the work buffers hold the transform in flight). */
    void inverseStage (int s, const T* inRe, const T* inIm, T* out) noexcept
    {
        if (s < parts)
        {
            if (tiled) packInverseTo<true> (inRe, inIm, tr.data(), ti.data(), s);
            else       packInverseTo<false> (inRe, inIm, wr.data(), wi.data(), s);
            return;
        }
        s -= parts;
        if (tiled)
        {
            if (s < parts) { permuteTiled (s); return; }
            s -= parts;
        }
        if (s < (int) passes.size()) runPass (passes[(size_t) s], wr.data(), wi.data());
        else unpackInverse (out);
    }

    /** Relative cost of inverseStage (s) per point of the transform, in units of one butterfly pass (measured,
        x86-64 SSE2, inside the engine with caches as process() leaves them: the packing and the permutation move
        data in a cache-unfriendly order). */
    double inverseStageCost (int s) const noexcept
    {
        if (s < parts) return (tiled ? 1.7 : 2.5) / parts;
        if (tiled && s < 2 * parts) return 9.5 / parts;
        return s == inverseStages() - 1 ? 1.1 : 1.0;
    }

private:
    struct Pass { int kind, h; };   // kind 0: stages 1-2 (radix 4), 1: stages h and 2h fused, 2: stage h = m/2

    /** From this half size on, inverse() packs in natural order and permutes in 8 x 8 tiles: a direct scatter to
        bit-reversed positions misses the cache on every store once the arrays leave L1 (measured: 207 us of a
        467 us inverse at n = 65536, 162 us scattered vs 130 us packed + tiled in a warm loop). */
    static constexpr int kTiledMin = 2048;

    /** Bit-reversal permutation tr / ti -> wr / wi by tiles (Carter & Gatlin 1998, "Towards an optimal
        bit-reversal permutation program"): with i = a 2^(b-3) + c 2^3 + d (a, d < 8), rev(i) = rev3(d) 2^(b-3) +
        rev(c 2^3) + rev3(a), so for one c the 64 moves read 8 whole cache lines and write 8 whole lines. Slice
        `part` of `parts` handles its share of the tiles c. */
    void permuteTiled (int part) noexcept
    {
        static constexpr int rev3[8] = { 0, 4, 2, 6, 1, 5, 3, 7 };
        int b = 0;
        while ((1 << b) < m) ++b;
        const int sh = b - 3;
        const T* sr = tr.data();
        const T* si = ti.data();
        T* re = wr.data();
        T* im = wi.data();
        T bufRe[64], bufIm[64];
        const int tiles = (m >> 6) / parts;
        for (int c = part * tiles; c < (part + 1) * tiles; ++c)
        {
            // through a 64-element buffer: whole source lines in, whole destination lines out (the 8 rows of a
            // tile are 2^(b-3) apart, i.e. in one cache set; interleaving reads and writes thrashed it)
            for (int a = 0; a < 8; ++a)
            {
                const int src = (a << sh) | (c << 3);
                for (int d = 0; d < 8; ++d) { bufRe[a * 8 + d] = sr[src + d]; bufIm[a * 8 + d] = si[src + d]; }
            }
            const int mid = bitrev[(size_t) (c << 3)];
            for (int d = 0; d < 8; ++d)
            {
                T* dr = re + ((rev3[d] << sh) | mid);
                T* di = im + ((rev3[d] << sh) | mid);
                for (int a = 0; a < 8; ++a) { dr[rev3[a]] = bufRe[a * 8 + d]; di[rev3[a]] = bufIm[a * 8 + d]; }
            }
        }
    }

    /** Z[k] of the inverse into re / im, at k (Natural, permuted afterwards) or at bitrev[k]; slice `part` of
        `parts` handles its share of the pairs (k, m - k). */
    template <bool Natural>
    void packInverseTo (const T* inRe, const T* inIm, T* re, T* im, int part) noexcept
    {
        auto at = [this] (int k) noexcept { return Natural ? k : bitrev[(size_t) k]; };
        // Z[k] = E + j O with E = (X[k] + conj X[m-k]) / 2 and O = (X[k] - conj X[m-k]) conj(W^k) / 2 (the 1/2 is
        // folded into the final scale). The inverse complex FFT runs as conj (FFT (conj Z)). With a = X[k] +
        // conj X[m-k], p = conj(W^k) (X[k] - conj X[m-k]): Z[k] = a + j p and Z[m-k] = conj a + j conj p.
        if (part == 0)
        {
            const T a = inRe[0] + inRe[m], d = inRe[0] - inRe[m];   // DC and Nyquist are real
            re[0] = a;
            im[0] = -d;
        }
        const int pairs = (m / 2) / parts;
        for (int k = 1 + part * pairs; k <= (part + 1) * pairs; ++k)
        {
            const int c = m - k;
            const T xr = inRe[k], xi = inIm[k], yr = inRe[c], yi = -inIm[c];   // X[k], conj X[m-k]
            const T ar = xr + yr, ai = xi + yi;
            const T dr = xr - yr, di = xi - yi;
            const T wcr = spr[(size_t) k], wci = spi[(size_t) k];
            const T pr = wcr * dr + wci * di, pi = wcr * di - wci * dr;
            const int rk = at (k);
            re[rk] = ar - pi;       // Re (a + j p)
            im[rk] = -(ai + pr);    // -Im (a + j p): conjugated input
            if (c != k)
            {
                const int rc = at (c);
                re[rc] = ar + pi;   // Re (conj a + j conj p)
                im[rc] = ai - pr;   // -Im (conj a + j conj p)
            }
        }
    }

    void unpackInverse (T* out) noexcept
    {
        const T* re = wr.data();
        const T* im = wi.data();
        const T scale = (T) 1 / (T) n;
        for (int i = 0; i < m; ++i)
        {
            out[2 * i] = re[i] * scale;
            out[2 * i + 1] = -im[i] * scale;
        }
    }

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

    void runPass (const Pass& p, T* re, T* im) noexcept
    {
        if (p.kind == 0)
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
        }
        else if (p.kind == 1)
        {
            const int h = p.h;
            const T *c1r = twr.data() + h, *c1i = twi.data() + h, *c2r = twr.data() + 2 * h, *c2i = twi.data() + 2 * h;
            for (int i = 0; i < m; i += 4 * h)
                butterflies2 (re + i, im + i, re + i + h, im + i + h, re + i + 2 * h, im + i + 2 * h,
                              re + i + 3 * h, im + i + 3 * h, c1r, c1i, c2r, c2i, h);
        }
        else
        {
            butterflies (re, im, re + p.h, im + p.h, twr.data() + p.h, twi.data() + p.h, p.h);
        }
    }

    /** Forward complex FFT of size m in place, input in bit-reversed order, output in natural order. */
    void complexFft (T* re, T* im) noexcept
    {
        for (const auto& p : passes)
            runPass (p, re, im);
    }

    int n = 0, m = 0, parts = 1;
    bool tiled = false;
    std::vector<int> bitrev;
    std::vector<T> twr, twi, spr, spi, wr, wi, tr, ti;
    std::vector<Pass> passes;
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
    /** Natural phase: fraction of fs where the phase easing towards a real Nyquist response starts. */
    static constexpr double kEaseStart = 0.46;
    /** Input samples with |x| below this (-300 dBFS) are read as 0 (keeps the float path out of subnormals). */
    static constexpr float kInputFloor = 1.0e-15f;
    /** Designed taps with |g| below this are stored as 0 (-400 dB; no subnormal kernel taps or products). */
    static constexpr double kTapFloor = 1.0e-20;
    /** Design work done per partition boundary, in the cost units of the step weights (about one microsecond
        each on the reference machine, x86-64 SSE2 at -O2; see prepareDesignProgram). */
    static constexpr double kDesignBudget = 250.0;
    /** Design work commitTarget() / reset() may do at once when there is no audio history (cost units as above;
        about 1.1 ms measured on cold caches right after reset()). A set whose designCost() fits (e.g. 2 kernels up
        to N 16384, 1 up to N 32768, 4 up to N 8192) then applies at once; a larger one finishes at the following
        partition boundaries and fades in. */
    static constexpr double kImmediateBudget = 700.0;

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

        blockSize = nKernel <= 16384 ? 256 : 512;   // ~ sqrt (4 N): head cost B vs partition cost 4 N / B per sample
        numBinsBlock = blockSize + 1;
        kStride = blockSize + 8;                     // multiple of 8 (vector loops); bins > B stay 0
        numParts = nKernel / blockSize - 1;          // taps g[B .. N - 1]; the head computes g[0 .. B)

        if (firMode == FirMode::linear)
        {
            latency = nKernel / 2;
        }
        else
        {
            latency = (int) std::lround (64.0 * fs / 48000.0);
            latency = std::max (64, std::min (256, latency));
        }

        const int order2B = (blockSize == 256) ? 9 : 10;
        blockFft.prepare (order2B);
        designBlockFft.prepare (order2B);
        designFft.prepare (order);

        const size_t S = (size_t) kStride, B = (size_t) blockSize;
        const size_t half = (size_t) nKernel / 2 + 1;
        const int maxKernels = chans == 2 ? 4 : 1;
        for (auto& ks : sets)
        {
            ks.re.assign ((size_t) maxKernels * (size_t) numParts * S, 0.0f);
            ks.im.assign ((size_t) maxKernels * (size_t) numParts * S, 0.0f);
            ks.head.assign ((size_t) maxKernels * B, 0.0f);
            ks.topo = Topo::mono;
        }
        for (auto& st : staged)
        {
            for (int v = 0; v < 4; ++v)
                st.bins[v].assign (v < maxKernels ? half : 0, Cd {});
            st.topo = Topo::mono;
        }

        numDomains = chans == 2 ? 4 : 1;      // L (R, M, S): spectra of M / S are formed from L / R per block
        for (int d = 0; d < 4; ++d)
            inBuf[d].assign (d < numDomains ? 2 * B : 0, 0.0f);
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
        partIn.assign (2 * B, 0.0f);   // the upper half stays 0 (zero padding of every partition)

        fadeWin.resize (B);
        for (size_t i = 0; i < B; ++i)
            fadeWin[i] = (float) (0.5 - 0.5 * std::cos (kPi * ((double) i + 0.5) / (double) B));

        specRe.assign (half, 0.0);
        specIm.assign (half, 0.0);
        designIr.assign ((size_t) nKernel, 0.0);

        if (firMode == FirMode::linear)
        {
            // symmetric window over m = -Hw..Hw around L, Hw = L - 1 (span [1, N - 1]); stored for m = 0..Hw
            const int hw = latency - 1;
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
            easeW.clear();
            easeFrom = (int) half;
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
            // Nyquist phase easing: raised cosine 0 -> 1 from kEaseStart * fs to fs / 2 (bins easeFrom .. N/2)
            easeFrom = (int) std::ceil (kEaseStart * (double) nKernel);
            easeW.resize (half - (size_t) easeFrom);
            for (size_t i = 0; i < easeW.size(); ++i)
            {
                const double rel = (double) ((size_t) easeFrom + i) / (double) nKernel;   // f / fs
                const double x = (rel - kEaseStart) / (0.5 - kEaseStart);
                easeW[i] = 0.5 - 0.5 * std::cos (kPi * std::max (0.0, std::min (1.0, x)));
            }
        }

        prepareDesignProgram();

        // the target starts as identity
        target.ll.assign (half, std::complex<double> (1.0, 0.0));
        target.rr.assign (half, std::complex<double> (1.0, 0.0));
        target.lr.assign (half, std::complex<double> (0.0, 0.0));
        target.rl.assign (half, std::complex<double> (0.0, 0.0));
        target.diagonal = true;
        target.identicalLR = true;

        prepared = true;
        cur = 0; next = -1; ready = -1; queued = -1;
        job = Job {};
        fading = false;
        fresh = true;
        stageTarget (0);  // prepare() is not real-time: the identity design runs to completion here
        queued = 0;
        runDesign (1.0e30);
        cur = ready;
        ready = -1;
        reset();
    }

    /** Linear: kernelLength / 2; natural: a fixed small pre-delay (64 .. 256 samples, scaled with fs). */
    int latencySamples() const noexcept { return latency; }
    int numBins() const noexcept { return nKernel / 2 + 1; }
    int kernelLength() const noexcept { return nKernel; }
    int partitionSize() const noexcept { return blockSize; }
    int numPartitions() const noexcept { return numParts; }
    /** Taps computed directly in the time domain (the partition size, both modes). */
    int headLength() const noexcept { return blockSize; }
    FirMode mode() const noexcept { return firMode; }
    /** Kernels the active set runs (1: one shared, 2: diagonal or mid/side, 4: full matrix). */
    int numActiveKernels() const noexcept { return prepared ? kernelCount (sets[cur].topo) : 0; }
    /** True while committed design work is outstanding (a design running or staged). */
    bool isDesigning() const noexcept { return job.active || queued >= 0; }
    /** True while a committed target has not yet fully replaced the previous one (designing, waiting or fading). */
    bool isTransitioning() const noexcept { return fading || ready >= 0 || isDesigning(); }
    /** Total design work of a kernel set of `kernels` kernels (cost units; compare with kImmediateBudget). */
    double designCost (int kernels) const noexcept
    {
        double w = 0.0;
        for (double c : stepCost) w += c;
        return w * kernels;
    }
    /** Partition boundaries one full design of a kernel set of `kernels` kernels takes at kDesignBudget. */
    int designBoundaries (int kernels) const noexcept
    {
        int boundaries = 0, step = 0, k = 0;
        while (k < kernels)
        {
            ++boundaries;
            double used = 0.0;
            while (k < kernels)
            {
                const double w = stepCost[(size_t) step];
                if (used > 0.0 && used + w > kDesignBudget) break;
                used += w;
                if (++step == kernelSteps) { step = 0; ++k; }
            }
        }
        return boundaries;
    }

    FirTarget& editTarget() noexcept { return target; }

    /** Stages the target (a copy of the bins its topology reads; RT-safe, no allocation). The design then runs in
        bounded steps at the next partition boundaries and crossfades in when complete. With no audio history
        (after prepare() or reset(), before the next process()) the design runs here, up to kImmediateBudget, and
        a set completed that way applies at once without a fade (there is nothing to fade from). */
    void commitTarget() noexcept
    {
        if (! prepared) return;
        if (fresh)
        {
            job.active = false;   // anything older is superseded
            ready = -1;
            stageTarget (0);
            queued = 0;
            runDesign (kImmediateBudget);
            if (ready >= 0) { cur = ready; ready = -1; }
            return;
        }
        const int s = job.active ? 1 - job.stage : 0;
        stageTarget (s);
        queued = s;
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

    /** Clears the audio history. Committed work takes effect at once: a running crossfade or a set waiting for one
        completes, and an outstanding design continues here up to kImmediateBudget (when it completes, it applies
        without a fade; otherwise it finishes at the next partition boundaries and fades in). */
    void reset() noexcept
    {
        if (! prepared) return;
        if (fading) { cur = next; next = -1; fading = false; }
        if (queued >= 0) job.active = false;   // the staged commit supersedes a design in progress
        runDesign (kImmediateBudget);
        if (ready >= 0) { cur = ready; ready = -1; }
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
        std::vector<float> head;     // [kernel][B], taps g[0..B) reversed
    };

    using Cd = std::complex<double>;

    /** A committed target: the bins its topology reads (mono / identical: ll; diagonal: ll, rr; mid/side: ll, lr;
        full: ll, lr, rl, rr, in that order). */
    struct Staged
    {
        Topo topo = Topo::mono;
        std::vector<Cd> bins[4];
    };

    /** Kernel `k` of a set: bins[a] + sign * bins[b] of its staged target (b < 0: none). */
    struct KernelSrc { int a, b; double sign; };

    /** A design in progress: staged target -> kernel set `slot`, at kernel `kernel`, step `step` of its program. */
    struct Job
    {
        bool active = false;
        int stage = 0, slot = 0, kernel = 0, step = 0;
        double ease = 0.0;   // natural: phase correction at Nyquist (radians) of the current kernel
    };

    //==============================================================================================================
    // design: topology and staging

    static int kernelCount (Topo t) noexcept
    {
        switch (t)
        {
            case Topo::mono: case Topo::diagIdentical: return 1;
            case Topo::diagonal: case Topo::midSide: return 2;
            case Topo::full: return 4;
        }
        return 1;
    }

    static KernelSrc kernelSource (Topo t, int k) noexcept
    {
        switch (t)
        {
            case Topo::mono: case Topo::diagIdentical: return { 0, -1, 0.0 };
            case Topo::diagonal: case Topo::full: return { k, -1, 0.0 };
            case Topo::midSide: return { 0, 1, k == 0 ? 1.0 : -1.0 };   // mid: H_LL + H_LR, side: H_LL - H_LR
        }
        return { 0, -1, 0.0 };
    }

    /** Bin k of v, missing bins (short vector) read as 0. */
    static Cd binAt (const std::vector<Cd>& v, size_t k) noexcept { return k < v.size() ? v[k] : Cd {}; }

    /** Bit-exact zero over the bins the mode reads (linear: real parts). */
    bool allZero (const std::vector<Cd>& v) const noexcept
    {
        const size_t nb = (size_t) numBins(), n = std::min (nb, v.size());
        const bool lin = firMode == FirMode::linear;
        for (size_t k = 0; k < n; ++k)
            if (! same (v[k].real(), 0.0) || (! lin && ! same (v[k].imag(), 0.0))) return false;
        return true;
    }

    /** Bit-exact equality over the bins the mode reads (linear: real parts). NaN never compares equal. */
    bool sameBins (const std::vector<Cd>& a, const std::vector<Cd>& b) const noexcept
    {
        const size_t nb = (size_t) numBins();
        const bool lin = firMode == FirMode::linear;
        for (size_t k = 0; k < nb; ++k)
        {
            const Cd x = binAt (a, k), y = binAt (b, k);
            if (! same (x.real(), y.real()) || (! lin && ! same (x.imag(), y.imag()))) return false;
        }
        return true;
    }

    /** The cheapest topology that reproduces the target exactly (the flags first, then the bins). */
    Topo topologyOf (const FirTarget& t) const noexcept
    {
        if (chans == 1) return Topo::mono;
        bool diag = t.diagonal, ident = t.identicalLR;
        if (! diag && allZero (t.lr) && (ident || allZero (t.rl))) diag = true;
        if (diag)
        {
            if (! ident && sameBins (t.rr, t.ll)) ident = true;
            return ident ? Topo::diagIdentical : Topo::diagonal;
        }
        if (! ident && sameBins (t.rr, t.ll) && sameBins (t.rl, t.lr)) ident = true;
        return ident ? Topo::midSide : Topo::full;
    }

    void stageTarget (int s) noexcept
    {
        Staged& st = staged[s];
        st.topo = topologyOf (target);
        auto copy = [] (const std::vector<Cd>& src, std::vector<Cd>& dst) noexcept {
            const size_t n = std::min (src.size(), dst.size());
            std::copy_n (src.begin(), n, dst.begin());
            std::fill (dst.begin() + (std::ptrdiff_t) n, dst.end(), Cd {});
        };
        switch (st.topo)
        {
            case Topo::mono:
            case Topo::diagIdentical: copy (target.ll, st.bins[0]); break;
            case Topo::diagonal:      copy (target.ll, st.bins[0]); copy (target.rr, st.bins[1]); break;
            case Topo::midSide:       copy (target.ll, st.bins[0]); copy (target.lr, st.bins[1]); break;
            case Topo::full:
                copy (target.ll, st.bins[0]); copy (target.lr, st.bins[1]);
                copy (target.rl, st.bins[2]); copy (target.rr, st.bins[3]);
                break;
        }
    }

    //==============================================================================================================
    // design: the step program of one kernel and its scheduling

    /** One kernel = nSpec spectrum chunks, nFft inverse-FFT passes, the window, nPart groups of partition FFTs.
        Each step's weight (cost units ~ microseconds on the reference machine) comes from per-element costs
        measured there (x86-64, SSE2, g++ -O2; see the unit test's "design steps" lines): they only have to be
        proportional to the real cost, the budget per boundary is what bounds it. */
    void prepareDesignProgram()
    {
        const int half = nKernel / 2 + 1;
        nSpec = (half + kSpecChunk - 1) / kSpecChunk;
        nFft = designFft.inverseStages();
        partChunk = 4096 / blockSize;
        nPart = (numParts + partChunk - 1) / partChunk;
        kernelSteps = nSpec + nFft + 1 + nPart;
        stepCost.assign ((size_t) kernelSteps, 0.0);

        const bool nat = firMode == FirMode::natural;
        const double m = (double) nKernel / 2.0;
        for (int s = 0; s < nSpec; ++s)
        {
            const int k0 = s * kSpecChunk, k1 = std::min (half, k0 + kSpecChunk);
            const int eased = nat ? std::max (0, k1 - std::max (k0, easeFrom)) : 0;
            stepCost[(size_t) s] = kCostStep + (double) (k1 - k0) * (nat ? kCostSpecNatural : kCostSpecLinear)
                                   + (double) eased * kCostEase;
        }
        for (int s = 0; s < nFft; ++s)
            stepCost[(size_t) (nSpec + s)] = kCostStep + m * kCostFftPoint * designFft.inverseStageCost (s);
        stepCost[(size_t) (nSpec + nFft)] = kCostStep + (double) nKernel * (nat ? kCostWindowNatural : kCostWindowLinear);
        for (int s = 0; s < nPart; ++s)
        {
            const int count = std::min (partChunk, numParts - s * partChunk);
            stepCost[(size_t) (nSpec + nFft + 1 + s)] = kCostStep + (double) count * (double) (2 * blockSize) * kCostPartPoint;
        }
    }

    /** Runs design steps until `budget` is used (at least one step when there is work). */
    void runDesign (double budget) noexcept
    {
        double used = 0.0;
        for (;;)
        {
            if (! job.active && (queued < 0 || ! startJob())) return;
            const double w = stepCost[(size_t) job.step];
            if (used > 0.0 && used + w > budget) return;
            used += w;
            runStep();
        }
    }

    bool startJob() noexcept
    {
        int slot = -1;
        for (int s = 0; s < 3; ++s)
            if (s != cur && s != next && s != ready) { slot = s; break; }
        if (slot < 0) return false;   // cannot happen (runDesign never runs during a fade); keep the commit staged
        job.active = true;
        job.stage = queued;
        job.slot = slot;
        job.kernel = 0;
        job.step = 0;
        job.ease = 0.0;
        queued = -1;
        sets[slot].topo = staged[job.stage].topo;
        return true;
    }

    void runStep() noexcept
    {
        const Staged& st = staged[job.stage];
        KernelSet& ks = sets[job.slot];
        const KernelSrc src = kernelSource (st.topo, job.kernel);
        int s = job.step;
        if (s < nSpec)
        {
            if (s == 0) job.ease = nyquistEase (st, src);
            fillSpectrum (st, src, s * kSpecChunk, job.ease);
        }
        else if ((s -= nSpec) < nFft)
            designFft.inverseStage (s, specRe.data(), specIm.data(), designIr.data());
        else if ((s -= nFft) == 0)
            windowKernel (ks, job.kernel);
        else
            transformPartitions (ks, job.kernel, (s - 1) * partChunk);

        if (++job.step == kernelSteps)
        {
            job.step = 0;
            if (++job.kernel == kernelCount (st.topo))
            {
                ready = job.slot;   // a set still waiting for its fade is superseded (its slot is free again)
                job.active = false;
            }
        }
    }

    //==============================================================================================================
    // design: the steps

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

    static double cleanReal (double v) noexcept
    {
        if (std::abs (v) <= 1.0e6) return v;   // false for NaN
        if (! std::isfinite (v)) return 0.0;
        return v > 0.0 ? 1.0e6 : -1.0e6;
    }

    /** Natural mode: the phase correction delta that makes the kernel's Nyquist bin real, delta = (multiple of pi
        nearest arg H(fs/2)) - arg H(fs/2), |delta| <= pi/2 (see the header comment). */
    double nyquistEase (const Staged& st, const KernelSrc& src) const noexcept
    {
        if (firMode == FirMode::linear) return 0.0;
        const size_t h = (size_t) nKernel / 2;
        Cd t = st.bins[src.a][h];
        if (src.b >= 0) t += src.sign * st.bins[src.b][h];
        t = cleanBin (t);
        const double phi = std::arg (t);   // 0 for a zero bin
        return std::round (phi / kPi) * kPi - phi;
    }

    /** Spectrum bins k0 .. k0 + chunk of the current kernel, with the latency's phase ramp (and, natural, the
        Nyquist easing). */
    void fillSpectrum (const Staged& st, const KernelSrc& src, int k0, double ease) noexcept
    {
        const int k1 = std::min (nKernel / 2 + 1, k0 + kSpecChunk);
        const Cd* a = st.bins[src.a].data();
        const Cd* b = src.b >= 0 ? st.bins[src.b].data() : nullptr;
        if (firMode == FirMode::linear)
        {
            for (int k = k0; k < k1; ++k)   // zero phase (real part) * exp(-j pi k): centre at N/2
            {
                double v = a[k].real();
                if (b != nullptr) v += src.sign * b[k].real();
                v = cleanReal (v);
                specRe[(size_t) k] = (k & 1) ? -v : v;
                specIm[(size_t) k] = 0.0;
            }
            return;
        }
        for (int k = k0; k < k1; ++k)
        {
            Cd t = a[k];
            if (b != nullptr) t += src.sign * b[k];
            t = cleanBin (t);
            double cr = rotRe[(size_t) k], ci = rotIm[(size_t) k];
            if (k >= easeFrom)
            {
                const double e = easeW[(size_t) (k - easeFrom)] * ease;   // rotate the ramp by exp(j e)
                const double c = std::cos (e), s = std::sin (e);
                const double r = cr * c - ci * s;
                ci = cr * s + ci * c;
                cr = r;
            }
            specRe[(size_t) k] = t.real() * cr - t.imag() * ci;
            specIm[(size_t) k] = t.real() * ci + t.imag() * cr;
        }
    }

    static float toFloat (double v) noexcept { return std::abs (v) < kTapFloor ? 0.0f : (float) v; }

    /** Window of the inverse-transformed kernel (designIr), then the head taps g[0..B) (reversed for the dot). */
    void windowKernel (KernelSet& ks, int kernel) noexcept
    {
        double* g = designIr.data();
        if (firMode == FirMode::linear)
        {
            const int L = latency, hw = (int) window.size() - 1;   // hw = L - 1: span [1, N - 1]
            g[0] = 0.0;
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
        }
        float* head = ks.head.data() + (size_t) kernel * (size_t) blockSize;
        for (int j = 0; j < blockSize; ++j)
            head[j] = toFloat (g[blockSize - 1 - j]);
    }

    /** Partitions p0 .. p0 + partChunk: h[p B + j] = g[B + p B + j], each zero-padded to 2B and transformed. */
    void transformPartitions (KernelSet& ks, int kernel, int p0) noexcept
    {
        const int B = blockSize, p1 = std::min (numParts, p0 + partChunk);
        const double* g = designIr.data();
        for (int p = p0; p < p1; ++p)
        {
            const double* src = g + B + p * B;   // B + numParts * B == N
            for (int j = 0; j < B; ++j)
                partIn[(size_t) j] = toFloat (src[j]);
            const size_t off = ((size_t) kernel * (size_t) numParts + (size_t) p) * (size_t) kStride;
            designBlockFft.forward (partIn.data(), ks.re.data() + off, ks.im.data() + off);
        }
    }

    //==============================================================================================================
    // streaming

    static float cleanSample (float x) noexcept
    {
        if (! std::isfinite (x) || std::abs (x) < kInputFloor) return 0.0f;   // below -300 dBFS: 0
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
        runDesign (kDesignBudget);                                     // bounded design work (no fade running)
        if (ready >= 0) { next = ready; ready = -1; fading = true; }   // the next block crossfades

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
        for (int d = 0; d < numDomains; ++d)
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
    // step costs (cost units per element, measured on the reference machine; see prepareDesignProgram)
    static constexpr int kSpecChunk = 4096;
    static constexpr double kCostStep = 0.5;                                          // per step
    static constexpr double kCostSpecLinear = 0.002, kCostSpecNatural = 0.0026, kCostEase = 0.008;   // per bin
    static constexpr double kCostFftPoint = 0.0009;                                   // per complex point and pass
    static constexpr double kCostWindowLinear = 0.0007, kCostWindowNatural = 0.00035; // per tap
    static constexpr double kCostPartPoint = 0.0032;                                  // per point of a 2B FFT

    double fs = 48000.0;
    int chans = 1, nKernel = 0, blockSize = 256, numBinsBlock = 257, kStride = 264, numParts = 0;
    int latency = 0, taperStart = 0, numDomains = 1, easeFrom = 0;
    FirMode firMode = FirMode::linear;
    bool prepared = false;

    FirTarget target;
    Staged staged[2];
    firdetail::SplitRealFft<float> blockFft, designBlockFft;
    firdetail::SplitRealFft<double> designFft;
    std::vector<double> specRe, specIm, designIr, window, fadeIn, rotRe, rotIm, easeW, stepCost;
    std::vector<float> partIn, fadeWin, ifftBuf;
    int nSpec = 0, nFft = 0, nPart = 0, partChunk = 16, kernelSteps = 0;

    KernelSet sets[3];
    int cur = 0, next = -1, ready = -1;   // kernel sets: active, fading in, designed and waiting for its fade
    int queued = -1;                      // staged commit waiting for the design job (staging buffer index)
    Job job;
    bool fading = false, fresh = true;    // fresh: no audio since prepare / reset

    std::vector<float> inBuf[4];            // [L, R, M, S][2B]: previous block | current block
    std::vector<float> fdlRe, fdlIm;        // [domain][partition slot][kStride]
    std::vector<float> outBuf[2], fadeOut[2], headCur[2], headNext[2], accRe[2], accIm[2];
    int pos = 0, fdlPos = 0;
};
} // namespace vernier::dsp
