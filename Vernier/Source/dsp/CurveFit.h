#pragma once

// VERNIER DSP: curve fitting for EQ Match and Sketch (pure C++17, header-only, no JUCE).
//
// fitCurve turns a target curve (dB at log-spaced frequencies) into a small set of ordinary bands - bells, and a
// low / high shelf at the ends - that the user can then see and edit like any other band. matchTarget builds the
// EQ Match target from two analyser spectra.
//
// The fitter models every band by its analog prototype (FilterDesign's analogResponse: exactly what the display
// draws and what the zero-latency filter realises), and minimises the squared residual in dB at the target points:
//   1. Greedy peak picking (matching pursuit): the residual is split into lobes (runs of one sign); the three
//      lobes with the most energy each propose a bell whose centre, gain and Q come from the lobe's half-gain
//      points (Q from the bandwidth BW in octaves between the G/2 points: Q = sqrt (2^BW) / (2^BW - 1), the
//      RBJ peaking-filter relation, exact for FilterDesign's bell), and a lobe that touches an end of the grid
//      proposes a shelf there (gain = the edge value, frequency = its half-gain crossing). The candidate that
//      lowers the residual most is added and refined alone.
//   2. Coordinate refinement: block coordinate descent over the bands, each block being one band's
//      (log2 f, gain, ln Q), refined with a few damped Gauss-Newton (Levenberg-Marquardt, Marquardt 1963)
//      steps against the residual of all the other bands, inside the limits (projected: a step is clamped into
//      the box). Jacobians by forward differences of analogResponse (stepping inward at a bound).
//   3. Repeat 1-2 until the RMS residual is below toleranceDb, maxBands are used, or a new band no longer pays
//      for itself; then polish (more sweeps to convergence), drop bands that do not matter (removing them costs
//      less than 0.005 dB RMS) and return the bands sorted by frequency.
// Deterministic (no randomness, a fixed order of operations), allocation-free (a ~40 KB workspace on the stack,
// like FilterDesign's refine) and bounded: the work is capped at a budget of band evaluations proportional to
// maxBands (~45 ms worst case for 12 bands on 256 points; typically a few ms). Not for the audio thread.

#include "Common.h"
#include "FilterDesign.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <complex>

namespace vernier::dsp
{
struct FitOptions
{
    int maxBands = 12;           // at most this many bands (clamped to 0 .. kMaxFitBands)
    double maxGainDb = 24;       // |gain| limit of every band (clamped to 0 .. 30)
    double minQ = 0.3, maxQ = 12;   // Q range of the bands (clamped to the parameter range 0.025 .. 40)
    bool allowShelves = true;    // a low shelf and a high shelf may be used at the ends
    double toleranceDb = 0.5;    // stop adding bands once the RMS residual is below this
};

/** The most bands fitCurve returns (the plugin's band count); `out` must hold min (maxBands, kMaxFitBands). */
constexpr int kMaxFitBands = 24;
/** The fitter works on at most this many points (a denser input is decimated by a constant stride). */
constexpr int kMaxFitPoints = 512;
/** Shelves are fitted with Q at most this (Q > 0.7071 overshoots; a little overshoot helps, a resonance does not). */
constexpr double kFitShelfMaxQ = 1.0;

namespace cfit
{
enum Kind : int { kBell = 0, kLowShelf, kHighShelf };

/** A band being fitted: p = (log2 f, gain dB, ln Q). */
struct Band
{
    int kind = kBell;
    std::array<double, 3> p {};
    double lambda = 1.0e-3;   // Levenberg-Marquardt damping, kept per band between visits
};

/** Box limits of p, per kind. */
struct Limits
{
    std::array<std::array<double, 3>, 3> lo {}, hi {};
};

inline BandSpec toSpec (int kind, const std::array<double, 3>& p) noexcept
{
    BandSpec s;
    s.shape = kind == kLowShelf ? Shape::lowShelf : (kind == kHighShelf ? Shape::highShelf : Shape::bell);
    s.freq = std::exp2 (p[0]);
    s.gainDb = p[1];
    s.q = std::exp (p[2]);
    s.slope = Slope::db12;
    return s;
}

/** Forward-difference steps of p (octave, dB, ln Q): small against any feature a band can have at Q <= 40. */
constexpr std::array<double, 3> kFdStep { 1.0e-4, 1.0e-3, 1.0e-4 };
/** Largest change of p in one step (a trust region against wild Gauss-Newton steps far from the minimum). */
constexpr std::array<double, 3> kMaxStep { 0.5, 12.0, 0.7 };

struct Work
{
    int m = 0;                                     // working points
    std::array<double, kMaxFitPoints> f {}, lf {}, t {};   // frequency, log2 frequency, target dB
    std::array<double, kMaxFitPoints> r {};        // residual: target - sum of the band responses (dB)
    std::array<double, kMaxFitPoints> rb {}, trial {};
    std::array<std::array<double, kMaxFitPoints>, 3> jac {};
    std::array<Band, kMaxFitBands> band {};
    int nb = 0;
    bool haveShelf[3] {};
    Limits lim;
    long long budget = 0;                          // band evaluations left

    /** dB response of a band at the working points (one band evaluation of the budget). */
    void eval (int kind, const std::array<double, 3>& p, double* out) noexcept
    {
        const BandSpec s = toSpec (kind, p);
        for (int i = 0; i < m; ++i)
            out[i] = 10.0 * std::log10 (std::max (1.0e-30, std::norm (analogResponse (s, f[(size_t) i]))));
        --budget;
    }

    double cost() const noexcept
    {
        double c = 0.0;
        for (int i = 0; i < m; ++i) c += r[(size_t) i] * r[(size_t) i];
        return c;
    }

    double rms() const noexcept { return m > 0 ? std::sqrt (cost() / m) : 0.0; }

    std::array<double, 3> clampP (int kind, std::array<double, 3> p) const noexcept
    {
        for (size_t k = 0; k < 3; ++k) p[k] = std::min (lim.hi[(size_t) kind][k], std::max (lim.lo[(size_t) kind][k], p[k]));
        return p;
    }
};

/** Solves the symmetric positive definite 3 x 3 system A x = b by Cholesky; false if A is not positive definite. */
inline bool solve3 (const double (&A)[3][3], const double (&b)[3], double (&x)[3]) noexcept
{
    double L[3][3] {};
    for (int i = 0; i < 3; ++i)
        for (int j = 0; j <= i; ++j)
        {
            double s = A[i][j];
            for (int k = 0; k < j; ++k) s -= L[i][k] * L[j][k];
            if (i == j)
            {
                if (! (s > 0.0)) return false;
                L[i][i] = std::sqrt (s);
            }
            else L[i][j] = s / L[j][j];
        }
    double y[3];
    for (int i = 0; i < 3; ++i)
    {
        double s = b[i];
        for (int k = 0; k < i; ++k) s -= L[i][k] * y[k];
        y[i] = s / L[i][i];
    }
    for (int i = 2; i >= 0; --i)
    {
        double s = y[i];
        for (int k = i + 1; k < 3; ++k) s -= L[k][i] * x[k];
        x[i] = s / L[i][i];
    }
    return std::isfinite (x[0]) && std::isfinite (x[1]) && std::isfinite (x[2]);
}

/** One block of the coordinate refinement: up to maxIter Levenberg-Marquardt steps on band bi's parameters,
    the other bands held fixed. On entry and exit w.r is the total residual. Returns the cost after. */
inline double refineBand (Work& w, int bi, int maxIter) noexcept
{
    Band& b = w.band[(size_t) bi];
    const int m = w.m;
    double* r = w.r.data();
    double* rb = w.rb.data();
    w.eval (b.kind, b.p, rb);   // this band's current response (r + rb is what it should reproduce)
    double cost = w.cost();
    const auto& hi = w.lim.hi[(size_t) b.kind];
    for (int it = 0; it < maxIter && w.budget > 0; ++it)
    {
        // Jacobian of the band's dB response, forward differences (backward at an upper bound: analogResponse
        // clamps to the parameter range, so a step outside it would read as a zero derivative)
        for (size_t k = 0; k < 3; ++k)
        {
            auto pk = b.p;
            const double h = pk[k] + kFdStep[k] > hi[k] ? -kFdStep[k] : kFdStep[k];
            pk[k] += h;
            double* jk = w.jac[k].data();
            w.eval (b.kind, pk, jk);
            for (int i = 0; i < m; ++i) jk[i] = (jk[i] - rb[i]) / h;
        }
        // Normal equations of min |r - J d|^2 (r is the residual this band's change should remove)
        double A[3][3] {}, g[3] {};
        for (size_t k = 0; k < 3; ++k)
        {
            const double* jk = w.jac[k].data();
            for (int i = 0; i < m; ++i) g[k] += jk[i] * r[i];
            for (size_t l = 0; l <= k; ++l)
            {
                const double* jl = w.jac[l].data();
                double s = 0.0;
                for (int i = 0; i < m; ++i) s += jk[i] * jl[i];
                A[k][l] = A[l][k] = s;
            }
        }
        const double trace = A[0][0] + A[1][1] + A[2][2];
        if (! (trace > 0.0) || ! std::isfinite (trace)) break;
        bool accepted = false;
        for (int attempt = 0; attempt < 4 && w.budget > 0; ++attempt)
        {
            // Marquardt's scaling (damping proportional to the diagonal) plus a small floor, so a band at 0 dB
            // (whose frequency and Q have no effect) still gives a solvable system
            double D[3][3], x[3];
            for (int k = 0; k < 3; ++k)
                for (int l = 0; l < 3; ++l)
                    D[k][l] = A[k][l] + (k == l ? b.lambda * A[k][k] + 1.0e-9 * trace : 0.0);
            if (! solve3 (D, g, x)) { b.lambda *= 4.0; continue; }
            auto pn = b.p;
            for (size_t k = 0; k < 3; ++k) pn[k] += std::min (kMaxStep[k], std::max (-kMaxStep[k], x[k]));
            pn = w.clampP (b.kind, pn);
            double* tr = w.trial.data();
            w.eval (b.kind, pn, tr);
            double c = 0.0;
            for (int i = 0; i < m; ++i) { const double e = r[i] + rb[i] - tr[i]; c += e * e; }
            if (c < cost)
            {
                for (int i = 0; i < m; ++i) r[i] += rb[i] - tr[i];
                std::swap (w.rb, w.trial);
                rb = w.rb.data();
                const double gain = cost - c;
                cost = c;
                b.p = pn;
                b.lambda = std::max (1.0e-7, b.lambda / 3.0);
                accepted = true;
                if (gain < 1.0e-7 * (cost + 1.0e-12) * m) it = maxIter;   // converged
                break;
            }
            b.lambda = std::min (1.0e6, b.lambda * 4.0);
        }
        if (! accepted) break;
    }
    return cost;
}

/** One sweep of the coordinate refinement over every band. Returns the cost after. */
inline double sweep (Work& w, int itersPerBand) noexcept
{
    double c = w.cost();
    for (int b = 0; b < w.nb && w.budget > 0; ++b) c = refineBand (w, b, itersPerBand);
    return c;
}

/** Linear interpolation of the log frequency where the residual (times sign s) crosses `level` between i0 and i1. */
inline double crossing (const Work& w, int i0, int i1, double s, double level) noexcept
{
    const double a = s * w.r[(size_t) i0], b = s * w.r[(size_t) i1];
    const double t = std::abs (b - a) > 1.0e-300 ? (level - a) / (b - a) : 0.5;
    return w.lf[(size_t) i0] + (w.lf[(size_t) i1] - w.lf[(size_t) i0]) * std::min (1.0, std::max (0.0, t));
}

/** Bell from the residual's lobe around peak index p: centre between the half-gain points, Q from their
    distance (one side missing at a grid edge: mirrored). */
inline Band bellFromPeak (const Work& w, int p) noexcept
{
    const double v = w.r[(size_t) p], s = v >= 0.0 ? 1.0 : -1.0, half = 0.5 * std::abs (v);
    int i = p;
    while (i > 0 && s * w.r[(size_t) i - 1] >= half) --i;
    int j = p;
    while (j < w.m - 1 && s * w.r[(size_t) j + 1] >= half) ++j;
    const bool haveL = i > 0, haveR = j < w.m - 1;
    const double xl = haveL ? crossing (w, i - 1, i, s, half) : w.lf[0];
    const double xr = haveR ? crossing (w, j + 1, j, s, half) : w.lf[(size_t) w.m - 1];
    double centre = w.lf[(size_t) p], bw = xr - xl;
    if (haveL && haveR) centre = 0.5 * (xl + xr);
    else if (haveL) bw = 2.0 * (w.lf[(size_t) p] - xl);
    else if (haveR) bw = 2.0 * (xr - w.lf[(size_t) p]);
    bw = std::max (1.0e-3, bw);
    const double e = std::exp2 (bw);
    Band b;
    b.kind = kBell;
    b.p = w.clampP (kBell, { centre, v, std::log (std::sqrt (e) / (e - 1.0)) });
    return b;
}

/** Shelf at the low (or high) end: gain = the residual at the edge, frequency = its half-gain crossing. */
inline Band shelfFromEdge (const Work& w, bool high) noexcept
{
    const int m = w.m, e0 = high ? m - 1 : 0, dir = high ? -1 : 1;
    const double v = w.r[(size_t) e0], s = v >= 0.0 ? 1.0 : -1.0, half = 0.5 * std::abs (v);
    int i = e0;
    while (i + dir >= 0 && i + dir < m && s * w.r[(size_t) (i + dir)] >= half) i += dir;
    const double x = (i + dir >= 0 && i + dir < m) ? crossing (w, i + dir, i, s, half) : w.lf[(size_t) i];
    Band b;
    b.kind = high ? kHighShelf : kLowShelf;
    b.p = w.clampP (b.kind, { x, v, std::log (kButterworthQ) });
    return b;
}

/** Greedy step: proposes bells at the three most energetic lobes of the residual and shelves at its ends, adds
    the candidate that lowers the cost most, and refines it alone. False when nothing helps. */
inline bool addBand (Work& w) noexcept
{
    const int m = w.m;
    struct Lobe { int peak = -1; double energy = 0.0; };
    std::array<Lobe, 3> top {};
    for (int i = 0; i < m;)
    {
        const double s = w.r[(size_t) i] > 0.0 ? 1.0 : (w.r[(size_t) i] < 0.0 ? -1.0 : 0.0);
        if (same (s, 0.0)) { ++i; continue; }
        Lobe l;
        l.peak = i;
        int j = i;
        for (; j < m && s * w.r[(size_t) j] > 0.0; ++j)
        {
            l.energy += w.r[(size_t) j] * w.r[(size_t) j];
            if (std::abs (w.r[(size_t) j]) > std::abs (w.r[(size_t) l.peak])) l.peak = j;
        }
        for (size_t k = 0; k < top.size(); ++k)
            if (l.energy > top[k].energy)
            {
                for (size_t q = top.size() - 1; q > k; --q) top[q] = top[q - 1];
                top[k] = l;
                break;
            }
        i = j;
    }

    std::array<Band, 5> cand {};
    int nc = 0;
    for (const auto& l : top)
        if (l.peak >= 0) cand[(size_t) nc++] = bellFromPeak (w, l.peak);
    for (int h = 0; h < 2; ++h)
    {
        const int kind = h == 0 ? kLowShelf : kHighShelf;
        if (! w.haveShelf[kind] && w.lim.lo[(size_t) kind][2] <= w.lim.hi[(size_t) kind][2] && ! same (w.r[h == 0 ? 0 : (size_t) m - 1], 0.0))
            cand[(size_t) nc++] = shelfFromEdge (w, h != 0);
    }
    if (nc == 0) return false;

    const double cost0 = w.cost();
    double best = cost0;
    int bestK = -1;
    for (int k = 0; k < nc && w.budget > 0; ++k)
    {
        w.eval (cand[(size_t) k].kind, cand[(size_t) k].p, w.trial.data());
        double c = 0.0;
        for (int i = 0; i < m; ++i) { const double e = w.r[(size_t) i] - w.trial[(size_t) i]; c += e * e; }
        if (c < best) { best = c; bestK = k; }
    }
    if (bestK < 0 || w.nb >= kMaxFitBands) return false;
    const Band nb = cand[(size_t) bestK];
    w.eval (nb.kind, nb.p, w.trial.data());
    for (int i = 0; i < m; ++i) w.r[(size_t) i] -= w.trial[(size_t) i];
    w.band[(size_t) w.nb++] = nb;
    w.haveShelf[nb.kind] = w.haveShelf[nb.kind] || nb.kind != kBell;
    refineBand (w, w.nb - 1, 8);
    return true;
}

/** Removes band bi (its response goes back into the residual). */
inline void removeBand (Work& w, int bi) noexcept
{
    w.eval (w.band[(size_t) bi].kind, w.band[(size_t) bi].p, w.trial.data());
    for (int i = 0; i < w.m; ++i) w.r[(size_t) i] += w.trial[(size_t) i];
    if (w.band[(size_t) bi].kind != kBell) w.haveShelf[w.band[(size_t) bi].kind] = false;
    for (int k = bi; k < w.nb - 1; ++k) w.band[(size_t) k] = w.band[(size_t) k + 1];
    --w.nb;
}

/** Sweeps until a sweep gains less than 0.01 % of the cost (or maxSweeps, or the budget is spent). */
inline void polish (Work& w, int maxSweeps) noexcept
{
    double c = w.cost();
    for (int s = 0; s < maxSweeps && w.budget > 0; ++s)
    {
        const double cn = sweep (w, 3);
        const bool done = c - cn <= 1.0e-4 * c + 1.0e-12 * w.m;
        c = cn;
        if (done) break;
    }
}
} // namespace cfit

/** Fits bells (and shelves at the ends) to a target curve: targetDb at freqs (log-spaced, Hz; any order; points
    that are not finite, not positive or at / above Nyquist are ignored). The bands' magnitudes are FilterDesign's
    analog responses, their parameters stay within the options' limits (bells inside the target's frequency
    range, shelves up to an octave beyond it; all within 10 Hz .. 30 kHz). Writes the bands to `out`, sorted by
    frequency, and returns their count (0 .. min (maxBands, kMaxFitBands)). */
inline int fitCurve (const double* freqs, const double* targetDb, int numPoints, double sampleRate, const FitOptions& options,
                     BandSpec* out) noexcept
{
    if (freqs == nullptr || targetDb == nullptr || out == nullptr || numPoints <= 0) return 0;
    const int maxBands = std::min (kMaxFitBands, std::max (0, options.maxBands));
    const double gMax = clampd (options.maxGainDb, 0.0, kMaxGainDb);
    double qLo = clampd (options.minQ, kMinQ, kMaxQ), qHi = clampd (options.maxQ, kMinQ, kMaxQ);
    if (qLo > qHi) std::swap (qLo, qHi);
    const double tol = std::isfinite (options.toleranceDb) ? std::max (0.0, options.toleranceDb) : 0.5;
    const double nyquist = 0.5 * (std::isfinite (sampleRate) ? std::min (1536000.0, std::max (8000.0, sampleRate)) : 48000.0);
    if (maxBands == 0 || ! (gMax > 0.0)) return 0;

    cfit::Work w;   // (~40 KB)
    // working points: every stride-th input (at most kMaxFitPoints), valid ones only, sorted by frequency
    const int stride = (numPoints + kMaxFitPoints - 1) / kMaxFitPoints;
    for (int i = 0; i < numPoints && w.m < kMaxFitPoints; i += stride)
    {
        const double fi = freqs[i], ti = targetDb[i];
        if (! std::isfinite (fi) || ! (fi > 0.0) || fi >= nyquist || ! std::isfinite (ti)) continue;
        // insertion into the sorted list (a repeated frequency keeps its first value)
        int k = w.m;
        while (k > 0 && w.f[(size_t) k - 1] > fi) --k;
        if (k > 0 && same (w.f[(size_t) k - 1], fi)) continue;
        for (int q = w.m; q > k; --q) { w.f[(size_t) q] = w.f[(size_t) q - 1]; w.t[(size_t) q] = w.t[(size_t) q - 1]; }
        w.f[(size_t) k] = fi;
        w.t[(size_t) k] = std::min (120.0, std::max (-120.0, ti));
        ++w.m;
    }
    if (w.m < 3) return 0;
    for (int i = 0; i < w.m; ++i) { w.lf[(size_t) i] = std::log2 (w.f[(size_t) i]); w.r[(size_t) i] = w.t[(size_t) i]; }

    // limits: bells inside the grid, shelves up to an octave beyond it, everything inside the parameter ranges
    const double lfMin = std::log2 (kMinFreqHz), lfMax = std::log2 (kMaxFreqHz);
    const double gridLo = w.lf[0], gridHi = w.lf[(size_t) w.m - 1];
    const double bandLo[3] = { gridLo, gridLo - 1.0, gridLo - 1.0 }, bandHi[3] = { gridHi, gridHi + 1.0, gridHi + 1.0 };
    for (size_t k = 0; k < 3; ++k)
    {
        auto& lo = w.lim.lo[k];
        auto& hi = w.lim.hi[k];
        lo[0] = std::min (lfMax, std::max (lfMin, bandLo[k]));
        hi[0] = std::max (lo[0], std::min (lfMax, bandHi[k]));
        lo[1] = -gMax;
        hi[1] = gMax;
        lo[2] = std::log (qLo);
        hi[2] = std::log (k == 0 ? qHi : std::max (qLo, std::min (qHi, kFitShelfMaxQ)));
    }
    if (! options.allowShelves) w.haveShelf[cfit::kLowShelf] = w.haveShelf[cfit::kHighShelf] = true;   // (never proposed)

    // work budget in band evaluations: ~40 per band on 256 points is typical; the cap is generous
    w.budget = (long long) (450 * maxBands) * 256 / std::max (256, w.m) + 64;

    double rms = w.rms();
    while (w.nb < maxBands && rms >= tol && w.budget > 0)
    {
        if (! cfit::addBand (w)) break;
        cfit::sweep (w, 2);
        const double after = w.rms();
        // a band that gains (almost) nothing is not worth showing: drop it and stop
        if (rms - after < 0.002 + 0.002 * rms) { cfit::removeBand (w, w.nb - 1); rms = w.rms(); break; }
        rms = after;
    }
    cfit::polish (w, 24);

    // drop bands that do not matter (the polish may have made one redundant), then re-polish
    bool removed = false;
    for (int b = w.nb - 1; b >= 0 && w.budget > 0; --b)
    {
        const double before = w.rms();
        cfit::Band keep = w.band[(size_t) b];
        cfit::removeBand (w, b);
        if (w.rms() - before < 0.005) { removed = true; continue; }
        // put it back (same slot)
        w.eval (keep.kind, keep.p, w.trial.data());
        for (int i = 0; i < w.m; ++i) w.r[(size_t) i] -= w.trial[(size_t) i];
        for (int k = w.nb; k > b; --k) w.band[(size_t) k] = w.band[(size_t) k - 1];
        w.band[(size_t) b] = keep;
        ++w.nb;
        if (keep.kind != cfit::kBell) w.haveShelf[keep.kind] = true;
    }
    if (removed) cfit::polish (w, 8);

    // sorted by frequency (bands numbered left to right)
    std::array<int, kMaxFitBands> order {};
    for (int b = 0; b < w.nb; ++b) order[(size_t) b] = b;
    std::sort (order.begin(), order.begin() + w.nb, [&w] (int a, int b) { return w.band[(size_t) a].p[0] < w.band[(size_t) b].p[0]; });
    for (int b = 0; b < w.nb; ++b)
    {
        const cfit::Band& band = w.band[(size_t) order[(size_t) b]];
        out[b] = cfit::toSpec (band.kind, band.p);
    }
    return w.nb;
}

/** EQ Match target: (reference - current) in dB, smoothed over smoothingOct octaves, scaled by amount, limited
    to +-maxDb and level-aligned: shifted so that its average over 200 Hz .. 5 kHz is 0 dB (the shift is solved
    together with the limit, so both hold exactly; with no point in that range, the average over all points).
    Smoothing: a local linear fit (in dB over log2 f) to the points within +-smoothingOct / 2 of each point. Where
    the window lies inside the grid and the points are evenly spaced in log f this is exactly the fractional-octave
    moving average; at the ends, where the window is cut, the linear term keeps a slope from bending (local
    regression, Cleveland 1979, with a rectangular kernel). freqs ascending. A point whose spectra are not finite
    takes no part (its output is 0 dB, as is that of a point whose window holds no valid value); a level difference
    beyond +-120 dB counts as +-120 dB. */
inline void matchTarget (const double* freqs, const float* currentDb, const float* referenceDb, int numPoints,
                         double smoothingOct, double amount, double maxDb, double* outTargetDb) noexcept
{
    if (outTargetDb == nullptr || numPoints <= 0) return;
    if (freqs == nullptr || currentDb == nullptr || referenceDb == nullptr)
    {
        std::fill (outTargetDb, outTargetDb + numPoints, 0.0);
        return;
    }
    const double width = std::isfinite (smoothingOct) ? std::min (10.0, std::max (0.0, smoothingOct)) : 0.0;
    const double gain = std::isfinite (amount) ? std::min (4.0, std::max (-4.0, amount)) : 0.0;
    const double limit = std::isfinite (maxDb) ? std::min (120.0, std::max (0.0, maxDb)) : 0.0;
    const auto lfOf = [freqs] (int i) { return std::isfinite (freqs[i]) && freqs[i] > 1.0e-3 ? std::log2 (freqs[i]) : -10.0; };
    const auto diff = [currentDb, referenceDb] (int i, double& d) {
        const double c = currentDb[i], r = referenceDb[i];
        if (! std::isfinite (c) || ! std::isfinite (r)) return false;
        d = std::min (120.0, std::max (-120.0, r - c));
        return true;
    };

    // Both window edges only move up as i rises, so two indices and running sums (of 1, x, x^2, y, x y with
    // x = log2 f relative to the first point) give every point's regression in O(n).
    const double x0 = lfOf (0);
    int lo = 0, hi = -1;
    double s0 = 0.0, s1 = 0.0, s2 = 0.0, sy = 0.0, sxy = 0.0;
    const auto accumulate = [&] (int j, double sign) {
        double d;
        if (! diff (j, d)) return;
        const double x = lfOf (j) - x0;
        s0 += sign; s1 += sign * x; s2 += sign * x * x; sy += sign * d; sxy += sign * x * d;
    };
    constexpr double kMissing = 1.0e300;   // marks a point whose window held no valid value
    for (int i = 0; i < numPoints; ++i)
    {
        const double xi = lfOf (i) - x0, half = 0.5 * width + 1.0e-9;
        while (hi + 1 < numPoints && lfOf (hi + 1) - x0 <= xi + half) accumulate (++hi, 1.0);
        while (lo <= hi && lfOf (lo) - x0 < xi - half) accumulate (lo++, -1.0);
        if (s0 < 0.5) { s0 = s1 = s2 = sy = sxy = 0.0; outTargetDb[i] = kMissing; continue; }   // (no drift)
        const double xb = s1 / s0, yb = sy / s0, sxx = s2 - s0 * xb * xb, sxyc = sxy - s0 * xb * yb;
        const double slope = sxx > 1.0e-9 * s0 * (half * half + 1.0e-12) ? sxyc / sxx : 0.0;
        outTargetDb[i] = gain * (yb + slope * (xi - xb));
    }

    // Level alignment with the limit: find c with mean over the alignment range of clip (x - c) = 0. That mean
    // falls monotonically with c, so bisection finds it (|c| <= max |x| + limit brackets it).
    const auto inRange = [freqs] (int i) { return freqs[i] >= 200.0 && freqs[i] <= 5000.0; };
    bool any = false;
    double span = 0.0;
    for (int i = 0; i < numPoints; ++i)
        if (outTargetDb[i] < kMissing)
        {
            any = any || inRange (i);
            span = std::max (span, std::abs (outTargetDb[i]));
        }
    const auto meanAfter = [&] (double c) {
        double s = 0.0;
        int n = 0;
        for (int i = 0; i < numPoints; ++i)
            if (outTargetDb[i] < kMissing && (! any || inRange (i)))
            {
                s += std::min (limit, std::max (-limit, outTargetDb[i] - c));
                ++n;
            }
        return n > 0 ? s / n : 0.0;
    };
    double cLo = -span - limit - 1.0, cHi = span + limit + 1.0;
    for (int it = 0; it < 200 && cHi - cLo > 1.0e-12; ++it)
    {
        const double c = 0.5 * (cLo + cHi);
        (meanAfter (c) > 0.0 ? cLo : cHi) = c;
    }
    const double c = 0.5 * (cLo + cHi);
    for (int i = 0; i < numPoints; ++i)
        outTargetDb[i] = outTargetDb[i] < kMissing ? std::min (limit, std::max (-limit, outTargetDb[i] - c)) : 0.0;
}
} // namespace vernier::dsp
