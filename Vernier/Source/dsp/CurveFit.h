#pragma once

// VERNIER DSP: curve fitting for EQ Match and Sketch (pure C++17, header-only, no JUCE).
//
// fitCurve turns a target curve (dB at log-spaced frequencies) into a few ordinary bands - bells, and a low /
// high shelf at the ends - that the user then sees and edits like any other band. matchTarget builds the EQ Match
// target from two analyser spectra.
//
// The fitter models every band by its analog prototype (FilterDesign's analogResponse: what the display draws and
// what the filters realise) and minimises, over the bands' (log2 f, gain, ln Q) inside the limits,
//     sum over the points of (target - sum of the bands' dB responses)^2  +  rho * sum over the bands of gain^2.
// The small gain penalty (rho = kGainPenalty per point: a band of gain G must lower the mean squared residual by
// more than 1e-4 G^2, i.e. pay for itself with 1 % of its gain in RMS) changes a good fit by ~0.01 dB but keeps
// the optimiser out of the solutions that are hard to read: two large opposing bands stacked where one small one
// would do, a deep wide cut shaped by boosts around it.
//   1. Greedy peak picking (matching pursuit): the residual is split into lobes (runs of one sign); the three
//      lobes with the most energy each propose a bell whose centre and Q come from the lobe's half-gain points
//      (Q from the bandwidth BW in octaves between the G/2 points: Q = sqrt (2^BW) / (2^BW - 1), the RBJ
//      peaking-filter relation, exact for FilterDesign's bell) and whose gain is the peak; an end of the grid
//      where the residual peaks at the edge (a step, not a bump) proposes a shelf there (gain = the edge value,
//      frequency = its half-gain crossing). The candidate that lowers the cost most is added and refined alone
//      (a few Levenberg-Marquardt steps on its three parameters: coordinate refinement of one block). When none
//      helps at those gains (a Q range too narrow for the lobes' widths: a bell at the peak gain overshoots), the
//      candidates are tried at the least-squares gain for their shape.
//   2. Coordinate refinement of the bands around it: a joint Levenberg-Marquardt step (Marquardt 1963) on the
//      block made of the new band and its nearest neighbours (kBlock bands), the others held fixed - bands that
//      overlap are coupled, and one-band-at-a-time steps zig-zag between them.
//   3. Repeat 1-2 until the RMS residual is below toleranceDb, maxBands are used, or a new band no longer pays
//      for itself (it gains under 0.002 dB + 0.2 % RMS: dropped, and step 1 is retried once with every candidate
//      at its least-squares gain too). Then a joint polish of every band and the simplification. First twins
//      are merged: two bands of one kind within kTwinOct octave, Q within a factor kTwinQRatio, which the display
//      shows as one band (stacked at the Q bound for a peak narrower than maxQ allows, or splitting a gain, which
//      the gain penalty favours) are replaced by one (the sum of the gains at the mean log frequency and log Q,
//      refined alone) if the RMS residual grows by less than kTwinRmsDb and kTwinRmsRel of itself. Then a band
//      stacked within half an octave of another (or under 0.5 dB) is removed if, after its neighbours are refined
//      again, the RMS residual grows by less than 0.005 dB, and twins that this made are merged.
//   4. Refill: if that left bands unused and the residual above toleranceDb (a band removed, or a greedy stop that
//      the joint polish has moved past), one more round of 1-2 on a quarter more budget, and the twin merge again.
//   5. Second start: greedy picking is myopic, and it misses a shelf whose step a bell near the end hides (a -16 dB
//      bell at 13 kHz under a +12 dB high shelf at 700 Hz leaves a third of the plateau at the edge) or whose
//      plateau a wide bell fits better at first (shelves hidden by bells next to their corners). The fit then ends
//      in a local minimum, a Q 0.3 bell standing in for the shelf. So if the fit misses toleranceDb, and by
//      kSecondStartDb at least (a structural miss: below that a fit is within the analyser's own accuracy, and a
//      second start seldom pays for itself), and shelves are allowed, steps 1-4 run again on half the budget from
//      seeds: the low shelf, the high shelf or both, at the corners (scanned every kShelfSeedOct) and least-squares
//      gains that fit the target best. The fit with the lower cost is kept.
// Jacobians are forward differences of the band responses (stepping inward at a bound); steps are projected into
// the box of limits. Bands come back sorted by frequency.
// Deterministic (no randomness, a fixed order of operations), allocation-free (~100 KB of stack at most: the
// working grid and the joint normal equations, accumulated over chunks of points) and bounded: the work stops at
// a budget of band evaluations proportional to maxBands, and the second start at half of it again (at most ~35 ms
// for 12 bands on 256 points on a desktop core, ~70 ms for 24). A UI-thread tool, not for the audio thread.

#include "Common.h"
#include "FilterDesign.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <complex>
#include <limits>

namespace vernier::dsp
{
struct FitOptions
{
    int maxBands = 12;              // at most this many bands (clamped to 0 .. kMaxFitBands)
    double maxGainDb = 24;          // |gain| limit of every band (clamped to 0 .. 30)
    double minQ = 0.3, maxQ = 12;   // Q range of the bands (clamped to 0.025 .. 40; shelves also to <= kFitShelfMaxQ)
    bool allowShelves = true;       // a low shelf and a high shelf may be used at the ends
    double toleranceDb = 0.5;       // stop adding bands once the RMS residual is below this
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

/** Gain penalty per point and dB^2 (see the top of this file). */
constexpr double kGainPenalty = 1.0e-4;
/** Bands refined together around a new band (or a removed one). */
constexpr int kBlock = 6;
/** A shelf is proposed at an end only where the residual's lobe there is at least this fraction of its peak at the
    edge itself. */
constexpr double kShelfLikeRatio = 0.6;
/** Work budget of a start, in band evaluations (one band at every point): kBudgetBase + kBudgetPerBand * maxBands,
    and a quarter of that more for its refill round; the second start has half of that. */
constexpr long long kBudgetBase = 450, kBudgetPerBand = 225;
/** Twins (merged into one band): one kind, centres within kTwinOct octave, Qs within a factor kTwinQRatio; merged if
    the RMS residual grows by less than kTwinRmsDb (ten times what a removal may cost: the pair reads as one band)
    and less than kTwinRmsRel of itself, after kTwinRefine Levenberg-Marquardt steps on the merged band. */
constexpr double kTwinOct = 0.01, kTwinQRatio = 1.3, kTwinRmsDb = 0.05, kTwinRmsRel = 0.2;
constexpr int kTwinRefine = 4;
/** The second start runs only if the first fit misses toleranceDb and this RMS residual (dB). */
constexpr double kSecondStartDb = 0.1;
/** Corner spacing (octaves) of the shelf seeds of the second start, and the most corners scanned per kind. */
constexpr double kShelfSeedOct = 1.0;
constexpr int kMaxSeedCorners = 32;
/** Forward-difference steps of p (octave, dB, ln Q): small against any feature a band can have at Q <= 40. */
constexpr std::array<double, 3> kFdStep { 1.0e-4, 1.0e-3, 1.0e-4 };
/** Largest change of p in one step (a trust region against wild Gauss-Newton steps far from the minimum). */
constexpr std::array<double, 3> kMaxStep { 0.5, 12.0, 0.7 };
constexpr int kMaxParams = 3 * kMaxFitBands;
constexpr int kPacked = kMaxParams * (kMaxParams + 1) / 2;
/** Points per chunk when the joint normal equations are accumulated (bounds the Jacobian slice stored). */
constexpr int kChunk = 16;

/** A band being fitted: p = (log2 f, gain dB, ln Q). */
struct Band
{
    int kind = kBell;
    std::array<double, 3> p {};
    double lambda = 1.0e-3;   // Levenberg-Marquardt damping of its own block, kept between visits
};

/** Box limits of p, per kind (and of frequency and Q in Hz / plain, so the output meets them exactly). */
struct Limits
{
    std::array<std::array<double, 3>, 3> lo {}, hi {};
    std::array<double, 3> fLo {}, fHi {}, qLo {}, qHi {};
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

inline size_t packed (int i, int j) noexcept { return (size_t) (i * (i + 1) / 2 + j); }   // j <= i

/** Solves (A + diag (lambda A_ii + mu)) x = b for a symmetric positive semi-definite A given as its packed lower
    triangle, by Cholesky (L: scratch of the same size). False if the damped matrix is not positive definite. */
inline bool solveDamped (int n, const double* A, const double* b, double lambda, double mu, double* L, double* x) noexcept
{
    for (int i = 0; i < n; ++i)
        for (int j = 0; j <= i; ++j)
        {
            double s = A[packed (i, j)];
            if (i == j) s += lambda * s + mu;
            for (int k = 0; k < j; ++k) s -= L[packed (i, k)] * L[packed (j, k)];
            if (i == j)
            {
                if (! (s > 0.0) || ! std::isfinite (s)) return false;
                L[packed (i, i)] = std::sqrt (s);
            }
            else L[packed (i, j)] = s / L[packed (j, j)];
        }
    for (int i = 0; i < n; ++i)
    {
        double s = b[i];
        for (int k = 0; k < i; ++k) s -= L[packed (i, k)] * x[k];
        x[i] = s / L[packed (i, i)];
    }
    for (int i = n - 1; i >= 0; --i)
    {
        double s = x[i];
        for (int k = i + 1; k < n; ++k) s -= L[packed (k, i)] * x[k];
        x[i] = s / L[packed (i, i)];
    }
    for (int i = 0; i < n; ++i) if (! std::isfinite (x[i])) return false;
    return true;
}

struct Work
{
    int m = 0;                                             // working points
    std::array<double, kMaxFitPoints> f {}, lf {}, t {};   // frequency, log2 frequency, target dB
    std::array<double, kMaxFitPoints> r {};                // residual: target - sum of the band responses (dB)
    std::array<double, kMaxFitPoints> rb {}, trial {};     // scratch: one band's response, a trial response
    std::array<std::array<double, kMaxFitPoints>, 3> jac {};   // scratch: one band's Jacobian (or a residual)
    std::array<Band, kMaxFitBands> band {};
    int nb = 0;
    bool haveShelf[3] {};                                  // (a low / high shelf is in use or not allowed)
    Limits lim;
    double rho = 0.0;                                      // gain penalty weight (kGainPenalty * m)
    long long budget = 0;                                  // point evaluations left (one band at one frequency each)

    /** dB response of a band at the working points i0 .. i0 + n - 1, into out[0 .. n - 1]. This is
        analogResponse (the same sanitised spec, the same prototype cascade from fdetail::buildAnalog) with the
        cascade built once per call instead of once per frequency, and |H|^2 taken per section in real
        arithmetic (ASection::mag2) instead of through complex division: ~8x faster, equal to
        20 log10 |analogResponse| to ~1e-14 dB (the unit test pins it). */
    void eval (int kind, const std::array<double, 3>& p, int i0, int n, double* out) noexcept
    {
        const BandSpec s = fdetail::sanitise (toSpec (kind, p));
        fdetail::ACascade a;
        fdetail::buildAnalog (s, s.freq, a);
        const double g2 = a.gain * a.gain;
        for (int i = 0; i < n; ++i)
        {
            double h2 = g2;
            for (int k = 0; k < a.n; ++k) h2 *= a.s[(size_t) k].mag2 (f[(size_t) (i0 + i)]);
            out[i] = 10.0 * std::log10 (std::max (1.0e-30, h2));
        }
        budget -= n;
    }

    void eval (const Band& b, double* out) noexcept { eval (b.kind, b.p, 0, m, out); }

    /** Sum of squared residuals (dB^2). */
    double sse() const noexcept
    {
        double c = 0.0;
        for (int i = 0; i < m; ++i) c += r[(size_t) i] * r[(size_t) i];
        return c;
    }

    double penalty() const noexcept
    {
        double g2 = 0.0;
        for (int b = 0; b < nb; ++b) g2 += band[(size_t) b].p[1] * band[(size_t) b].p[1];
        return rho * g2;
    }

    /** What the refinement minimises: the squared residual plus the gain penalty. */
    double cost() const noexcept { return sse() + penalty(); }

    /** RMS residual (dB): what toleranceDb is compared with. */
    double rms() const noexcept { return m > 0 ? std::sqrt (sse() / m) : 0.0; }

    std::array<double, 3> clampP (int kind, std::array<double, 3> p) const noexcept
    {
        for (size_t k = 0; k < 3; ++k) p[k] = std::min (lim.hi[(size_t) kind][k], std::max (lim.lo[(size_t) kind][k], p[k]));
        return p;
    }

    /** p + step (each component limited to kMaxStep), clamped into the box. */
    std::array<double, 3> stepped (int kind, std::array<double, 3> p, const double* step) const noexcept
    {
        for (size_t k = 0; k < 3; ++k) p[k] += std::min (kMaxStep[k], std::max (-kMaxStep[k], step[k]));
        return clampP (kind, p);
    }

    /** Forward-difference step of parameter k at p (backward at an upper bound: analogResponse clamps to the
        parameter range, so a step outside the box could read as a zero derivative). */
    double fdStep (int kind, const std::array<double, 3>& p, size_t k) const noexcept
    {
        return p[k] + kFdStep[k] > lim.hi[(size_t) kind][k] ? -kFdStep[k] : kFdStep[k];
    }

    /** A step that gains less than this has converged (0.001 % of the cost). */
    double negligible (double c) const noexcept { return 1.0e-5 * c + 1.0e-12 * m; }
};

/** Coordinate refinement of one band: up to maxIter Levenberg-Marquardt steps on band bi's (log2 f, gain, ln Q),
    the other bands held fixed. On entry and exit w.r is the total residual. Returns the cost after. */
inline double refineBand (Work& w, int bi, int maxIter) noexcept
{
    Band& b = w.band[(size_t) bi];
    const int m = w.m;
    double* r = w.r.data();
    double* rb = w.rb.data();
    w.eval (b, rb);   // this band's current response (r + rb is what it should reproduce)
    double cost = w.cost();
    for (int it = 0; it < maxIter && w.budget > 0; ++it)
    {
        for (size_t k = 0; k < 3; ++k)
        {
            auto pk = b.p;
            const double h = w.fdStep (b.kind, pk, k);
            pk[k] += h;
            double* jk = w.jac[k].data();
            w.eval (b.kind, pk, 0, m, jk);
            for (int i = 0; i < m; ++i) jk[i] = (jk[i] - rb[i]) / h;
        }
        // normal equations of min |r - J d|^2 + rho (g + d_g)^2 (r is what this band's change should remove)
        double A[6] {}, g[3] {};
        for (int k = 0; k < 3; ++k)
        {
            const double* jk = w.jac[(size_t) k].data();
            for (int i = 0; i < m; ++i) g[k] += jk[i] * r[i];
            for (int l = 0; l <= k; ++l)
            {
                const double* jl = w.jac[(size_t) l].data();
                double s = 0.0;
                for (int i = 0; i < m; ++i) s += jk[i] * jl[i];
                A[packed (k, l)] = s;
            }
        }
        A[packed (1, 1)] += w.rho;
        g[1] -= w.rho * b.p[1];
        const double trace = A[packed (0, 0)] + A[packed (1, 1)] + A[packed (2, 2)];
        if (! (trace > 0.0) || ! std::isfinite (trace)) break;
        bool accepted = false;
        for (int attempt = 0; attempt < 4 && w.budget > 0; ++attempt)
        {
            // Marquardt's scaling (damping proportional to the diagonal) plus a small floor, so a band at 0 dB
            // (whose frequency and Q have no effect) still gives a solvable system
            double L[6], x[3];
            if (! solveDamped (3, A, g, b.lambda, 1.0e-9 * trace, L, x)) { b.lambda *= 4.0; continue; }
            const auto pn = w.stepped (b.kind, b.p, x);
            double* tr = w.trial.data();
            w.eval (b.kind, pn, 0, m, tr);
            double c = w.penalty() + w.rho * (pn[1] * pn[1] - b.p[1] * b.p[1]);
            for (int i = 0; i < m; ++i) { const double e = r[i] + rb[i] - tr[i]; c += e * e; }
            if (c < cost)
            {
                for (int i = 0; i < m; ++i) r[i] += rb[i] - tr[i];
                std::swap (w.rb, w.trial);
                rb = w.rb.data();
                const double gained = cost - c;
                cost = c;
                b.p = pn;
                b.lambda = std::max (1.0e-7, b.lambda / 3.0);
                accepted = true;
                if (gained < w.negligible (cost)) it = maxIter;
                break;
            }
            b.lambda = std::min (1.0e6, b.lambda * 4.0);
        }
        if (! accepted) break;
    }
    return cost;
}

/** Joint refinement: Levenberg-Marquardt on the parameters of a block of bands at once (sub[0 .. ns - 1]; the
    other bands held fixed). The normal equations J^T J d = J^T r are accumulated over chunks of kChunk points
    (forward differences per band), so only a kMaxParams x kChunk slice of the Jacobian is stored (~50 KB of
    stack with the packed normal matrix and its factor). Stops after maxIter steps, at convergence, or when the
    budget falls to `reserve`. Returns the cost after. */
inline double jointRefine (Work& w, const int* sub, int ns, int maxIter, long long reserve) noexcept
{
    const int np = 3 * ns, m = w.m;
    double cost = w.cost();
    if (ns <= 0) return cost;
    std::array<double, kPacked> A {}, L {};
    std::array<double, kMaxParams> g {}, x {};
    std::array<std::array<double, kChunk>, kMaxParams> J {};
    std::array<double, kChunk> base {};
    std::array<std::array<double, 3>, kMaxFitBands> trialP {};
    double* rest = w.jac[0].data();   // the residual without the block's bands (target - the fixed bands)
    double lambda = 1.0e-3;
    for (int it = 0; it < maxIter && w.budget > reserve; ++it)
    {
        std::fill (A.begin(), A.begin() + (long) packed (np, 0), 0.0);
        std::fill (g.begin(), g.begin() + np, 0.0);
        for (int c0 = 0; c0 < m; c0 += kChunk)
        {
            const int cn = std::min (kChunk, m - c0);
            for (int i = 0; i < cn; ++i) rest[c0 + i] = w.r[(size_t) (c0 + i)];
            for (int j = 0; j < ns; ++j)
            {
                const Band& band = w.band[(size_t) sub[j]];
                w.eval (band.kind, band.p, c0, cn, base.data());
                for (int i = 0; i < cn; ++i) rest[c0 + i] += base[(size_t) i];
                for (size_t k = 0; k < 3; ++k)
                {
                    auto pk = band.p;
                    const double h = w.fdStep (band.kind, pk, k);
                    pk[k] += h;
                    double* jk = J[(size_t) (3 * j) + k].data();
                    w.eval (band.kind, pk, c0, cn, jk);
                    for (int i = 0; i < cn; ++i) jk[i] = (jk[i] - base[(size_t) i]) / h;
                }
            }
            for (int p = 0; p < np; ++p)
            {
                const double* jp = J[(size_t) p].data();
                double s = 0.0;
                for (int i = 0; i < cn; ++i) s += jp[i] * w.r[(size_t) (c0 + i)];
                g[(size_t) p] += s;
                for (int q = 0; q <= p; ++q)
                {
                    const double* jq = J[(size_t) q].data();
                    double a = 0.0;
                    for (int i = 0; i < cn; ++i) a += jp[i] * jq[i];
                    A[packed (p, q)] += a;
                }
            }
        }
        for (int j = 0; j < ns; ++j)   // the gain penalty rho g^2
        {
            A[packed (3 * j + 1, 3 * j + 1)] += w.rho;
            g[(size_t) (3 * j + 1)] -= w.rho * w.band[(size_t) sub[j]].p[1];
        }
        double trace = 0.0;
        for (int p = 0; p < np; ++p) trace += A[packed (p, p)];
        if (! (trace > 0.0) || ! std::isfinite (trace)) break;
        bool accepted = false;
        for (int attempt = 0; attempt < 6 && w.budget > reserve; ++attempt)
        {
            if (! solveDamped (np, A.data(), g.data(), lambda, 1.0e-9 * trace / np, L.data(), x.data())) { lambda *= 4.0; continue; }
            // the block's new response (w.trial accumulates it, w.rb holds one band) and the cost with it
            double c = w.penalty();
            std::fill (w.trial.begin(), w.trial.begin() + m, 0.0);
            for (int j = 0; j < ns; ++j)
            {
                const Band& band = w.band[(size_t) sub[j]];
                trialP[(size_t) j] = w.stepped (band.kind, band.p, x.data() + 3 * j);
                c += w.rho * (trialP[(size_t) j][1] * trialP[(size_t) j][1] - band.p[1] * band.p[1]);
                w.eval (band.kind, trialP[(size_t) j], 0, m, w.rb.data());
                for (int i = 0; i < m; ++i) w.trial[(size_t) i] += w.rb[(size_t) i];
            }
            for (int i = 0; i < m; ++i) { const double e = rest[i] - w.trial[(size_t) i]; c += e * e; }
            if (c < cost)
            {
                for (int i = 0; i < m; ++i) w.r[(size_t) i] = rest[i] - w.trial[(size_t) i];
                for (int j = 0; j < ns; ++j) w.band[(size_t) sub[j]].p = trialP[(size_t) j];
                const double gained = cost - c;
                cost = c;
                lambda = std::max (1.0e-7, lambda / 3.0);
                accepted = true;
                if (gained < w.negligible (cost)) it = maxIter;
                break;
            }
            lambda = std::min (1.0e6, lambda * 4.0);
        }
        if (! accepted) break;
    }
    return cost;
}

/** Joint refinement of every band. */
inline double refineAll (Work& w, int maxIter, long long reserve) noexcept
{
    std::array<int, kMaxFitBands> all {};
    for (int b = 0; b < w.nb; ++b) all[(size_t) b] = b;
    return jointRefine (w, all.data(), w.nb, maxIter, reserve);
}

/** Joint refinement of the kBlock bands nearest to log frequency lf0 (ties: the lower index first). */
inline double refineAround (Work& w, double lf0, int maxIter, long long reserve) noexcept
{
    std::array<int, kMaxFitBands> sub {};
    std::array<double, kMaxFitBands> dist {};
    int ns = 0;
    for (int b = 0; b < w.nb; ++b)
    {
        const double d = std::abs (w.band[(size_t) b].p[0] - lf0);
        int k = ns;
        while (k > 0 && dist[(size_t) k - 1] > d) { sub[(size_t) k] = sub[(size_t) k - 1]; dist[(size_t) k] = dist[(size_t) k - 1]; --k; }
        sub[(size_t) k] = b;
        dist[(size_t) k] = d;
        ++ns;
    }
    return jointRefine (w, sub.data(), std::min (ns, kBlock), maxIter, reserve);
}

/** Linear interpolation of the log frequency where the residual (times sign s) crosses `level` between i0 and i1. */
inline double crossing (const Work& w, int i0, int i1, double s, double level) noexcept
{
    const double a = s * w.r[(size_t) i0], b = s * w.r[(size_t) i1];
    const double t = std::abs (b - a) > 1.0e-300 ? (level - a) / (b - a) : 0.5;
    return w.lf[(size_t) i0] + (w.lf[(size_t) i1] - w.lf[(size_t) i0]) * std::min (1.0, std::max (0.0, t));
}

/** Bell for the residual's peak at index p: centre between the half-gain points, Q from their distance (one side
    missing at a grid edge: mirrored), gain = the peak. */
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
    const double e = std::exp2 (std::max (1.0e-3, bw));
    Band b;
    b.kind = kBell;
    b.p = w.clampP (kBell, { centre, v, std::log (std::sqrt (e) / (e - 1.0)) });
    return b;
}

/** True if the residual's lobe at the low (or high) end peaks at the edge (within kShelfLikeRatio): a step there,
    which a shelf fits. A lobe that peaks inside is a bump, which a bell fits without a shelf's far-reaching
    plateau (greedy shelves on bumps lead to fits with large opposing gains). */
inline bool shelfLike (const Work& w, bool high) noexcept
{
    const int m = w.m, e0 = high ? m - 1 : 0, dir = high ? -1 : 1;
    const double v = w.r[(size_t) e0];
    if (same (v, 0.0)) return false;
    const double s = v > 0.0 ? 1.0 : -1.0;
    double peak = s * v;
    for (int i = e0; i >= 0 && i < m && s * w.r[(size_t) i] > 0.0; i += dir) peak = std::max (peak, s * w.r[(size_t) i]);
    return s * v >= kShelfLikeRatio * peak;
}

/** Shelf at the low (or high) end: gain = the residual at the edge, frequency = its half-gain crossing, Q 0.7071. */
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

/** Seeds of the second start (step 5): the low shelf, the high shelf, or both (the low corner below the high one),
    at corners every kShelfSeedOct across the grid and Q 0.7071, with the least-squares gains that lower the cost
    most: the normal equations (S^T S + rho kSeedRef^2 I) x = S^T r of the shelves' responses S at a reference gain
    (a shelf's dB response is close to proportional to its gain) with the gain penalty, whose solution gains b^T x.
    The pair matters: where both ends move the same way, the best single shelf is a broadband offset (a high shelf
    at the bottom of the range), not either end. Writes 0 .. min (2, maxSeeds) bands to out, returns their count. */
inline int shelfSeeds (Work& w, int maxSeeds, std::array<Band, 2>& out) noexcept
{
    constexpr double kSeedRef = 6.0;   // reference gain (dB)
    const int m = w.m;
    const double span = w.lf[(size_t) m - 1] - w.lf[0];
    const int nc = std::min (kMaxSeedCorners, std::max (2, (int) std::ceil (span / kShelfSeedOct) + 1));
    const bool useL = ! w.haveShelf[kLowShelf] && maxSeeds > 0, useH = ! w.haveShelf[kHighShelf] && maxSeeds > 0;
    const auto shelfAt = [&w, span, nc] (int kind, int c) {
        Band b;
        b.kind = kind;
        b.p = w.clampP (kind, { w.lf[0] + span * c / (nc - 1), kSeedRef, std::log (kButterworthQ) });
        return b;
    };
    const auto dot = [m] (const double* a, const double* b) {
        double d = 0.0;
        for (int i = 0; i < m; ++i) d += a[i] * b[i];
        return d;
    };
    const double reg = w.rho * kSeedRef * kSeedRef;
    double best = 0.0;
    int n = 0;
    const auto take = [&] (double gained, int count, const Band* b, const double* x) {
        if (! (gained > best)) return;
        best = gained;
        n = count;
        for (int k = 0; k < count; ++k)
        {
            out[(size_t) k] = b[k];
            out[(size_t) k].p = w.clampP (b[k].kind, { b[k].p[0], kSeedRef * x[k], b[k].p[2] });
        }
    };
    // the high shelves alone (their S^T S and S^T r kept for the pairs)
    std::array<double, kMaxSeedCorners> hh {}, rh {};
    for (int j = 0; j < nc && useH; ++j)
    {
        const Band bh = shelfAt (kHighShelf, j);
        w.eval (bh, w.rb.data());
        hh[(size_t) j] = dot (w.rb.data(), w.rb.data()) + reg;
        rh[(size_t) j] = dot (w.r.data(), w.rb.data());
        const double x = rh[(size_t) j] / hh[(size_t) j];
        take (rh[(size_t) j] * x, 1, &bh, &x);
    }
    // each low shelf alone, and with each high shelf above it (the 2 x 2 system, by Cramer's rule)
    for (int i = 0; i < nc && useL; ++i)
    {
        const Band bl = shelfAt (kLowShelf, i);
        w.eval (bl, w.trial.data());
        const double ll = dot (w.trial.data(), w.trial.data()) + reg, rl = dot (w.r.data(), w.trial.data());
        const double x = rl / ll;
        take (rl * x, 1, &bl, &x);
        for (int j = i + 1; j < nc && useH && maxSeeds >= 2; ++j)
        {
            const Band pair[2] { bl, shelfAt (kHighShelf, j) };
            w.eval (pair[1], w.rb.data());
            const double lh = dot (w.trial.data(), w.rb.data()), det = ll * hh[(size_t) j] - lh * lh;
            if (! (det > 1.0e-9 * ll * hh[(size_t) j])) continue;
            const double xs[2] { (hh[(size_t) j] * rl - lh * rh[(size_t) j]) / det, (ll * rh[(size_t) j] - lh * rl) / det };
            take (rl * xs[0] + rh[(size_t) j] * xs[1], 2, pair, xs);
        }
    }
    return n;
}

/** Inserts band b at index bi (its response comes out of the residual). */
inline void insertBand (Work& w, int bi, const Band& b) noexcept
{
    w.eval (b, w.trial.data());
    for (int i = 0; i < w.m; ++i) w.r[(size_t) i] -= w.trial[(size_t) i];
    for (int k = w.nb; k > bi; --k) w.band[(size_t) k] = w.band[(size_t) k - 1];
    w.band[(size_t) bi] = b;
    ++w.nb;
    if (b.kind != kBell) w.haveShelf[b.kind] = true;
}

/** Removes band bi (its response goes back into the residual). */
inline void removeBand (Work& w, int bi) noexcept
{
    w.eval (w.band[(size_t) bi], w.trial.data());
    for (int i = 0; i < w.m; ++i) w.r[(size_t) i] += w.trial[(size_t) i];
    if (w.band[(size_t) bi].kind != kBell) w.haveShelf[w.band[(size_t) bi].kind] = false;
    for (int k = bi; k < w.nb - 1; ++k) w.band[(size_t) k] = w.band[(size_t) k + 1];
    --w.nb;
}

/** Greedy step: proposes bells at the three most energetic lobes of the residual and shelves at shelf-like ends,
    adds the candidate that lowers the cost most and refines it alone. False when none helps. Each candidate is
    tried at its estimated gain (the lobe's peak, the edge's value) and, with lsGains or when none of those
    helps, also at the least-squares gain for its shape (a band's dB response is close to proportional to its
    gain). The two differ where the Q range cannot follow a lobe's width: a bell at the peak gain overshoots,
    while a lower one still fits part of the residual. */
inline bool addBand (Work& w, bool lsGains) noexcept
{
    const int m = w.m;
    if (w.nb >= kMaxFitBands) return false;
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

    // a shelf where an end is shelf-like; a bell for each lobe, except one that peaks on an end a shelf is
    // proposed for (a bell centred on the edge of the grid is a shelf in disguise, and less readable)
    std::array<Band, 5> cand {};
    int nc = 0;
    bool shelfAt[2] {};
    for (int h = 0; h < 2; ++h)
        if (! w.haveShelf[h == 0 ? kLowShelf : kHighShelf] && shelfLike (w, h != 0))
        {
            cand[(size_t) nc++] = shelfFromEdge (w, h != 0);
            shelfAt[h] = true;
        }
    for (const auto& l : top)
        if (l.peak >= 0 && ! (shelfAt[0] && l.peak == 0) && ! (shelfAt[1] && l.peak == m - 1))
            cand[(size_t) nc++] = bellFromPeak (w, l.peak);

    const double other = w.penalty();
    const auto costOf = [&w, m, other] (double gain) {
        double c = other + w.rho * gain * gain;
        for (int i = 0; i < m; ++i) { const double e = w.r[(size_t) i] - w.trial[(size_t) i]; c += e * e; }
        return c;
    };
    double best = w.cost();
    int bestK = -1;
    std::array<double, std::tuple_size<decltype (cand)>::value> ls {};   // per candidate: the least-squares gain for its shape
    for (int k = 0; k < nc && w.budget > 0; ++k)
    {
        const Band& c = cand[(size_t) k];
        w.eval (c, w.trial.data());
        const double ck = costOf (c.p[1]);
        if (ck < best) { best = ck; bestK = k; }
        double rs = 0.0, ss = 0.0;
        for (int i = 0; i < m; ++i) { rs += w.r[(size_t) i] * w.trial[(size_t) i]; ss += w.trial[(size_t) i] * w.trial[(size_t) i]; }
        ls[(size_t) k] = ss > 0.0 ? c.p[1] * rs / (ss + w.rho * c.p[1] * c.p[1]) : 0.0;
    }
    if (lsGains || bestK < 0)
        for (int k = 0; k < nc && w.budget > 0; ++k)
        {
            if (! (std::abs (ls[(size_t) k]) > 1.0e-3)) continue;
            Band b = cand[(size_t) k];
            b.p = w.clampP (b.kind, { b.p[0], ls[(size_t) k], b.p[2] });
            w.eval (b, w.trial.data());
            const double ck = costOf (b.p[1]);
            if (ck < best) { best = ck; bestK = k; cand[(size_t) k] = b; }
        }
    if (bestK < 0) return false;
    insertBand (w, w.nb, cand[(size_t) bestK]);
    refineBand (w, w.nb - 1, 8);
    return true;
}

/** Twin merge (step 3): two bands of one kind within kTwinOct octave of each other with Qs within a factor
    kTwinQRatio read as one band. They come from stacking at the Q bound (a narrower peak than maxQ allows) or from
    the gain penalty, which a gain split over identical bands lowers (k bands of G / k pay G^2 / k). The closest such
    pair is replaced by one band (the sum of the gains at the mean log frequency and log Q; coincident bands' dB
    responses add, but a band's shape changes with its gain, so the merged band is refined alone); the merge stays if
    the RMS residual grows by less than kTwinRmsDb and kTwinRmsRel of itself, else the pair stays as it was. Bounded
    rather than budgeted (it runs after the budget is spent): at most 2 kMaxFitBands tries of ~30 band evaluations. */
inline void mergeTwins (Work& w) noexcept
{
    std::array<bool, kMaxFitBands * kMaxFitBands> keep {};   // pairs (a, b), a < b, tried and left apart
    const double qSpread = std::log (kTwinQRatio);
    for (int tries = 0; tries < 2 * kMaxFitBands; ++tries)
    {
        int ia = -1, ib = -1;
        double closest = 0.0;
        for (int a = 0; a < w.nb; ++a)
            for (int b = a + 1; b < w.nb; ++b)
            {
                const Band& x = w.band[(size_t) a];
                const Band& y = w.band[(size_t) b];
                const double d = std::abs (x.p[0] - y.p[0]);
                if (x.kind != y.kind || d > kTwinOct || std::abs (x.p[2] - y.p[2]) > qSpread || keep[(size_t) (a * kMaxFitBands + b)]) continue;
                if (ia < 0 || d < closest) { closest = d; ia = a; ib = b; }
            }
        if (ia < 0) return;
        const auto savedBands = w.band;
        const auto savedR = w.r;
        const int savedN = w.nb;
        const bool savedShelf[3] { w.haveShelf[0], w.haveShelf[1], w.haveShelf[2] };
        const double before = w.rms();
        const Band x = w.band[(size_t) ia], y = w.band[(size_t) ib];
        Band one;
        one.kind = x.kind;
        one.p = w.clampP (x.kind, { 0.5 * (x.p[0] + y.p[0]), x.p[1] + y.p[1], 0.5 * (x.p[2] + y.p[2]) });
        removeBand (w, ib);   // (ib > ia: ia keeps its index)
        removeBand (w, ia);
        insertBand (w, w.nb, one);
        w.budget = std::max (w.budget, 8LL * kTwinRefine * w.m);   // (a refinement needs budget left)
        refineBand (w, w.nb - 1, kTwinRefine);
        if (w.rms() < before + std::min (kTwinRmsDb, kTwinRmsRel * before))
        {
            keep = {};   // (the indices moved)
            continue;
        }
        w.band = savedBands;
        w.r = savedR;
        w.nb = savedN;
        for (int k = 0; k < 3; ++k) w.haveShelf[k] = savedShelf[k];
        keep[(size_t) (ia * kMaxFitBands + ib)] = true;
    }
}

/** Simplification: a fit can end with redundant bands (two or three bells stacked where one would do, reached
    from different greedy starts). Each band with another within half an octave, or under 0.5 dB, is tried for
    removal, smallest gain first: its neighbours are refined again and the removal stays if the RMS residual
    grows by less than 0.005 dB. */
inline void simplify (Work& w) noexcept
{
    std::array<bool, kMaxFitBands> tried {};
    while (w.budget > 0)
    {
        int pick = -1;
        for (int b = 0; b < w.nb; ++b)
        {
            if (tried[(size_t) b]) continue;
            bool crowded = std::abs (w.band[(size_t) b].p[1]) < 0.5;
            for (int c = 0; c < w.nb && ! crowded; ++c)
                crowded = c != b && std::abs (w.band[(size_t) c].p[0] - w.band[(size_t) b].p[0]) < 0.5;
            if (crowded && (pick < 0 || std::abs (w.band[(size_t) b].p[1]) < std::abs (w.band[(size_t) pick].p[1]))) pick = b;
        }
        if (pick < 0) return;
        const auto savedBands = w.band;
        const auto savedR = w.r;
        const int savedN = w.nb;
        const bool savedShelf[3] { w.haveShelf[0], w.haveShelf[1], w.haveShelf[2] };
        const double before = w.rms(), lf0 = w.band[(size_t) pick].p[0];
        removeBand (w, pick);
        refineAround (w, lf0, 8, 0);
        if (w.rms() <= before + 0.005)
        {
            for (int b = pick; b < w.nb; ++b) tried[(size_t) b] = tried[(size_t) b + 1];   // (flags follow the bands)
            tried[(size_t) w.nb] = false;
            continue;
        }
        w.band = savedBands;
        w.r = savedR;
        w.nb = savedN;
        for (int k = 0; k < 3; ++k) w.haveShelf[k] = savedShelf[k];
        tried[(size_t) pick] = true;
    }
}
} // namespace cfit

/** Fits bells (and a low / high shelf at the ends) to a target curve: targetDb at freqs (Hz, log-spaced; any
    order; points that are not finite, not positive or at / above Nyquist are ignored; with fewer than 3 valid
    points nothing is fitted). sampleRate sets Nyquist only (the rate clamped to 8 kHz .. 1.536 MHz); a rate that
    is not finite or not positive is unknown (e.g. not prepared yet) and drops no point. Band magnitudes are FilterDesign's analog responses. Every band stays within the
    options: |gain| <= maxGainDb, Q in minQ .. maxQ (shelves at most kFitShelfMaxQ), bells inside the target's
    frequency range and shelves up to an octave beyond it, all within 10 Hz .. 30 kHz; shelves are 12 dB/oct.
    Writes the bands to `out`, sorted by frequency, and returns their count (0 .. min (maxBands, kMaxFitBands)). */
inline int fitCurve (const double* freqs, const double* targetDb, int numPoints, double sampleRate, const FitOptions& options,
                     BandSpec* out) noexcept
{
    if (freqs == nullptr || targetDb == nullptr || out == nullptr || numPoints <= 0) return 0;
    // options: a non-finite value means its default; minQ > maxQ is taken as the range between them
    const FitOptions def;
    const auto orDefault = [] (double v, double d) { return std::isfinite (v) ? v : d; };
    const int maxBands = std::min (kMaxFitBands, std::max (0, options.maxBands));
    const double gMax = clampd (orDefault (options.maxGainDb, def.maxGainDb), 0.0, kMaxGainDb);
    double qLo = clampd (orDefault (options.minQ, def.minQ), kMinQ, kMaxQ), qHi = clampd (orDefault (options.maxQ, def.maxQ), kMinQ, kMaxQ);
    if (qLo > qHi) std::swap (qLo, qHi);
    const double tol = std::max (0.0, orDefault (options.toleranceDb, def.toleranceDb));
    const double nyquist = std::isfinite (sampleRate) && sampleRate > 0.0 ? 0.5 * std::min (1536000.0, std::max (8000.0, sampleRate))
                                                                         : std::numeric_limits<double>::infinity();
    if (maxBands == 0 || ! (gMax > 0.0)) return 0;

    cfit::Work w;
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
    for (size_t k = 0; k < 3; ++k)
    {
        auto& L = w.lim;
        const double reach = k == cfit::kBell ? 1.0 : 2.0;
        L.fLo[k] = std::min (kMaxFreqHz, std::max (kMinFreqHz, w.f[0] / reach));
        L.fHi[k] = std::max (L.fLo[k], std::min (kMaxFreqHz, w.f[(size_t) w.m - 1] * reach));
        L.qLo[k] = qLo;
        L.qHi[k] = k == cfit::kBell ? qHi : std::max (qLo, std::min (qHi, kFitShelfMaxQ));
        L.lo[k] = { std::log2 (L.fLo[k]), -gMax, std::log (L.qLo[k]) };
        L.hi[k] = { std::log2 (L.fHi[k]), gMax, std::log (L.qHi[k]) };
    }
    if (! options.allowShelves) w.haveShelf[cfit::kLowShelf] = w.haveShelf[cfit::kHighShelf] = true;   // (never proposed)
    w.rho = cfit::kGainPenalty * w.m;

    // the budget of a start: half for adding bands, the rest for the joint polish (down to a fifth) and the
    // simplification; a quarter more for a refill round
    const long long total = (cfit::kBudgetBase + cfit::kBudgetPerBand * maxBands) * w.m;
    // greedy: adds the best candidate and refines its neighbourhood while the budget is above `reserve`. A band
    // that gains (almost) nothing is not worth showing: it is dropped, the step is tried once more with every
    // candidate at its least-squares gain too, then the round stops.
    const auto grow = [&w, maxBands, tol] (long long reserve) noexcept {
        double rms = w.rms();
        bool retry = false;
        while (w.nb < maxBands && rms >= tol && w.budget > reserve)
        {
            if (! cfit::addBand (w, retry)) break;
            cfit::refineAround (w, w.band[(size_t) w.nb - 1].p[0], 3, reserve);
            const double after = w.rms();
            if (rms - after < 0.002 + 0.002 * rms)
            {
                cfit::removeBand (w, w.nb - 1);
                if (retry) break;
                retry = true;
                rms = w.rms();
                continue;
            }
            retry = false;
            rms = after;
        }
    };
    // one start (steps 1-4) from the bands in w, on `budget`
    const auto start = [&w, &grow, maxBands, tol] (long long budget) noexcept {
        w.budget = budget;
        grow (budget / 2);
        cfit::refineAll (w, 40, budget / 5);
        cfit::mergeTwins (w);
        cfit::simplify (w);
        cfit::mergeTwins (w);   // (refining the neighbours of a removed band can make twins)
        // refill: the polish and the simplification can leave room for more (a band removed; a greedy stop the
        // joint polish has since moved past, which happens with Q ranges narrower than the target's features)
        if (w.nb < maxBands && w.rms() >= tol)
        {
            const int before = w.nb;
            w.budget = std::max (0LL, w.budget) + budget / 4;
            grow (budget / 8);
            if (w.nb > before)
            {
                cfit::refineAll (w, 20, 0);
                cfit::mergeTwins (w);
            }
        }
    };
    start (total);

    // step 5, the second start from shelf seeds, if the first misses the tolerance (and kSecondStartDb); the fit with
    // the lower cost stays
    if (options.allowShelves && w.rms() >= std::max (tol, cfit::kSecondStartDb))
    {
        const auto firstBands = w.band;
        const auto firstR = w.r;
        const int firstN = w.nb;
        const double firstCost = w.cost();
        w.nb = 0;
        w.r = w.t;
        w.haveShelf[cfit::kLowShelf] = w.haveShelf[cfit::kHighShelf] = false;
        w.budget = total / 2;
        std::array<cfit::Band, 2> seeds {};
        const int ns = cfit::shelfSeeds (w, maxBands, seeds);
        for (int k = 0; k < ns; ++k) cfit::insertBand (w, w.nb, seeds[(size_t) k]);
        if (ns > 0) cfit::refineAll (w, 8, 0);
        start (std::max (0LL, w.budget));
        if (! (w.cost() < firstCost))
        {
            w.band = firstBands;
            w.r = firstR;
            w.nb = firstN;   // (haveShelf is not used past this point)
        }
    }

    // sorted by frequency (bands numbered left to right)
    std::array<int, kMaxFitBands> order {};
    for (int b = 0; b < w.nb; ++b) order[(size_t) b] = b;
    std::sort (order.begin(), order.begin() + w.nb, [&w] (int a, int b) { return w.band[(size_t) a].p[0] < w.band[(size_t) b].p[0]; });
    for (int b = 0; b < w.nb; ++b)
    {
        const cfit::Band& band = w.band[(size_t) order[(size_t) b]];
        const auto k = (size_t) band.kind;
        out[b] = cfit::toSpec (band.kind, band.p);
        out[b].freq = std::min (w.lim.fHi[k], std::max (w.lim.fLo[k], out[b].freq));   // (exp2 (log2 x) may miss x by an ulp)
        out[b].q = std::min (w.lim.qHi[k], std::max (w.lim.qLo[k], out[b].q));
    }
    return w.nb;
}

/** EQ Match target: (reference - current) in dB, smoothed over smoothingOct octaves, scaled by amount, limited
    to +-maxDb and level-aligned: shifted so that its average over 200 Hz .. 5 kHz is 0 dB (the shift is solved
    together with the limit, so both hold exactly; with no point in that range, the average over all points).
    Smoothing: a local linear fit (in dB over log2 f) to the points within +-smoothingOct / 2 of each point. Where
    the window lies inside the grid and the points are evenly spaced in log f this is exactly the fractional-octave
    moving average; at the ends, where the window is cut, the linear term keeps a slope from bending (local
    regression, Cleveland 1979, with a rectangular kernel). freqs in any order: ascending or descending grids take
    O(n) (a sliding window), any other order O(n^2) (direct sums). A point whose frequency is not finite and
    positive, or whose spectra are not finite, takes no part (its output is 0 dB, as is that of a point whose
    window holds no valid value); a level difference beyond +-120 dB counts as +-120 dB; amount is clamped to +-4,
    maxDb to 0 .. 120. */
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
    const double half = 0.5 * width + 1.0e-9;
    constexpr double kMissing = 1.0e300;   // marks a point that takes no part, or whose window held no valid value
    const auto validF = [freqs] (int i) { return std::isfinite (freqs[i]) && freqs[i] > 0.0; };
    const auto diff = [currentDb, referenceDb] (int i, double& d) {
        const double c = currentDb[i], r = referenceDb[i];
        if (! std::isfinite (c) || ! std::isfinite (r)) return false;
        d = std::min (120.0, std::max (-120.0, r - c));
        return true;
    };

    // the order of the valid frequencies (equal neighbours count as both)
    int first = -1;
    bool ascending = true, descending = true;
    for (int i = 0, prev = -1; i < numPoints; ++i)
        if (validF (i))
        {
            if (prev >= 0)
            {
                ascending = ascending && freqs[i] >= freqs[prev];
                descending = descending && freqs[i] <= freqs[prev];
            }
            if (first < 0) first = i;
            prev = i;
        }
    if (first < 0)
    {
        std::fill (outTargetDb, outTargetDb + numPoints, 0.0);
        return;
    }

    // running sums of 1, x, x^2, y, x y over a window (x = log2 f relative to the first valid point, for conditioning)
    // and the local line's value at xi
    const double x0 = std::log2 (freqs[first]);
    double s0 = 0.0, s1 = 0.0, s2 = 0.0, sy = 0.0, sxy = 0.0;
    const auto accumulate = [&] (int j, double sign) {
        double d;
        if (! validF (j) || ! diff (j, d)) return;
        const double x = std::log2 (freqs[j]) - x0;
        s0 += sign; s1 += sign * x; s2 += sign * x * x; sy += sign * d; sxy += sign * x * d;
    };
    const auto lineAt = [&] (double xi) {
        if (s0 < 0.5) return kMissing;
        const double xb = s1 / s0, yb = sy / s0, sxx = s2 - s0 * xb * xb, sxyc = sxy - s0 * xb * yb;
        const double slope = sxx > 1.0e-9 * s0 * (half * half + 1.0e-12) ? sxyc / sxx : 0.0;
        return gain * (yb + slope * (xi - xb));
    };

    if (ascending || descending)
    {
        // Sorted (a descending grid is swept through a reversed index view): both window edges only move up as the
        // swept position k rises, so two indices and the running sums give every point's line in O(n). A point with
        // an invalid frequency is passed over by both edges (it adds nothing).
        const bool reversed = ! ascending;
        const auto at = [numPoints, reversed] (int k) { return reversed ? numPoints - 1 - k : k; };
        const auto xAt = [&] (int k) { return std::log2 (freqs[at (k)]) - x0; };
        int lo = 0, hi = -1;
        for (int k = 0; k < numPoints; ++k)
        {
            const int i = at (k);
            if (! validF (i)) { outTargetDb[i] = kMissing; continue; }
            const double xi = std::log2 (freqs[i]) - x0;
            while (hi + 1 < numPoints && (! validF (at (hi + 1)) || xAt (hi + 1) <= xi + half)) accumulate (at (++hi), 1.0);
            while (lo <= hi && (! validF (at (lo)) || xAt (lo) < xi - half)) accumulate (at (lo++), -1.0);
            outTargetDb[i] = lineAt (xi);
            if (s0 < 0.5) s0 = s1 = s2 = sy = sxy = 0.0;   // (an empty window: no drift carried on)
        }
    }
    else
    {
        // any other order: the window of each point summed directly
        for (int i = 0; i < numPoints; ++i)
        {
            if (! validF (i)) { outTargetDb[i] = kMissing; continue; }
            const double xi = std::log2 (freqs[i]) - x0;
            s0 = s1 = s2 = sy = sxy = 0.0;
            for (int j = 0; j < numPoints; ++j)
                if (validF (j) && std::abs (std::log2 (freqs[j]) - x0 - xi) <= half) accumulate (j, 1.0);
            outTargetDb[i] = lineAt (xi);
        }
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
    // the plain mean is the answer when nothing clips with it (exact, and 0 for a target that is already aligned)
    double c = 0.0;
    {
        double s = 0.0;
        int n = 0;
        for (int i = 0; i < numPoints; ++i)
            if (outTargetDb[i] < kMissing && (! any || inRange (i))) { s += outTargetDb[i]; ++n; }
        c = n > 0 ? s / n : 0.0;
    }
    bool clips = false;
    for (int i = 0; i < numPoints && ! clips; ++i) clips = outTargetDb[i] < kMissing && std::abs (outTargetDb[i] - c) > limit;
    if (clips)
    {
        double cLo = -span - limit - 1.0, cHi = span + limit + 1.0;
        for (int it = 0; it < 200 && cHi - cLo > 1.0e-12; ++it)
        {
            const double cm = 0.5 * (cLo + cHi);
            (meanAfter (cm) > 0.0 ? cLo : cHi) = cm;
        }
        c = 0.5 * (cLo + cHi);
    }
    for (int i = 0; i < numPoints; ++i)
        outTargetDb[i] = outTargetDb[i] < kMissing ? std::min (limit, std::max (-limit, outTargetDb[i] - c)) : 0.0;
}
} // namespace vernier::dsp
