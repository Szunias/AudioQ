#pragma once

// VERNIER DSP: filter design (pure C++17, header-only, no JUCE).
//
// Every band shape is defined once, as an analog prototype (a cascade of first- and second-order sections in
// s). Three realisations are derived from it:
//   analogResponse        the prototype itself, H(j 2 pi f) - what the display draws and the fitter models;
//   designDigital         the zero-latency filter: an analog-matched (not bilinear) cascade of biquads;
//   linearPhaseMagnitude  the magnitude a linear-phase FIR should realise (the prototype, or an ideal brickwall).
//
// Analog-matched design (designDigital). Each analog section is realised by one digital section whose
//   - poles are the analog poles mapped by impulse invariance, z = exp (s T), and whose
//   - numerator matches the analog magnitude exactly at DC, at Nyquist and at a third frequency where the
//     section's shape is defined (a bell's centre, a shelf's mid-gain point, a cut's corner),
// after M. Vicanek, "Matched Second Order Digital Filters" (2016). Because the Nyquist value is the analog
// one, nothing is cramped near fs / 2. First-order sections use the one-pole matched shelf (Vicanek, "Matched
// One-Pole Digital Shelving Filters", 2019): pole and numerator together match DC, Nyquist and the third point.
// Refinements of the method used here (each is commented where it is implemented):
//   - squared magnitudes of the digital denominator are evaluated from the pole positions, (1 - r)^2 +
//     4 r sin^2 ((w - theta) / 2), so low corners at high sample rates do not cancel catastrophically;
//   - the numerator solution is rearranged into a cancellation-free closed form;
//   - a pole/zero section (bell, shelf) is realised in the orientation whose roots are sharper or lower: when
//     the zeros are the better poles, the inverse section is designed and inverted (its matched numerator is
//     minimum phase, so this is stable). A bell cut is then exactly the inverse of the digital boost. A shelf's
//     sections have a fixed orientation (lower roots as poles), so they never switch;
//   - the resonant pair of a shelf (a resonant pole pair and a resonant zero pair at different frequencies) is
//     split through a helper quadratic into two sections that each carry one resonance as impulse-invariant
//     poles; a shelf root near or above Nyquist is moved below it smoothly (a soft cap that keeps the root's
//     distance to the j-axis point it moves to), so shelves glide continuously past fs / 2;
//   - high-pass sections keep their zeros exactly at DC, notch sections exactly on the unit circle;
//   - designed for a band at rest, the matched cascade is then refined where it misses the analog magnitude
//     (see "Refinement" below); a moving band runs the matched cascade alone (the motion design), which is a
//     continuous function of the parameters slot by slot.
//
// Section count depends only on the shape and slope, never on gain, frequency, Q or refinement, so a band
// whose gain moves through 0 dB keeps the same filter-state layout (a 0 dB bell is identity sections).

#include "Common.h"
#include "Fft.h"

#include <array>
#include <cmath>
#include <complex>

namespace vernier::dsp
{
enum class Shape : int { bell = 0, lowShelf, highShelf, lowCut, highCut, notch, bandPass, tiltShelf, flatTilt, numShapes };
enum class Slope : int { db6 = 0, db12, db18, db24, db30, db36, db48, db72, db96, brickwall, numSlopes };

struct BandSpec
{
    Shape shape = Shape::bell;
    double freq = 1000.0;   // Hz, 10 .. 30000
    double gainDb = 0.0;    // -30 .. +30
    double q = 1.0;         // 0.025 .. 40
    Slope slope = Slope::db12;
};

constexpr int kMaxSections = 16;
struct SectionList
{
    std::array<Biquad, kMaxSections> s {};
    int n = 0;
    bool refined = false;   // designDigital: a numerical fit was kept (the sections are not the closed-form matched ones)
};

// Parameter limits (the APVTS ranges); every entry point clamps to them.
constexpr double kMinFreqHz = 10.0, kMaxFreqHz = 30000.0, kMaxGainDb = 30.0, kMinQ = 0.025, kMaxQ = 40.0;
// Bells, cuts, notches and band passes are designed at no more than this fraction of fs (see designDigital).
constexpr double kMaxDesignFraction = 0.49;
// Q of a Butterworth second-order section: a cut's Q control is relative to it.
constexpr double kButterworthQ = 0.70710678118654752440;
// Brickwall (linear phase): width of the raised-cosine transition, in octaves.
constexpr double kBrickwallTransitionOct = 1.0 / 24.0;

/** Filter order of a slope: 6 dB/oct per order. Brickwall is 16 in IIR form. */
inline int slopeOrder (Slope s) noexcept
{
    switch (s)
    {
        case Slope::db6:  return 1;
        case Slope::db12: return 2;
        case Slope::db18: return 3;
        case Slope::db24: return 4;
        case Slope::db30: return 5;
        case Slope::db36: return 6;
        case Slope::db48: return 8;
        case Slope::db72: return 12;
        case Slope::db96: return 16;
        case Slope::brickwall: return 16;
        case Slope::numSlopes: break;
    }
    return 2;
}

inline bool usesGain (Shape s) noexcept
{
    return s == Shape::bell || s == Shape::lowShelf || s == Shape::highShelf || s == Shape::tiltShelf || s == Shape::flatTilt;
}

inline bool usesQ (Shape s) noexcept
{
    return (int) s >= 0 && s < Shape::numShapes && s != Shape::flatTilt;
}

inline bool usesSlope (Shape s) noexcept
{
    return s == Shape::lowShelf || s == Shape::highShelf || s == Shape::lowCut || s == Shape::highCut
        || s == Shape::notch || s == Shape::bandPass || s == Shape::tiltShelf;
}

namespace fdetail
{
using cd = std::complex<double>;

// ------------------------------------------------------------------------------------------------------------
// Parameter hygiene: non-finite values fall back to the defaults, everything is clamped to the legal ranges.

inline BandSpec sanitise (const BandSpec& in) noexcept
{
    BandSpec b;
    const int sh = (int) in.shape, sl = (int) in.slope;
    b.shape = (sh >= 0 && sh < (int) Shape::numShapes) ? in.shape : Shape::bell;
    b.slope = (sl >= 0 && sl < (int) Slope::numSlopes) ? in.slope : Slope::db12;
    b.freq = std::isfinite (in.freq) ? std::min (kMaxFreqHz, std::max (kMinFreqHz, in.freq)) : 1000.0;
    b.gainDb = std::isfinite (in.gainDb) ? std::min (kMaxGainDb, std::max (-kMaxGainDb, in.gainDb)) : 0.0;
    b.q = std::isfinite (in.q) ? std::min (kMaxQ, std::max (kMinQ, in.q)) : 1.0;
    return b;
}

inline double sanitiseRate (double fs) noexcept
{
    return std::isfinite (fs) ? std::min (1536000.0, std::max (8000.0, fs)) : 48000.0;
}

// ------------------------------------------------------------------------------------------------------------
// Analog prototype: a constant gain times a cascade of sections in the normalised variable u = s / (2 pi f):
//     H(u) = (n0 + n1 u + n2 u^2) / (d0 + d1 u + d2 u^2)      (first order: n2 = d2 = 0; constant: also n1 = d1 = 0)
// with all d > 0 (stable) and n >= 0. `fm` is where the section's shape is defined; the digital design matches
// the analog magnitude exactly there.

struct ASection
{
    double n0 = 1.0, n1 = 0.0, n2 = 0.0, d0 = 1.0, d1 = 0.0, d2 = 0.0;
    double f = 1000.0;    // normalisation frequency, Hz
    double fm = 1000.0;   // matching frequency, Hz
    int orient = 0;       // digital realisation: 0 chooses (see matchSecondOrder), +1 poles from d, -1 poles from n

    int order() const noexcept { return ! same (d2, 0.0) || ! same (n2, 0.0) ? 2 : (! same (d1, 0.0) || ! same (n1, 0.0) ? 1 : 0); }

    cd at (double hz) const noexcept
    {
        const cd u (0.0, hz / f);
        return (n0 + u * (n1 + u * n2)) / (d0 + u * (d1 + u * d2));
    }

    /** |H|^2 in real arithmetic (exact zero on a jw-axis zero). */
    double mag2 (double hz) const noexcept
    {
        const double x = hz / f, x2 = x * x;
        const double nr = n0 - n2 * x2, ni = n1 * x, dr = d0 - d2 * x2, di = d1 * x;
        return (nr * nr + ni * ni) / (dr * dr + di * di);
    }

    double mag (double hz) const noexcept { return std::sqrt (mag2 (hz)); }
};

inline ASection section2 (double n0, double n1, double n2, double d0, double d1, double d2, double f, double fm, int orient = 0) noexcept
{
    ASection a; a.n0 = n0; a.n1 = n1; a.n2 = n2; a.d0 = d0; a.d1 = d1; a.d2 = d2; a.f = f; a.fm = fm; a.orient = orient;
    return a;
}

inline ASection section1 (double n0, double n1, double d0, double d1, double f, double fm) noexcept
{
    return section2 (n0, n1, 0.0, d0, d1, 0.0, f, fm);
}

struct ACascade
{
    std::array<ASection, kMaxSections> s {};
    int n = 0;
    double gain = 1.0;

    void add (const ASection& a) noexcept { if (n < kMaxSections) s[(size_t) n++] = a; }

    cd at (double hz) const noexcept
    {
        cd h (gain, 0.0);
        for (int i = 0; i < n; ++i) h *= s[(size_t) i].at (hz);
        return h;
    }
};

/** Q of the Butterworth pole pairs of order N, ascending (the last is the highest). Returns the pair count;
    an odd order adds one real pole. Pair k sits at psi_k from the negative real axis, Q_k = 1 / (2 cos psi_k). */
inline int butterworthQs (int order, double* q) noexcept
{
    const int pairs = order / 2;
    for (int k = 0; k < pairs; ++k)
    {
        const double psi = (order % 2 == 0) ? (2.0 * k + 1.0) * kPi / (2.0 * order) : (k + 1.0) * kPi / order;
        q[k] = 0.5 / std::cos (psi);
    }
    return pairs;
}

/** Butterworth pair Qs with the highest one multiplied by qScale (a cut's or a shelf's Q control). */
inline int scaledButterworthQs (int order, double qScale, double* q) noexcept
{
    const int pairs = butterworthQs (order, q);
    if (pairs > 0) q[pairs - 1] *= qScale;
    return pairs;
}

/** Number of sections a notch or band pass cascades for a slope: one second-order section per 6 dB/oct, so
    the label is the measured slope of the band pass skirts (and of the notch walls, per octave of distance
    from the centre). */
inline int notchBandSections (Slope s) noexcept { return std::max (1, std::min (kMaxSections, slopeOrder (s))); }

/** Shelving cascade of order N (Butterworth shelving filter: zeros and poles on circles whose radii differ by
    G^(1/N), Butterworth angles), normalised so that f0 is the mid-gain point (exactly G/2 in dB at f0 for any
    order and Q, so the shelf is symmetric in dB: H_-G = 1 / H_G). Q scales the highest-Q section.
    The high shelf's gain G is the cascade's constant gain (its sections are unity at DC), so a 0 dB shelf is
    made of identity sections. The highest-Q pair always occupies two sections (see below). Every section is a
    continuous function of gain, frequency and Q. */
constexpr double kShelfHelperQ = 1.0;

/** 0 below 0, 1 above 1, a cubic with zero slope at both ends in between. */
inline double smoothStep (double x) noexcept
{
    x = std::min (1.0, std::max (0.0, x));
    return x * x * (3.0 - 2.0 * x);
}

inline void addShelf (bool high, double gainDb, int order, double q, double f0, ACascade& a) noexcept
{
    // rho = G^(1/(2N)); low shelf: zeros at radius rho, poles at 1/rho (DC gain G, HF gain 1);
    // high shelf = G x (low shelf of 1/G).
    const double rho = std::pow (10.0, gainDb / (40.0 * order));
    double qs[8] {};
    const int pairs = scaledButterworthQs (order, q / kButterworthQ, qs);
    if (high) a.gain *= std::pow (10.0, gainDb / 20.0);
    if (order % 2 != 0)
    {
        if (high) a.add (section1 (1.0 / rho, 1.0, rho, 1.0, f0, f0));   // zero at -1/rho, pole at -rho (u units)
        else      a.add (section1 (rho, 1.0, 1.0 / rho, 1.0, f0, f0));
    }
    for (int k = 0; k < pairs; ++k)
    {
        const double qk = qs[k];
        // pair k: zeros at radius rho (low shelf) or 1/rho (high shelf), poles at the reciprocal radius
        const double rz = high ? 1.0 / rho : rho, rp = 1.0 / rz;
        const double n0 = rz * rz, n1 = rz / qk, d0 = rp * rp, d1 = rp / qk;
        // a pair of equal Q (every pair but the last) is realised with its lower roots as the digital poles (the
        // higher ones, which can lie above Nyquist, become matched zeros); at 0 dB it is the identity, so the
        // fixed orientation is continuous through 0 dB
        if (k < pairs - 1) { a.add (section2 (n0, n1, 1.0, d0, d1, 1.0, f0, f0, rz < rp ? -1 : +1)); continue; }
        // The pair that carries the Q control has a resonant zero pair N and a resonant pole pair D at different
        // frequencies (a dip and a peak). One impulse-invariant section can carry only one of them, so the pair is
        // split through a helper quadratic H: (N / H) x (H / D), the analog product unchanged. N / H is realised
        // with N's roots as the digital poles of its inverse (they become exact zeros) and H / D with D's as its
        // poles, so both resonances are impulse-invariant and the helper is what the matched numerators
        // approximate. H sits at the higher root pair's frequency with Q min (1, Qk): at Qk <= 1 (no resonance to
        // speak of) H is the higher root pair itself, so its section is the identity and the other one is the
        // whole pair with its lower roots as poles. A higher root pair near or above Nyquist is moved below it by
        // impulseInvariantPoles (smoothly, keeping its weight on the band near Nyquist). Nothing switches between
        // structures: every coefficient is continuous in every parameter, and the section count never depends
        // on them.
        const double hHigh = std::max (rz, rp);   // the higher roots' frequency, in units of f0
        const double qh = std::min (kShelfHelperQ, qk);
        const double h0 = hHigh * hHigh, h1 = hHigh / qh;
        const double fmH = f0 * hHigh;   // both matched numerators approximate H: matched at its frequency
        a.add (section2 (n0, n1, 1.0, h0, h1, 1.0, f0, fmH, -1));   // N / H: poles from N
        a.add (section2 (h0, h1, 1.0, d0, d1, 1.0, f0, fmH, +1));   // H / D: poles from D
    }
}

/** Butterworth cut of order N (odd orders add a first-order section); Q multiplies the highest-Q pair's Q by
    Q / 0.7071 to add resonance. lowCut = high pass. */
inline void addCut (bool lowCut, int order, double q, double f0, ACascade& a) noexcept
{
    double qs[8] {};
    const int pairs = scaledButterworthQs (order, q / kButterworthQ, qs);
    if (order % 2 != 0)
        a.add (lowCut ? section1 (0.0, 1.0, 1.0, 1.0, f0, f0) : section1 (1.0, 0.0, 1.0, 1.0, f0, f0));
    for (int k = 0; k < pairs; ++k)
        a.add (lowCut ? section2 (0.0, 0.0, 1.0, 1.0, 1.0 / qs[k], 1.0, f0, f0)
                      : section2 (1.0, 0.0, 0.0, 1.0, 1.0 / qs[k], 1.0, f0, f0));
}

/** Second-order band pass, unity at f0: (u / Q) / (u^2 + u / Q + 1). */
inline ASection bandPassSection (double q, double f0) noexcept { return section2 (0.0, 1.0 / q, 0.0, 1.0, 1.0 / q, 1.0, f0, f0); }

/** Flat tilt: first-order high shelves one octave apart from 10 Hz to 40 kHz (13 of them), each stepping
    G / 5 dB, sum to a straight line of G / 5 dB per octave plus a small ripple, periodic in log f; the constant
    gain puts the line (not the ripple) through 0 dB at f0. The chain is finite, so the shelves missing beyond
    each end would still tilt the band edges: their tails fall as 1 / f^2 (and f^2 above), like the end
    shelves' own, and the sum of the missing tails is 1/4 + 1/16 + ... = 1/3 of the end shelf's, so moving each
    end shelf inward by sqrt (4/3) in frequency (its tail grows by 4/3) absorbs it. The response then stays
    within 0.22 dB of the line over 20 Hz .. 20 kHz at every gain. */
constexpr int kFlatTiltShelves = 13;

inline double flatTiltCentre (int k) noexcept
{
    const double c = 10.0 * std::ldexp (1.0, k);
    const double endShift = 1.1547005383792515;   // sqrt (4/3)
    return k == 0 ? c * endShift : (k == kFlatTiltShelves - 1 ? c / endShift : c);
}

inline void addFlatTilt (double gainDb, double f0, ACascade& a) noexcept
{
    const double rho = std::pow (10.0, gainDb / 5.0 / 40.0);   // each shelf: G_k = rho^2 = (G / 5) dB
    for (int k = 0; k < kFlatTiltShelves; ++k)
    {
        const double fc = flatTiltCentre (k);
        a.add (section1 (rho, rho * rho, rho, 1.0, fc, fc));
    }
    // The cascade is the line plus a ripple periodic in log f (one period per octave). The line, not the ripple,
    // goes through 0 dB at f0: its offset is the ripple's mean, taken over one octave in the middle of the chain
    // (8 points, exact for the ripple's harmonics below the 8th).
    const double slopeDb = gainDb / 5.0;
    double offset = 0.0;
    for (int k = 0; k < 8; ++k)
    {
        const double f = 640.0 * std::exp2 (k / 8.0);
        offset += 20.0 * std::log10 (std::abs (a.at (f))) - slopeDb * std::log2 (f / 640.0);
    }
    offset /= 8.0;
    const double lineAtF0 = offset + slopeDb * std::log2 (f0 / 640.0);
    a.gain = std::isfinite (lineAtF0) ? std::pow (10.0, -lineAtF0 / 20.0) : 1.0;
}

/** The analog prototype of a (sanitised) band at frequency f0, sectioned as the digital design realises it
    (one digital section per analog section, first-order sections merged in pairs). */
inline void buildAnalog (const BandSpec& b, double f0, ACascade& a) noexcept
{
    a = ACascade {};
    const int order = slopeOrder (b.slope);
    switch (b.shape)
    {
        case Shape::bell:
        {
            // Peaking filter symmetric in dB (H_-G = 1 / H_G): (u^2 + u A / Q + 1) / (u^2 + u / (A Q) + 1),
            // A = 10^(G/40); |H(f0)| = G, the poles carry the boost and the zeros the cut. At 0 dB numerator and
            // denominator are equal and the digital section is exactly flat (see matchSecondOrder).
            const double A = std::pow (10.0, b.gainDb / 40.0);
            a.add (section2 (1.0, A / b.q, 1.0, 1.0, 1.0 / (A * b.q), 1.0, f0, f0));
            break;
        }
        case Shape::lowShelf:  addShelf (false, b.gainDb, order, b.q, f0, a); break;
        case Shape::highShelf: addShelf (true, b.gainDb, order, b.q, f0, a); break;
        case Shape::tiltShelf:
            addShelf (true, b.gainDb, order, b.q, f0, a);
            a.gain *= std::pow (10.0, -b.gainDb / 40.0);   // -G/2 below, +G/2 above
            break;
        case Shape::lowCut:  addCut (true, order, b.q, f0, a); break;
        case Shape::highCut: addCut (false, order, b.q, f0, a); break;
        case Shape::notch:
        case Shape::bandPass:
        {
            // n identical sections; each section's Q is chosen so that the cascade's -3 dB bandwidth stays f0 / Q
            // (band pass: |H_s|^2n = 1/2 where Q_s^2 (x - 1/x)^2 = 2^(1/n) - 1; notch: the complement).
            const int n = notchBandSections (b.slope);
            const double k = std::sqrt (std::pow (2.0, 1.0 / n) - 1.0);
            for (int i = 0; i < n; ++i)
            {
                if (b.shape == Shape::notch) a.add (section2 (1.0, 0.0, 1.0, 1.0, k / b.q, 1.0, f0, f0));
                else                         a.add (bandPassSection (b.q * k, f0));
            }
            break;
        }
        case Shape::flatTilt: addFlatTilt (b.gainDb, f0, a); break;
        case Shape::numShapes: break;
    }
}

// ------------------------------------------------------------------------------------------------------------
// Digital realisation.

/** Digital poles stored so that |A(e^jw)|^2 is computed from the pole geometry without cancellation:
    |e^jw - r e^j theta|^2 = (1 - r)^2 + 4 r sin^2 ((w - theta) / 2). */
struct DPoles
{
    int order = 0;
    bool pair = false;                       // complex pair r e^(+-j theta)
    double r = 0.0, oneMinusR = 1.0, theta = 0.0;
    double z1 = 0.0, z2 = 0.0, om1 = 1.0, om2 = 1.0;   // real poles and 1 - z
    double a1 = 0.0, a2 = 0.0;

    /** |A(e^jw)|^2 for A(z) = 1 + a1 z^-1 + a2 z^-2. */
    double mag2 (double w) const noexcept
    {
        if (order == 0) return 1.0;
        if (pair)
        {
            const double sm = std::sin (0.5 * (w - theta)), sp = std::sin (0.5 * (w + theta));
            const double o2 = oneMinusR * oneMinusR;
            return (o2 + 4.0 * r * sm * sm) * (o2 + 4.0 * r * sp * sp);
        }
        const double sh = std::sin (0.5 * w), s2 = sh * sh;
        double m = om1 * om1 + 4.0 * z1 * s2;   // valid for real z >= 0 (impulse-invariant poles are positive)
        if (order == 2) m *= om2 * om2 + 4.0 * z2 * s2;
        return m;
    }
};

/** A complex root pair whose damped frequency is above kRootCapStart fs is moved below kRootCapEnd fs, keeping
    its distance to the point on the j-axis it moves to (see impulseInvariantPoles). */
constexpr double kRootCapStart = 0.47, kRootCapEnd = 0.495;

/** Impulse invariance: z = exp (s T) for the roots of d0 + d1 u + d2 u^2 (u = s / (2 pi f)).
    A complex pair near or above Nyquist cannot be mapped as it is (exp (s T) would alias it to a mirror
    frequency). With softCap (the roots of every shelf section, which glide past Nyquist with f0 and the
    gain) its damped frequency w (rad/sample) saturates smoothly towards kRootCapEnd:
        w' = w0 + D tanh ((w - w0) / D)  above w0 = 2 pi kRootCapStart,  D = 2 pi (kRootCapEnd - kRootCapStart),
    and its damping grows so that its distance to j w' is the true root's: sigma' = sqrt (sigma^2 + (w - w')^2).
    The pole then weighs on the band near w' as the true root does there (the idea of a band above 0.49 fs,
    see aboveLimitStart, applied per root), and the matched numerator restores DC, Nyquist and the third point.
    The map is smooth (w' = w below w0, slope 1 there), so a root that glides past Nyquist (a shelf's upper
    resonance as f0 rises) moves continuously. Real roots never alias and are mapped as they are. */
inline DPoles impulseInvariantPoles (double d0, double d1, double d2, double f, double fs, bool softCap = false) noexcept
{
    DPoles p;
    const double k = kTwoPi * f / fs;   // s T = k u
    if (! same (d2, 0.0))
    {
        p.order = 2;
        const double disc = d1 * d1 - 4.0 * d0 * d2;
        if (disc < 0.0)
        {
            double re = -d1 / (2.0 * d2) * k;
            double im = std::sqrt (-disc) / (2.0 * d2) * k;
            const double w0 = kTwoPi * kRootCapStart, span = kTwoPi * (kRootCapEnd - kRootCapStart);
            if (softCap && im > w0)
            {
                const double capped = w0 + span * std::tanh ((im - w0) / span);
                re = -std::sqrt (re * re + (im - capped) * (im - capped));
                im = capped;
            }
            // without the soft cap (bells, cuts, notches, band passes: designed at f0 <= 0.49 fs) the damped
            // frequency is below 0.49 fs; the hard cap only guards against aliasing
            im = std::min (im, 0.995 * kPi);
            p.pair = true;
            p.r = std::exp (re);
            p.oneMinusR = -std::expm1 (re);
            p.theta = im;
            p.a1 = -2.0 * p.r * std::cos (im);
            p.a2 = p.r * p.r;
        }
        else
        {
            // real roots, computed without cancellation (d1 > 0)
            const double u1 = -(d1 + std::sqrt (disc)) / (2.0 * d2);
            const double u2 = d0 / (d2 * u1);
            p.z1 = std::exp (k * u1); p.om1 = -std::expm1 (k * u1);
            p.z2 = std::exp (k * u2); p.om2 = -std::expm1 (k * u2);
            p.a1 = -(p.z1 + p.z2);
            p.a2 = p.z1 * p.z2;
        }
    }
    else if (! same (d1, 0.0))
    {
        p.order = 1;
        const double u1 = -d0 / d1;
        p.z1 = std::exp (k * u1); p.om1 = -std::expm1 (k * u1);
        p.a1 = -p.z1;
    }
    return p;
}

/** Matched numerator (Vicanek 2016) for given poles: with A0 = |A(1)|^2, A1 = |A(-1)|^2 and
    |B(e^jw)|^2 = B0 cos^2 (w/2) + B1 sin^2 (w/2) - 4 b0 b2 sin^2 w, the targets h0 (DC), hN (Nyquist) and hm
    (at wm) give sqrt (B0) = h0 sqrt (A0) = b0 + b1 + b2, sqrt (B1) = hN sqrt (A1) = b0 - b1 + b2 and
        b0, b2 = (W +- sqrt (D)) / 2,  W = (sqrt B0 + sqrt B1) / 2,  b1 = (sqrt B0 - sqrt B1) / 2,
    where Vicanek's D = W^2 + B2 is rewritten here without cancellation as
        D = (hm^2 |A(e^jwm)|^2 - (c sqrt B0 - s sqrt B1)^2) / (4 c s),  c = cos^2 (wm/2), s = sin^2 (wm/2).
    D < 0 means the third target is unreachable; D = 0 (zeros on the unit circle) is then the closest.
    B(1) >= 0, B(-1) >= 0 and b0 >= |b2| make the numerator minimum phase. */
inline Biquad matchedNumerator (const DPoles& p, double h0, double hN, double hm, double wm) noexcept
{
    const double sq0 = h0 * std::sqrt (p.mag2 (0.0)), sq1 = hN * std::sqrt (p.mag2 (kPi));
    const double sh = std::sin (0.5 * wm), ch = std::cos (0.5 * wm);
    const double s = sh * sh, c = ch * ch;
    const double e = c * sq0 - s * sq1;
    double D = (hm * hm * p.mag2 (wm) - e * e) / (4.0 * c * s);
    if (! (D > 0.0)) D = 0.0;
    const double W = 0.5 * (sq0 + sq1), rd = std::sqrt (D);
    Biquad q;
    q.b0 = 0.5 * (W + rd);
    q.b1 = 0.5 * (sq0 - sq1);
    q.b2 = 0.5 * (W - rd);
    q.a1 = p.a1;
    q.a2 = p.a2;
    return q;
}

/** True if 1 + a1 z^-1 + a2 z^-2 has both roots strictly inside |z| < 1 - margin (stability triangle). */
inline bool stableWithMargin (double a1, double a2, double margin = 1.0e-12) noexcept
{
    if (! std::isfinite (a1) || ! std::isfinite (a2)) return false;
    const double rmax = 1.0 - margin;
    return std::abs (a2) < rmax * rmax && std::abs (a1) < rmax * (1.0 + a2 / rmax);
}

inline Biquad identityBiquad() noexcept { return Biquad {}; }

inline Biquad scaled (Biquad q, double g) noexcept { q.b0 *= g; q.b1 *= g; q.b2 *= g; return q; }

/** 1 / H for a biquad whose numerator is strictly minimum phase; returns false if it is not. */
inline bool invert (const Biquad& q, Biquad& out) noexcept
{
    if (! (q.b0 > 0.0) || ! std::isfinite (q.b0)) return false;
    const double a1 = q.b1 / q.b0, a2 = q.b2 / q.b0;
    if (! stableWithMargin (a1, a2)) return false;
    out.b0 = 1.0 / q.b0; out.b1 = q.a1 / q.b0; out.b2 = q.a2 / q.b0;
    out.a1 = a1; out.a2 = a2;
    return true;
}

/** Product of two first-order sections as one biquad. */
inline Biquad mergeFirstOrder (const Biquad& p, const Biquad& q) noexcept
{
    Biquad m;
    m.b0 = p.b0 * q.b0;
    m.b1 = p.b0 * q.b1 + p.b1 * q.b0;
    m.b2 = p.b1 * q.b1;
    m.a1 = p.a1 + q.a1;
    m.a2 = p.a1 * q.a1;
    return m;
}

/** Matching frequency in rad/sample, kept strictly inside (0, pi). */
inline double matchW (double fm, double fs, double wMax) noexcept
{
    return std::min (wMax, std::max (1.0e-9, kTwoPi * fm / fs));
}

/** One-pole matched section (Vicanek 2019, "Matched One-Pole Digital Shelving Filters"). A first-order
    digital magnitude is a Moebius function of s = sin^2 (w/2):
        |H|^2 = (B0 (1 - s) + B1 s) / (A0 (1 - s) + A1 s),   A0 = (1 + a1)^2, A1 = (1 - a1)^2,
    so DC (h0), Nyquist (hN) and a third point (hm at wm) fix it completely:
        rho^2 = A1 / A0 = c (hm^2 - h0^2) / (s (hN^2 - hm^2)),  a1 = (1 - rho) / (1 + rho),
        b0 = (h0 + hN rho) / (1 + rho),  b1 = (h0 - hN rho) / (1 + rho).
    The analog |H|^2 = (n0^2 + n1^2 x^2) / (d0^2 + d1^2 x^2) (x = f / a.f) is a Moebius function of x^2, and
    the ratio above does not depend on its numerator: it is a cross-ratio of the three points and the pole,
        (hm^2 - h0^2) / (hN^2 - hm^2) = xm^2 (d0^2 + d1^2 xN^2) / (d0^2 (xN^2 - xm^2)),
    which is used here. So the digital pole is a function of the analog pole alone: continuous through 0 dB (a
    shelf whose gain passes 0 dB keeps its pole while its zero crosses it; at 0 dB the section is b = a, exactly
    flat) and free of the cancellation in hm^2 - h0^2 for small gains. */
inline Biquad matchFirstOrder (const ASection& a, double fs) noexcept
{
    const double h0 = a.mag (0.0), hN = a.mag (0.5 * fs);
    Biquad q;
    const double wm = matchW (a.fm, fs, 0.5 * kPi);
    const double xm = fs * wm / (kTwoPi * a.f), xN = 0.5 * fs / a.f;
    const double sh = std::sin (0.5 * wm), ch = std::cos (0.5 * wm);
    const double R = ch * ch * xm * xm * (a.d0 * a.d0 + a.d1 * a.d1 * xN * xN) / (sh * sh * a.d0 * a.d0 * (xN - xm) * (xN + xm));
    if (R > 0.0 && std::isfinite (R))
    {
        const double rho = std::sqrt (R);
        q.a1 = (1.0 - rho) / (1.0 + rho);
        q.b0 = (h0 + hN * rho) / (1.0 + rho);
        q.b1 = (h0 - hN * rho) / (1.0 + rho);
        if (stableWithMargin (q.a1, 0.0) && std::isfinite (q.b0) && std::isfinite (q.b1)) return q;
    }
    const DPoles p = impulseInvariantPoles (a.d0, a.d1, 0.0, a.f, fs);
    q = Biquad {};
    q.a1 = p.a1;
    const double sum = h0 * p.om1, diff = hN * (1.0 + p.z1);   // b0 + b1, b0 - b1
    q.b0 = 0.5 * (sum + diff);
    q.b1 = 0.5 * (sum - diff);
    return q;
}

/** Natural frequency (in units of the section's f) and Q of a quadratic c0 + c1 u + c2 u^2. */
inline double naturalFreq (double c0, double c2) noexcept { return std::sqrt (c0 / c2); }
inline double quadQ (double c0, double c1, double c2) noexcept { return c1 > 0.0 ? std::sqrt (c0 * c2) / c1 : 1.0e300; }

/** Matched design of a second-order section with poles from d (direct orientation). */
inline Biquad matchDirect (const ASection& a, double fs, double wMax) noexcept
{
    const DPoles p = impulseInvariantPoles (a.d0, a.d1, a.d2, a.f, fs, a.orient != 0);
    const double wm = matchW (a.fm, fs, wMax);
    const double h0 = a.mag (0.0), hN = a.mag (0.5 * fs), hm = a.mag (fs * wm / kTwoPi);

    if (same (a.n0, 0.0) && same (a.n1, 0.0))
    {
        // high pass (double zero at s = 0): keep the double zero at z = 1, so the stop band falls at exactly
        // 12 dB/oct down to DC; the remaining gain matches the third point (the corner).
        const double sh = std::sin (0.5 * wm);
        const double g = hm * std::sqrt (p.mag2 (wm)) / (4.0 * sh * sh);
        Biquad q; q.b0 = g; q.b1 = -2.0 * g; q.b2 = g; q.a1 = p.a1; q.a2 = p.a2;
        return q;
    }
    if (same (a.n1, 0.0) && a.n0 > 0.0 && a.n2 > 0.0)
    {
        // notch (zeros on the jw axis): zeros exactly on the unit circle at the analog zero frequency, the gain
        // matches DC.
        const double wz = std::min (0.999 * kPi, kTwoPi * a.f * naturalFreq (a.n0, a.n2) / fs);
        const double sz = std::sin (0.5 * wz);
        const double g = h0 * std::sqrt (p.mag2 (0.0)) / (4.0 * sz * sz);
        Biquad q; q.b0 = g; q.b1 = -2.0 * g * std::cos (wz); q.b2 = g; q.a1 = p.a1; q.a2 = p.a2;
        return q;
    }
    // The third point is at most fs/4: a section close to Nyquist matched there would have DC and two nearly
    // coincident points near Nyquist, nothing in between, and the numerator could bulge by several dB in the
    // middle of the band (a 96 dB/oct high cut at 0.49 fs: +7 dB per section, +52 dB in all). Matched at fs/4
    // a section stays at or below its analog magnitude there; refinement (at rest) fits the rest.
    const double wc = std::min (wm, 0.5 * kPi);
    return matchedNumerator (p, h0, hN, wc < wm ? a.mag (fs * wc / kTwoPi) : hm, wc);
}

/** The inverse section (numerator and denominator swapped). */
inline ASection inverseSection (const ASection& a) noexcept
{
    ASection i = a;
    i.n0 = a.d0; i.n1 = a.d1; i.n2 = a.d2;
    i.d0 = a.n0; i.d1 = a.n1; i.d2 = a.n2;
    return i;
}

/** A second-order section in the better orientation. When both numerator and denominator are full quadratics
    (bell, shelf), the roots that make the better impulse-invariant poles are the sharper ones (higher Q), or at
    equal Q the lower ones: if those are the zeros, design 1 / H and invert it. Poles whose damped frequency
    would alias (above ~Nyquist) are never chosen. A section can also fix its orientation (ASection::orient).
    For the sections built here the choice only changes where the section is the identity (a bell or shelf pair
    at 0 dB), so the realisation stays continuous in the parameters.
    An identity section (numerator = denominator) is realised as b = a with the impulse-invariant poles: exactly
    flat, and the limit of the matched design as the section approaches the identity (continuous through 0 dB). */
inline Biquad matchSecondOrder (const ASection& a, double fs, bool& inverted) noexcept
{
    const double wMax = 0.995 * kPi;
    inverted = false;
    if (same (a.n0, a.d0) && same (a.n1, a.d1) && same (a.n2, a.d2))
    {
        // (with the same pole map as the oriented design it is the limit of, soft cap included)
        const DPoles p = impulseInvariantPoles (a.d0, a.d1, a.d2, a.f, fs, a.orient != 0);
        Biquad q;
        q.b1 = q.a1 = p.a1;
        q.b2 = q.a2 = p.a2;
        return q;
    }
    if (a.orient != 0)
    {
        Biquad inv;
        if (a.orient < 0 && invert (matchDirect (inverseSection (a), fs, wMax), inv)) { inverted = true; return inv; }
        return matchDirect (a, fs, wMax);
    }
    const bool fullQuadratics = a.n0 > 0.0 && a.n1 > 0.0 && a.n2 > 0.0 && a.d0 > 0.0 && a.d1 > 0.0 && a.d2 > 0.0;
    if (fullQuadratics)
    {
        const double qp = quadQ (a.d0, a.d1, a.d2), qz = quadQ (a.n0, a.n1, a.n2);
        const double wp = kTwoPi * a.f * naturalFreq (a.d0, a.d2) / fs, wz = kTwoPi * a.f * naturalFreq (a.n0, a.n2) / fs;
        const bool zerosSharper = qz > qp * (1.0 + 1.0e-9);
        const bool sameQ = std::abs (qz - qp) <= 1.0e-9 * qp;
        // damped frequency of the candidate poles (a real pair cannot alias)
        auto damped = [] (double w, double q) { return q > 0.5 ? w * std::sqrt (1.0 - 0.25 / (q * q)) : 0.0; };
        const bool zerosOk = damped (wz, qz) < 0.98 * kPi, polesOk = damped (wp, qp) < 0.98 * kPi;
        const bool preferInverse = zerosOk && (! polesOk || zerosSharper || (sameQ && wz < wp));
        if (preferInverse)
        {
            Biquad inv;
            if (invert (matchDirect (inverseSection (a), fs, wMax), inv)) { inverted = true; return inv; }
        }
    }
    return matchDirect (a, fs, wMax);
}

// ------------------------------------------------------------------------------------------------------------
// Refinement. A biquad has five degrees of freedom; the matched design spends two on the impulse-invariant
// poles and three on exact points. That is near-perfect while a section lives well below Nyquist, but a broad
// section (low Q, roots spread over many octaves) or one close to Nyquist leaves errors of up to several dB
// between the matched points, because |H_a|^2 is rational in w^2 while |H_d|^2 is rational in sin^2 (w/2).
// Even the best single biquad cannot follow such a section to 0.1 dB (measured by brute-force optimisation:
// 0.07 .. 0.17 dB for a Q 0.1 bell at 1 kHz or a Q 1.7 bell at 13 kHz, fs 44.1 kHz). So every band of the
// zero-latency filter (below 16 sections) ends with one correction biquad, and where the matched cascade
// misses the analog magnitude by more than kGoodEnough of the tolerance, the correction and the worst sections
// are refitted jointly to the analog magnitude:
//   - groups: up to kJointSlots groups of identical slots (a high-order notch is many copies of one section;
//     one more group where 16 sections leave no room for the correction) are refitted, each as one model
//     raised to the group's size; a large group is split in thirds so the copies can spread (a
//     symmetry-breaking perturbation starts them apart);
//   - objective: the worst (minimax, not least-squares) log-magnitude error at probe frequencies weighted by
//     the spec's tolerance, by Lawson's iteratively reweighted least squares (C. L. Lawson, 1961) around a
//     Levenberg-Marquardt inner solver, started from the matched design;
//   - DC and Nyquist are probes like any other (DC to the spec's tolerance, Nyquist to ~1 dB): the fitted
//     gains there are free, which is what lets a section near Nyquist be fitted at all;
//   - every candidate is verified on a denser set of check points (1/6 octave below fs/8, octaves down to
//     0.1 Hz, fs/256 steps above fs/8, the fitted roots' own frequencies); missed maxima become probes and the
//     fit is repeated (an exchange step, at most kFitRounds rounds), and a fit is kept only if it beats the
//     matched cascade on the check points; a fit stuck in a local minimum is restarted from perturbed starts
//     (deterministic) and the best result kept;
//   - every root of a fitted section keeps at least half the distance from the unit circle of the band's
//     sharpest analog root (a resonance parked between probes would be invisible to them), and a fitted real
//     pole stays below z = exp (-2 pi 4 Hz / fs) unless the prototype has a lower one (no near-integrators,
//     no infrasonic bumps);
//   - the work is bounded (kRefineWork, an operation count charged per model evaluation), so the worst case
//     per call stays within a few milliseconds; a fit that misses the tolerance or only just meets it
//     (kRestartAbove) is restarted, and no single fit may use more than kFitShare of the budget.
// The design is deterministic (bounded iteration and operation counts, no randomness, no clocks) and
// allocation-free. Below ~fs/16 the matched design is already exact to a few thousandths of a dB and nothing
// is fitted (the correction is the identity).
//
// Parameterisation (cancellation-free, stability built in). With c = cos^2 (w/2), s = sin^2 (w/2):
//     |A|^2 = (c x1 - s x2)^2 + 4 c s u^2,  x1 = A(1), x2 = A(-1), u = 1 - a2 = 2 - (x1 + x2) / 2
//     |B|^2 = (c y1 - s y2)^2 + 4 c s v^2,  y1 = B(1), y2 = B(-1), v = b0 - b2
// (the identity behind the closed form of the matched numerator). The biquad is stable iff x1 > 0, x2 > 0,
// u > 0, and the numerator is minimum phase iff y1, y2, v >= 0. With y1 = h0 x1, y2 = hN x2 the free
// parameters are ln x1, ln x2, ln v, ln h0, ln hN, so positivity cannot be lost. Structural zeros are kept: a
// high pass keeps its double zero at DC (y1 = 0, v = 0), a band pass its zero at DC (y1 = 0), a notch its
// zeros on the unit circle. A section designed in the inverse orientation is fitted as its inverse, so its
// sharper roots keep two free parameters. Only one model of a fit carries a free overall gain.

constexpr int kMaxProbes = 128;

enum class NumKind { general, dcZero, dcDoubleZero, unitCircle };

/** |H|^2 of a biquad in the (x, y, u, v) form, evaluated at (c, s) without trigonometry. */
struct MagForm
{
    double x1 = 1.0, x2 = 1.0, u = 1.0, y1 = 1.0, y2 = 1.0, v = 1.0;

    MagForm() noexcept = default;
    explicit MagForm (const Biquad& q) noexcept
        : x1 (1.0 + q.a1 + q.a2), x2 (1.0 - q.a1 + q.a2), u (1.0 - q.a2),
          y1 (q.b0 + q.b1 + q.b2), y2 (q.b0 - q.b1 + q.b2), v (q.b0 - q.b2) {}

    double mag2 (double c, double s) const noexcept
    {
        const double en = c * y1 - s * y2, ed = c * x1 - s * x2, cs4 = 4.0 * c * s;
        return (en * en + cs4 * v * v) / (ed * ed + cs4 * u * u);
    }
};

/** Probe frequencies with c = cos^2 (pi f / fs), s = sin^2 (pi f / fs), the target ln |H|^2 and the weight
    1 / tolerance^2 relative to the spec (0.1 dB up to 0.4 fs, 0.5 dB up to 0.48 fs, a little margin). */
struct Probes
{
    int n = 0;
    std::array<double, kMaxProbes> f {}, c {}, s {}, lnT {}, w {};

    static double weight (double hz, double fs) noexcept { return hz <= 0.405 * fs ? 1.0 : (hz <= 0.485 * fs ? 0.04 : 0.01); }

    static bool inRange (double hz, double fs) noexcept { return hz > 0.0 && hz < 0.4995 * fs; }

    void addPoint (double hz, double cc, double ss, double weightValue) noexcept
    {
        if (n >= kMaxProbes) return;
        f[(size_t) n] = hz; c[(size_t) n] = cc; s[(size_t) n] = ss; lnT[(size_t) n] = 0.0; w[(size_t) n] = weightValue;
        ++n;
    }

    void add (double hz, double cc, double ss, double fs) noexcept
    {
        if (inRange (hz, fs)) addPoint (hz, cc, ss, weight (hz, fs));
    }

    /** DC (to the spec's tolerance) and Nyquist (to 1 dB): the fitted sections' gains there are free. */
    void edges (double fs) noexcept
    {
        addPoint (0.0, 1.0, 0.0, 1.0);
        addPoint (0.5 * fs, 0.0, 1.0, 0.01);
    }

    void add (double hz, double fs) noexcept
    {
        const double sh = std::sin (kPi * hz / fs), ch = std::cos (kPi * hz / fs);
        add (hz, ch * ch, sh * sh, fs);
    }

    /** fs/64 steps from fs/8 to Nyquist (where a matched design's error lives), 1/3-octave steps below fs/8
        down to a quarter of the band's lowest section frequency fBand, then octave steps down to fLow. */
    void grid (double fBand, double fLow, double fs) noexcept
    {
        for (int k = 8; k < 32; ++k) add ((k + 0.5) * fs / 64.0, fs);
        double hz = 0.125 * fs * 0.7937005259840998;   // 2^(-1/3)
        for (; hz >= 0.25 * fBand && n < kMaxProbes; hz *= 0.7937005259840998) add (hz, fs);
        for (; hz >= fLow && n < kMaxProbes; hz *= 0.5) add (hz, fs);
    }

    /** Dense points around a resonance at fr of quality q (its peak or dip must not be traded away). */
    void resonance (double fr, double q, double fs) noexcept
    {
        if (! (q > 0.7) || ! inRange (fr, fs)) return;
        for (int k = -4; k <= 4; ++k) add (fr * (1.0 + 0.3 * k / q), fs);
    }
};

/** Resonant root pairs of an analog section: calls fn (frequency Hz, Q) for its poles and zeros. */
template <typename Fn> inline void sectionResonances (const ASection& a, Fn&& fn) noexcept
{
    if (a.d2 > 0.0 && a.d0 > 0.0) fn (a.f * naturalFreq (a.d0, a.d2), quadQ (a.d0, a.d1, a.d2));
    if (a.n2 > 0.0 && a.n0 > 0.0) fn (a.f * naturalFreq (a.n0, a.n2), quadQ (a.n0, a.n1, a.n2));
}

/** One digital section in the (x, y, u, v) form, with its numerator structure (kept) and its DC / Nyquist
    gains h0, hN (free unless the structure fixes them). Free parameters are logarithms. */
struct RefineModel
{
    NumKind kind = NumKind::general;
    double h0 = 1.0, hN = 1.0, czOverSz = 0.0;
    double x1 = 1.0, x2 = 1.0, v = 1.0;
    bool inverted = false;   // the parameters describe 1 / H (a section designed in the inverse orientation)
    double uMin = 0.0;       // the sharpest roots allowed (see sharpness())
    double poleMin = 0.0;    // the nearest a real pole may come to z = 1 (see realPoleDistance())
    int power = 1;           // the model stands for this many identical sections
    bool fixedScale = false; // another model of the fit carries the overall gain (one gain is redundant)

    // free log-parameters, in this order: x1, x2, then v, h0, hN where the numerator structure has them
    bool hasV() const noexcept  { return kind == NumKind::general || kind == NumKind::dcZero; }
    bool hasH0() const noexcept { return kind == NumKind::general || (kind == NumKind::unitCircle && ! fixedScale); }
    bool hasHN() const noexcept { return kind != NumKind::unitCircle && ! fixedScale; }
    int numParams() const noexcept { return 2 + (hasV() ? 1 : 0) + (hasH0() ? 1 : 0) + (hasHN() ? 1 : 0); }

    double u() const noexcept { return 2.0 - 0.5 * (x1 + x2); }

    /** 1 - r^2 of the sharper root pair (r^2 = a2 for the poles, b2 / b0 for free zeros): the distance from the
        unit circle. Bounding it from below keeps a fit from parking a resonance between probe frequencies
        (as u -> 0 a peak becomes arbitrarily narrow, so no probe set can see it). */
    double sharpness() const noexcept
    {
        double y1 = 0, y2 = 0, vv = 0;
        numerator (y1, y2, vv);
        double m = u();
        if (hasV())
        {
            const double b0 = 0.25 * (y1 + y2) + 0.5 * vv;   // 1 - b2 / b0 = v / b0
            m = std::min (m, b0 > 0.0 ? vv / b0 : 0.0);
        }
        return m;
    }

    /** 1 - r^2 of the larger of the realised biquad's two real poles (1 for a complex pair, which sharpness()
        bounds; for an inverted model the poles are the model's zeros). The product bound of sharpness() lets
        one real pole approach z = 1 while the other moves inwards; a pole there is a near-integrator, fragile
        in any filter structure, so it is bounded separately (poleMin). */
    double realPoleDistance() const noexcept
    {
        double c1 = 0.5 * (x1 - x2), c2 = 1.0 - u();   // z^2 + c1 z + c2
        if (inverted)
        {
            double y1 = 0, y2 = 0, vv = 0;
            numerator (y1, y2, vv);
            const double b0 = 0.25 * (y1 + y2) + 0.5 * vv;
            if (! (b0 > 0.0)) return 0.0;
            c1 = 0.5 * (y1 - y2) / b0;
            c2 = (0.25 * (y1 + y2) - 0.5 * vv) / b0;
        }
        const double disc = c1 * c1 - 4.0 * c2;
        if (disc < 0.0) return 1.0;
        const double big = 0.5 * (std::abs (c1) + std::sqrt (disc));
        return 1.0 - big * big;
    }

    bool valid() const noexcept
    {
        return x1 > 0.0 && x2 > 0.0 && u() > 1.0e-9 && std::isfinite (x1 + x2 + v + h0 + hN)
            && (inverted ? v > 1.0e-9 : v >= 0.0) && (uMin <= 0.0 || sharpness() >= uMin)
            && (poleMin <= 0.0 || realPoleDistance() >= poleMin);
    }

    void numerator (double& y1, double& y2, double& vv) const noexcept
    {
        switch (kind)
        {
            case NumKind::general:      y1 = h0 * x1; y2 = hN * x2; vv = v; break;
            case NumKind::dcZero:       y1 = 0.0; y2 = hN * x2; vv = v; break;
            case NumKind::dcDoubleZero: y1 = 0.0; y2 = hN * x2; vv = 0.0; break;
            case NumKind::unitCircle:   y1 = h0 * x1; y2 = y1 * czOverSz; vv = 0.0; break;
        }
    }

    /** The biquad (flagged unusable if an inverted model's numerator is not strictly minimum phase). */
    Biquad biquad() const noexcept
    {
        double y1 = 0, y2 = 0, vv = 0;
        numerator (y1, y2, vv);
        Biquad q;
        const double half = 0.5 * (y1 + y2);
        q.b0 = 0.5 * (half + vv);
        q.b1 = 0.5 * (y1 - y2);
        q.b2 = 0.5 * (half - vv);
        q.a1 = 0.5 * (x1 - x2);
        q.a2 = 0.5 * (x1 + x2) - 1.0;
        if (! inverted) return q;
        Biquad h;
        if (! invert (q, h)) { h.a1 = 3.0; h.a2 = 3.0; }
        return h;
    }

    /** The model of an existing biquad. An inverted model describes 1 / q (q's denominator is stable, so the
        inverse exists). */
    static RefineModel of (const Biquad& q0, NumKind k, double czOverSz, bool inverse) noexcept
    {
        Biquad q = q0;
        if (inverse && ! (q0.b0 > 0.0 && invert (q0, q))) { q = q0; inverse = false; }
        RefineModel m;
        m.kind = inverse ? NumKind::general : k;
        m.inverted = inverse;
        m.czOverSz = czOverSz;
        m.x1 = 1.0 + q.a1 + q.a2;
        m.x2 = 1.0 - q.a1 + q.a2;
        m.h0 = std::max (std::abs (q.b0 + q.b1 + q.b2) / m.x1, 1.0e-12);
        m.hN = std::max (std::abs (q.b0 - q.b1 + q.b2) / m.x2, 1.0e-12);
        m.v = std::max (q.b0 - q.b2, 1.0e-9 * (std::abs (q.b0) + std::abs (q.b2)));
        return m;
    }

    /** |H|^2 = N / D at (c, s) (as N / D, or D / N when inverted), raised to the model's power, and, if
        grad != nullptr, the derivatives of its logarithm by the log-parameters. */
    bool mag2 (double c, double s, double& value, double* grad) const noexcept
    {
        double y1 = 0, y2 = 0, vv = 0;
        numerator (y1, y2, vv);
        const double uu = u(), cs4 = 4.0 * c * s;
        const double en = c * y1 - s * y2, ed = c * x1 - s * x2;
        const double N = en * en + cs4 * vv * vv, D = ed * ed + cs4 * uu * uu;
        if (! (N > 0.0) || ! (D > 0.0)) return false;
        value = inverted ? D / N : N / D;
        const double base = value;
        for (int i = 1; i < power; ++i) value *= base;
        if (grad != nullptr)
        {
            const double sign = (inverted ? -1.0 : 1.0) * power;
            // dN/dx1, dN/dx2, dN/dv, dN/dh0, dN/dhN
            double n1 = 0.0, n2 = 0.0, nv = 2.0 * cs4 * vv, nh0 = 0.0, nhN = -2.0 * en * s * x2;
            switch (kind)
            {
                case NumKind::general:      n1 = 2.0 * en * c * h0; n2 = -2.0 * en * s * hN; nh0 = 2.0 * en * c * x1; break;
                case NumKind::dcZero:       n2 = -2.0 * en * s * hN; break;
                case NumKind::dcDoubleZero: n2 = -2.0 * en * s * hN; nv = 0.0; break;
                case NumKind::unitCircle:   n1 = 2.0 * N / x1; nv = 0.0; nh0 = 2.0 * N / h0; nhN = 0.0; break;
            }
            const double d1 = 2.0 * c * ed - cs4 * uu, d2 = -2.0 * s * ed - cs4 * uu;   // dD/dx1, dD/dx2
            int i = 0;
            grad[i++] = sign * x1 * (n1 / N - d1 / D);
            grad[i++] = sign * x2 * (n2 / N - d2 / D);
            if (hasV())  grad[i++] = sign * vv * nv / N;
            if (hasH0()) grad[i++] = sign * h0 * nh0 / N;
            if (hasHN()) grad[i++] = sign * hN * nhN / N;
        }
        return true;
    }

    void step (const double* d) noexcept
    {
        auto factor = [] (double x) { return std::exp (std::min (2.0, std::max (-2.0, x))); };
        int i = 0;
        x1 *= factor (d[i++]);
        x2 *= factor (d[i++]);
        if (hasV())  v *= factor (d[i++]);
        if (hasH0()) h0 *= factor (d[i++]);
        if (hasHN()) hN *= factor (d[i++]);
    }
};

constexpr int kJointSlots = 3, kMaxFitModels = kJointSlots + 1, kMaxParams = 5 * kMaxFitModels;

/** Normalised error: 1 is the spec's tolerance (0.1 dB up to 0.4 fs, 0.5 dB up to 0.48 fs). */
inline double normalisedError (double worstLn) noexcept { return worstLn * (10.0 / 2.302585092994046) / 0.1; }
inline double lnFromNormalised (double e) noexcept { return e * 0.1 * 2.302585092994046 / 10.0; }

/** A band whose worst probe error is below this fraction of the tolerance is left as designed. */
constexpr double kGoodEnough = 0.2;
/** A fit stops once its worst probe error is below this fraction of the tolerance. */
constexpr double kFitTarget = 0.25;

/** Weighted squared log error of the product of the models against the probe targets, with the probe weights
    multiplied by `lawson` (nullptr: by 1); optionally residuals r, Jacobian J (by every model's log-parameters,
    concatenated) and the worst tolerance-normalised error sqrt (w) |ln error| (without the Lawson factors).
    Returns -1 if a model is outside its valid region. One logarithm per probe. */
inline double evaluateModels (const Probes& p, const double* lawson, const RefineModel* m, int count, double* r,
                              double (*J)[kMaxParams], double* worstOut) noexcept
{
    for (int k = 0; k < count; ++k) if (! m[k].valid()) return -1.0;
    double cost = 0.0, worst = 0.0;
    for (int i = 0; i < p.n; ++i)
    {
        const double c = p.c[(size_t) i], s = p.s[(size_t) i];
        const double w = p.w[(size_t) i] * (lawson != nullptr ? lawson[i] : 1.0), sw = std::sqrt (w);
        double prod = 1.0;
        int col = 0;
        for (int k = 0; k < count; ++k)
        {
            double value = 0.0, grad[5] {};
            if (! m[k].mag2 (c, s, value, J != nullptr ? grad : nullptr)) return -1.0;
            prod *= value;
            if (J != nullptr) for (int g = 0; g < m[k].numParams(); ++g) J[i][col + g] = sw * grad[g];
            col += m[k].numParams();
        }
        const double e = std::log (prod) - p.lnT[(size_t) i];
        cost += w * e * e;
        worst = std::max (worst, std::sqrt (p.w[(size_t) i]) * std::abs (e));
        if (r != nullptr) r[i] = sw * e;
    }
    if (worstOut != nullptr) *worstOut = worst;
    return cost;
}

/** Solves the symmetric positive definite k x k system M x = b (k <= kMaxParams) by Cholesky decomposition;
    false if M is not numerically positive definite. */
inline bool solveSmall (int k, double (*M)[kMaxParams], double* b) noexcept
{
    for (int j = 0; j < k; ++j)
    {
        double d = M[j][j];
        for (int i = 0; i < j; ++i) d -= M[j][i] * M[j][i];
        if (! (d > 1.0e-300)) return false;
        const double l = std::sqrt (d);
        M[j][j] = l;
        for (int r = j + 1; r < k; ++r)
        {
            double acc = M[r][j];
            for (int i = 0; i < j; ++i) acc -= M[r][i] * M[j][i];
            M[r][j] = acc / l;
        }
    }
    for (int r = 0; r < k; ++r)   // L y = b
    {
        double acc = b[r];
        for (int i = 0; i < r; ++i) acc -= M[r][i] * b[i];
        b[r] = acc / M[r][r];
    }
    for (int r = k - 1; r >= 0; --r)   // L^T x = y
    {
        double acc = b[r];
        for (int i = r + 1; i < k; ++i) acc -= M[i][r] * b[i];
        b[r] = acc / M[r][r];
    }
    for (int i = 0; i < k; ++i) if (! std::isfinite (b[i])) return false;
    return true;
}

/** Fits the product of `count` models to the probes, minimising the worst (not the mean) error: Lawson's
    iteratively reweighted least squares (C. L. Lawson, 1961; each pass multiplies every probe's weight by its
    current error, which drives the least-squares solution towards the minimax one), each pass solved by
    Levenberg-Marquardt over the log-parameters. Stops early once the worst error is below kFitTarget of the
    tolerance. The models are replaced by the iterate with the lowest worst (weighted) error, if it beats the
    start. */
constexpr int kLawsonPasses = 30, kIterationsPerPass = 20;

/** Work budget of one refinement, in nanoseconds of a reference machine (any modern x86-64 at -O2). Every
    evaluation of the models is charged its measured cost: about 1 us of fixed work (the parameter step, the
    validity checks, the damped normal-equation solve) plus, per probe, k^2 / 2 for the normal equations
    (k parameters) and about 1.2 for each model raised to a group power. The budget bounds the worst case per
    call to a few milliseconds (unbounded, a few steep notches and band passes took ~5 ms), while a band with
    few parameters (a bell: 10) gets correspondingly more iterations; the typical band converges long before.
    Charging an operation count, not measured time, keeps the result deterministic. */
constexpr double kRefineWork = 2.0e6, kFitShare = 0.4;

inline void fitModels (const Probes& p, RefineModel* m, int count, double& budget) noexcept
{
    int k = 0, powered = 0;
    for (int i = 0; i < count; ++i) { k += m[i].numParams(); powered += m[i].power > 1 ? 1 : 0; }
    const double cost = 1000.0 + p.n * (0.5 * k * k + 1.2 * powered);   // charged per evaluation (see kRefineWork)
    double r[kMaxProbes], J[kMaxProbes][kMaxParams], lawson[kMaxProbes];
    for (int i = 0; i < p.n; ++i) lawson[i] = 1.0;
    RefineModel cur[kMaxFitModels];
    for (int i = 0; i < count; ++i) cur[i] = m[i];
    double startWorst = 0.0;
    if (budget <= 0.0 || evaluateModels (p, nullptr, cur, count, nullptr, nullptr, &startWorst) < 0.0) return;
    budget -= cost;
    double bestWorst = startWorst;
    for (int pass = 0; pass < kLawsonPasses && normalisedError (bestWorst) > kFitTarget && budget > 0.0; ++pass)
    {
        double worst = 0.0, lambda = 1.0e-3;
        double sumSq = evaluateModels (p, lawson, cur, count, r, J, &worst);
        budget -= cost;
        if (sumSq < 0.0) return;
        for (int it = 0; it < kIterationsPerPass && normalisedError (worst) > kFitTarget && budget > 0.0; ++it)
        {
            double M[kMaxParams][kMaxParams] {}, g[kMaxParams] {};
            for (int i = 0; i < p.n; ++i)
                for (int j1 = 0; j1 < k; ++j1)
                {
                    g[j1] -= J[i][j1] * r[i];
                    for (int j2 = j1; j2 < k; ++j2) M[j1][j2] += J[i][j1] * J[i][j2];
                }
            for (int j1 = 0; j1 < k; ++j1) for (int j2 = 0; j2 < j1; ++j2) M[j1][j2] = M[j2][j1];
            bool improved = false, converged = false;
            for (int tries = 0; tries < 6 && ! improved && budget > 0.0; ++tries)
            {
                double A[kMaxParams][kMaxParams], d[kMaxParams];
                for (int i = 0; i < k; ++i)
                {
                    d[i] = g[i];
                    for (int j = 0; j < k; ++j) A[i][j] = M[i][j] + (i == j ? lambda * (M[i][i] + 1.0e-12) : 0.0);
                }
                if (! solveSmall (k, A, d)) { lambda *= 10.0; continue; }
                RefineModel t[kMaxFitModels];
                int col = 0;
                for (int i = 0; i < count; ++i) { t[i] = cur[i]; t[i].step (d + col); col += cur[i].numParams(); }
                double tWorst = 0.0;
                const double c2 = evaluateModels (p, lawson, t, count, r, J, &tWorst);
                budget -= cost;
                if (c2 >= 0.0 && c2 < sumSq)
                {
                    for (int i = 0; i < count; ++i) cur[i] = t[i];
                    converged = c2 > (1.0 - 1.0e-4) * sumSq;
                    sumSq = c2;
                    worst = tWorst;
                    lambda = std::max (1.0e-9, lambda * 0.3);
                    improved = true;
                }
                else lambda *= 8.0;
            }
            if (! improved)
            {
                evaluateModels (p, lawson, cur, count, r, J, nullptr);   // restore residuals and Jacobian
                budget -= cost;
                break;
            }
            if (worst < bestWorst)
            {
                bestWorst = worst;
                for (int i = 0; i < count; ++i) m[i] = cur[i];
            }
            if (converged) break;
        }
        // Lawson update: l_i <- l_i |e_i|, renormalised to mean 1 (r_i = sqrt (l_i w_i) e_i). The factor is the
        // unweighted error, the tolerance weights w_i stay fixed factors of the least-squares weights (measured:
        // this converges better here than multiplying by the weighted error sqrt (w_i) |e_i|)
        double sum = 0.0;
        for (int i = 0; i < p.n; ++i) { lawson[i] *= std::abs (r[i]) / std::sqrt (lawson[i] * p.w[(size_t) i]); sum += lawson[i]; }
        if (! (sum > 0.0) || ! std::isfinite (sum)) break;
        for (int i = 0; i < p.n; ++i) lawson[i] = std::max (1.0e-6, lawson[i] * p.n / sum);
    }
}

inline bool usable (const Biquad& q) noexcept
{
    return std::isfinite (q.b0) && std::isfinite (q.b1) && std::isfinite (q.b2) && stableWithMargin (q.a1, q.a2);
}

/** Numerator structure of the digital section realising an analog section (kept by every refinement). */
inline NumKind numeratorKind (const ASection& a, double fs, double& czOverSz) noexcept
{
    czOverSz = 0.0;
    if (a.order() == 2)
    {
        if (same (a.n0, 0.0) && same (a.n1, 0.0)) return NumKind::dcDoubleZero;
        if (same (a.n0, 0.0)) return NumKind::dcZero;
        if (same (a.n1, 0.0) && a.n2 > 0.0)
        {
            const double wz = std::min (0.999 * kPi, kTwoPi * a.f * naturalFreq (a.n0, a.n2) / fs);
            const double sz = std::sin (0.5 * wz), cz = std::cos (0.5 * wz);
            czOverSz = (cz * cz) / (sz * sz);
            return NumKind::unitCircle;
        }
    }
    else if (a.order() == 1 && same (a.n0, 0.0)) return NumKind::dcZero;
    return NumKind::general;
}

inline Biquad matchSection (const ASection& a, double fs, bool& inverted) noexcept
{
    inverted = false;
    switch (a.order())
    {
        case 0:  { Biquad q; q.b0 = a.n0 / a.d0; return q; }
        case 1:  return matchFirstOrder (a, fs);
        default: return matchSecondOrder (a, fs, inverted);
    }
}

/** Book-keeping of a realised cascade: which analog sections each digital slot carries and how it was built. */
struct SlotMap
{
    std::array<int, kMaxSections> firstAnalog {}, secondAnalog {};   // second = -1 unless two first-order merged
    std::array<NumKind, kMaxSections> kind {};
    std::array<double, kMaxSections> czOverSz {};
    std::array<bool, kMaxSections> inverted {};
};

/** Frequencies of a biquad's complex pole and zero pairs and their half-widths (Hz): a fitted section's
    peak or dip sits there, possibly between probes. */
template <typename Fn> inline void digitalRootFrequencies (const Biquad& q, double fs, Fn&& fn) noexcept
{
    auto pair = [&] (double c1, double c2)   // roots of z^2 + c1 z + c2
    {
        if (! (c2 > 0.0) || ! (c1 * c1 < 4.0 * c2)) return;
        const double r = std::sqrt (c2), theta = std::acos (std::max (-1.0, std::min (1.0, -c1 / (2.0 * r))));
        fn (theta * fs / kTwoPi, std::abs (1.0 - r) * fs / kTwoPi);
    };
    pair (q.a1, q.a2);
    if (! same (q.b0, 0.0)) pair (q.b1 / q.b0, q.b2 / q.b0);
}

/** The band's sharpest analog root as 1 - r^2 of its impulse-invariant image: for a quadratic c0 + c1 u + c2 u^2
    (complex or real roots) r1 r2 = exp (-k c1 / c2), k = 2 pi f / fs; for a first-order root r = exp (-k c0 / c1).
    Structural roots on the j-axis (notch, high pass) are not counted: their digital images are fixed. */
inline double sharpestRoot (const ACascade& a, double fs) noexcept
{
    double m = 1.0;
    for (int i = 0; i < a.n; ++i)
    {
        const ASection& s = a.s[(size_t) i];
        const double k = kTwoPi * s.f / fs;
        auto quadratic = [&] (double c1, double c2) { if (c1 > 0.0 && c2 > 0.0) m = std::min (m, -std::expm1 (-k * c1 / c2)); };
        auto linear = [&] (double c0, double c1) { if (c0 > 0.0 && c1 > 0.0) m = std::min (m, -std::expm1 (-k * c0 / c1)); };
        if (s.order() == 2) { quadratic (s.n1, s.n2); quadratic (s.d1, s.d2); }
        else                { linear (s.n0, s.n1); linear (s.d0, s.d1); }
    }
    return m;
}

/** Check points of a band, denser than the probes: the probes themselves, 1/6-octave steps below fs/8 (octave
    steps below the probes, down to 0.1 Hz), fs/256 steps above, and for each candidate fit the root frequencies
    of its fitted sections. Each point keeps the
    analog log-magnitude (floored at -60 dB: deeper differences are inaudible) and the log-magnitude of the
    slots that are not refitted. */
struct CheckPoints
{
    static constexpr int kMax = 352, kRootReserve = 32;
    static constexpr double kFloor = 1.0e-6;
    int n = 0;
    std::array<double, kMax> f {}, c {}, s {}, w {}, lnA {}, lnRest {};
};

/** Refines a band (see "Refinement" above). With a correction slot, out.s[out.n] receives the correction (the
    identity when the matched cascade is within kGoodEnough of the analog magnitude). Up to kJointSlots groups
    of slots are refitted with it (kJointSlots + 1 for a band of 16 sections, which has no correction slot): a
    group is a set of identical slots (the n equal sections of a notch or band pass), fitted as one section
    raised to the group's size, so the slots of a group stay identical; a large group is split in thirds first.
    Groups are chosen by how far they miss their own analog sections.
    A fit is accepted only if it beats the matched cascade on the check points. Where the check finds errors
    that the probes missed (a fitted resonance between probes), those frequencies become probes and the fit is
    repeated from the matched design (an exchange step, as in Remez-type design), at most kFitRounds times.
    A fit that stalls in a local minimum above the tolerance is restarted from perturbed starts (kRestarts). */
constexpr int kFitRounds = 3, kRestarts = 2;
constexpr double kRestartAbove = 0.8;   // normalised check error that triggers the restarts (1 = the tolerance)

inline void refineBand (const ACascade& a, double fs, const SlotMap& map, bool correctionSlot, SectionList& out) noexcept
{
    const int n = out.n;
    if (correctionSlot) out.s[(size_t) n] = identityBiquad();
    auto analog2 = [&] (double hz) { double m = a.gain * a.gain; for (int i = 0; i < a.n; ++i) m *= a.s[(size_t) i].mag2 (hz); return m; };

    // probes of the whole band: the grid plus every distinct resonance; deep stop bands (< -60 dB) carry no
    // audible error and are left out
    Probes p;
    double fBand = 1.0e300;
    for (int i = 0; i < a.n; ++i) fBand = std::min (fBand, std::min (a.s[(size_t) i].fm, a.s[(size_t) i].f));
    // probes reach 8 octaves below the band; the check points continue in octave steps down to 0.1 Hz (a fit
    // that bends the response below the lowest probe, even far below the audio band, is caught there and the
    // exchange step adds probes where it does)
    const double fLow = fBand / 256.0, fCheckLow = std::min (fLow, 8.0), fCheckFloor = 0.1;
    p.edges (fs);
    p.grid (fBand, fLow, fs);
    double lastFr = -1.0, lastQ = -1.0;
    for (int i = 0; i < a.n; ++i)
        sectionResonances (a.s[(size_t) i], [&] (double fr, double qr)
        {
            if (std::abs (fr - lastFr) <= 1.0e-9 * fr && std::abs (qr - lastQ) <= 1.0e-9 * qr) return;
            lastFr = fr; lastQ = qr;
            p.resonance (fr, qr, fs);
        });
    std::array<MagForm, kMaxSections> forms {};
    for (int k = 0; k < n; ++k) forms[(size_t) k] = MagForm (out.s[(size_t) k]);
    std::array<double, kMaxProbes> lnD {};
    double worst = 0.0;
    int kept = 0;
    auto keepAudible = [&] (int from)   // drops the probes in [from, p.n) where the band is below -60 dB
    {
        for (int i = from; i < p.n; ++i)
        {
            const double ta = analog2 (p.f[(size_t) i]);
            double td = 1.0;
            for (int k = 0; k < n; ++k) td *= forms[(size_t) k].mag2 (p.c[(size_t) i], p.s[(size_t) i]);
            if (! (ta > CheckPoints::kFloor) || ! (td > 0.0) || ! std::isfinite (ta * td)) continue;
            const size_t o = (size_t) kept++;
            p.f[o] = p.f[(size_t) i]; p.c[o] = p.c[(size_t) i]; p.s[o] = p.s[(size_t) i]; p.w[o] = p.w[(size_t) i];
            p.lnT[o] = std::log (ta);
            lnD[o] = std::log (td);
            worst = std::max (worst, std::sqrt (p.w[o]) * std::abs (p.lnT[o] - lnD[o]));
        }
        p.n = kept;
    };
    keepAudible (0);
    // a narrow audible region (a steep band pass) gets 24 more probes spread over it
    double lo = 1.0e300, hi = 0.0;
    for (int i = 0; i < p.n; ++i) if (p.f[(size_t) i] > 0.0 && p.f[(size_t) i] < 0.5 * fs) { lo = std::min (lo, p.f[(size_t) i]); hi = std::max (hi, p.f[(size_t) i]); }
    if (p.n < 24 && hi > lo)
    {
        const int first = p.n;
        const double ratio = std::pow (1.3 * hi / (lo / 1.3), 1.0 / 23.0);
        for (int k = 0; k < 24; ++k) p.add (lo / 1.3 * std::pow (ratio, k), fs);
        keepAudible (first);
    }
    if (p.n < 8 || ! std::isfinite (worst) || normalisedError (worst) < kGoodEnough) return;

    // groups of identical slots, and how far each misses its analog sections (a group's error adds up)
    std::array<int, kMaxSections> groupOf {}, groupSize {};
    std::array<double, kMaxSections> groupErr {};
    int numGroups = 0;
    std::array<int, kMaxSections> groupLead {};
    for (int k = 0; k < n; ++k)
    {
        const Biquad& q = out.s[(size_t) k];
        int g = -1;
        for (int j = 0; j < numGroups && g < 0; ++j)
        {
            const size_t l = (size_t) groupLead[(size_t) j];
            const Biquad& o = out.s[l];
            if (same (o.b0, q.b0) && same (o.b1, q.b1) && same (o.b2, q.b2) && same (o.a1, q.a1) && same (o.a2, q.a2)
                && map.kind[l] == map.kind[(size_t) k] && map.inverted[l] == map.inverted[(size_t) k])
                g = j;
        }
        if (g < 0)
        {
            g = numGroups++;
            groupLead[(size_t) g] = k;
            double e = 0.0;
            const ASection& s1 = a.s[(size_t) map.firstAnalog[(size_t) k]];
            for (int i = 0; i < p.n; ++i)
            {
                double ta = (k == 0 ? a.gain * a.gain : 1.0) * s1.mag2 (p.f[(size_t) i]);
                if (map.secondAnalog[(size_t) k] >= 0) ta *= a.s[(size_t) map.secondAnalog[(size_t) k]].mag2 (p.f[(size_t) i]);
                const double td = forms[(size_t) k].mag2 (p.c[(size_t) i], p.s[(size_t) i]);
                if (ta > 0.0 && td > 0.0) e = std::max (e, std::sqrt (p.w[(size_t) i]) * std::abs (std::log (ta / td)));
            }
            groupErr[(size_t) g] = e;
        }
        groupOf[(size_t) k] = g;
        ++groupSize[(size_t) g];
    }
    // a large group is split (a third of it moves to a new group) while fewer than maxGroups groups exist:
    // sub-cascades with their own sections follow the analog cascade much more closely than one section raised
    // to the full power. A band without a correction slot (16 sections) refits one more group instead.
    const int maxGroups = correctionSlot ? kJointSlots : kMaxFitModels;
    while (numGroups < maxGroups)
    {
        int big = -1;
        for (int g = 0; g < numGroups; ++g) if (groupSize[(size_t) g] >= 2 && (big < 0 || groupSize[(size_t) g] > groupSize[(size_t) big])) big = g;
        if (big < 0) break;
        const int newGroup = numGroups++;
        int move = std::max (1, groupSize[(size_t) big] / 3);
        groupSize[(size_t) big] -= move;
        groupSize[(size_t) newGroup] = move;
        groupErr[(size_t) newGroup] = groupErr[(size_t) big];
        for (int k = n - 1; k >= 0 && move > 0; --k)
            if (groupOf[(size_t) k] == big) { groupOf[(size_t) k] = newGroup; groupLead[(size_t) newGroup] = k; --move; }
    }
    int chosen[kMaxFitModels] {};
    std::array<bool, kMaxSections> taken {}, refit {};
    int np = 0;
    for (; np < std::min (maxGroups, numGroups); ++np)
    {
        int bestGroup = -1;
        for (int g = 0; g < numGroups; ++g)
            if (! taken[(size_t) g] && (bestGroup < 0 || groupErr[(size_t) g] * groupSize[(size_t) g] > groupErr[(size_t) bestGroup] * groupSize[(size_t) bestGroup]))
                bestGroup = g;
        if (normalisedError (groupErr[(size_t) bestGroup] * groupSize[(size_t) bestGroup]) < kGoodEnough) break;
        chosen[np] = bestGroup;
        taken[(size_t) bestGroup] = true;
    }
    for (int k = 0; k < n; ++k) refit[(size_t) k] = taken[(size_t) groupOf[(size_t) k]];
    const int numModels = np + (correctionSlot ? 1 : 0);
    if (numModels == 0) return;
    int power[kMaxFitModels] {};
    for (int j = 0; j < np; ++j) power[j] = groupSize[(size_t) chosen[j]];
    if (correctionSlot) power[np] = 1;

    // targets of the joint fit: analog / (all slots that are not refitted)
    for (int i = 0; i < p.n; ++i)
    {
        double lnRest = lnD[(size_t) i];
        for (int j = 0; j < np; ++j)
            lnRest -= power[j] * std::log (forms[(size_t) groupLead[(size_t) chosen[j]]].mag2 (p.c[(size_t) i], p.s[(size_t) i]));
        p.lnT[(size_t) i] -= lnRest;
    }

    // check points
    CheckPoints g;
    auto addCheck = [&] (double hz, int limit)
    {
        if (g.n >= limit || ! (hz >= 0.0 && hz <= 0.5 * fs)) return;
        const double sh = std::sin (kPi * hz / fs), ch = std::cos (kPi * hz / fs);
        const double cc = ch * ch, ss = sh * sh;
        double rest = 1.0;
        for (int k = 0; k < n; ++k) if (! refit[(size_t) k]) rest *= forms[(size_t) k].mag2 (cc, ss);
        const double ta = analog2 (hz);
        if (! (rest > 0.0) || ! std::isfinite (rest) || ! std::isfinite (ta)) return;
        const size_t i = (size_t) g.n++;
        g.f[i] = hz; g.c[i] = cc; g.s[i] = ss; g.w[i] = Probes::weight (hz, fs);
        g.lnA[i] = std::log (std::max (ta, CheckPoints::kFloor));
        g.lnRest[i] = std::log (rest);
    };
    const int baseLimit = CheckPoints::kMax - CheckPoints::kRootReserve;
    for (int i = 0; i < p.n; ++i) addCheck (p.f[(size_t) i], baseLimit);
    double hzLow = fs / 8.0;
    for (; hzLow >= fCheckLow; hzLow *= 0.8908987181403393) addCheck (hzLow, baseLimit);   // 2^(-1/6)
    for (; hzLow >= fCheckFloor; hzLow *= 0.5) addCheck (hzLow, baseLimit);
    for (int k = 33; k < 128; ++k) addCheck (k * fs / 256.0, baseLimit);
    addCheck (0.0, baseLimit);
    addCheck (0.5 * fs, baseLimit);
    const int base = g.n;

    // weighted |ln error| per check point of (other slots) x (candidate sections); returns the worst
    std::array<double, CheckPoints::kMax> err {};
    auto checkError = [&] (const Biquad* sections)
    {
        g.n = base;
        for (int j = 0; j < numModels; ++j)
            digitalRootFrequencies (sections[j], fs, [&] (double fr, double hw)
            {
                addCheck (fr, CheckPoints::kMax);
                if (hw < 0.02 * fr) { addCheck (fr - hw, CheckPoints::kMax); addCheck (fr + hw, CheckPoints::kMax); }
            });
        MagForm mf[kMaxFitModels];
        for (int j = 0; j < numModels; ++j) mf[j] = MagForm (sections[j]);
        double w = 0.0;
        for (int i = 0; i < g.n; ++i)
        {
            double lnd = g.lnRest[(size_t) i];
            for (int j = 0; j < numModels; ++j) lnd += power[j] * std::log (std::max (mf[j].mag2 (g.c[(size_t) i], g.s[(size_t) i]), 1.0e-300));
            const double e = std::sqrt (g.w[(size_t) i]) * std::abs (std::max (lnd, std::log (CheckPoints::kFloor)) - g.lnA[(size_t) i]);
            err[(size_t) i] = std::isfinite (e) ? e : 1.0e300;
            w = std::max (w, err[(size_t) i]);
        }
        return w;
    };

    // the matched cascade is the reference every fit must beat
    Biquad best[kMaxFitModels], cand[kMaxFitModels];
    for (int j = 0; j < np; ++j) best[j] = out.s[(size_t) groupLead[(size_t) chosen[j]]];
    if (correctionSlot) best[np] = identityBiquad();
    double bestErr = checkError (best);
    bool accepted = false;

    // no fitted root may be more than twice as sharp as the band's sharpest analog root (or its own start)
    const double bandSharpness = sharpestRoot (a, fs);
    // a fitted real pole stays below 1 - r^2 = 4 pi (4 Hz) / fs (a pole at 4 Hz), unless the matched section
    // already has one nearer (a band whose own prototype has a pole that low): a pole lower than the band's
    // own can only add an infrasonic bump below the check points
    const double poleFloor = 2.0 * kTwoPi * 4.0 / fs;
    RefineModel start[kMaxFitModels];
    for (int j = 0; j < np; ++j)
    {
        const size_t k = (size_t) groupLead[(size_t) chosen[j]];
        start[j] = RefineModel::of (out.s[k], map.kind[k], map.czOverSz[k], map.inverted[k]);
        start[j].power = power[j];
        start[j].fixedScale = correctionSlot || j > 0;
        // groups split from one group start alike: a small deterministic offset breaks the symmetry (identical
        // Jacobian columns would keep them identical)
        for (int i = 0; i < j; ++i)
        {
            const Biquad& other = out.s[(size_t) groupLead[(size_t) chosen[i]]];
            if (same (other.a1, out.s[k].a1) && same (other.a2, out.s[k].a2))
            {
                start[j].x1 *= 1.0 + 0.02 * j;
                start[j].x2 *= 1.0 - 0.02 * j;
                break;
            }
        }
        start[j].uMin = 0.5 * std::min (bandSharpness, start[j].sharpness());
        start[j].poleMin = std::min (poleFloor, 0.5 * start[j].realPoleDistance());
    }
    if (correctionSlot)
    {
        // the correction starts as the identity scaled to make DC and Nyquist exact where the band passes them
        RefineModel& corr = start[np];
        double digital0 = 1.0, digitalN = 1.0;
        for (int k = 0; k < n; ++k) { digital0 *= forms[(size_t) k].mag2 (1.0, 0.0); digitalN *= forms[(size_t) k].mag2 (0.0, 1.0); }
        const double a0 = analog2 (0.0), aN = analog2 (0.5 * fs);
        corr.h0 = a0 > 1.0e-6 && digital0 > 0.0 ? std::sqrt (a0 / digital0) : 1.0;
        corr.hN = aN > 1.0e-6 && digitalN > 0.0 ? std::sqrt (aN / digitalN) : 1.0;
        if (! std::isfinite (corr.h0) || ! std::isfinite (corr.hN)) return;
        corr.uMin = 0.5 * std::min (bandSharpness, corr.sharpness());
        corr.poleMin = std::min (poleFloor, 0.5 * corr.realPoleDistance());
    }

    auto toBiquads = [&] (const RefineModel* models, Biquad* sections)
    {
        bool ok = true;
        for (int j = 0; j < numModels; ++j) { sections[j] = models[j].biquad(); ok = ok && usable (sections[j]); }
        return ok;
    };

    // the work budget (kRefineWork); one fit may use at most kFitShare of it, so a fit that stalls still leaves
    // work for a restart or an exchange round
    double budget = kRefineWork;
    auto fit = [&] (RefineModel* models)
    {
        double slice = std::min (budget, kFitShare * kRefineWork);
        const double given = slice;
        fitModels (p, models, numModels, slice);
        budget -= given - slice;
    };
    for (int round = 0; round < kFitRounds && budget > 0.0; ++round)
    {
        RefineModel m[kMaxFitModels];
        for (int j = 0; j < numModels; ++j) m[j] = start[j];
        fit (m);
        if (! toBiquads (m, cand)) break;
        double candErr = checkError (cand);
        // a fit that misses (or only just meets) the tolerance on the check points may sit in a local minimum:
        // restart it from the matched design pushed apart (consecutive models in opposite directions, 10 % and
        // 20 % in A(1) / A(-1)) and keep the best
        bool restarted = false;
        for (int attempt = 1; attempt <= kRestarts && normalisedError (candErr) > kRestartAbove && budget > 0.0; ++attempt)
        {
            RefineModel alt[kMaxFitModels];
            for (int j = 0; j < numModels; ++j)
            {
                alt[j] = start[j];
                const double push = 1.0 + 0.1 * attempt * (j % 2 == 0 ? 1.0 : -1.0);
                alt[j].x1 *= push;
                alt[j].x2 /= push;
                if (! alt[j].valid()) alt[j] = start[j];
            }
            fit (alt);
            Biquad altSections[kMaxFitModels];
            if (! toBiquads (alt, altSections)) continue;
            restarted = true;
            const double altErr = checkError (altSections);
            if (altErr < candErr)
            {
                candErr = altErr;
                for (int j = 0; j < numModels; ++j) { m[j] = alt[j]; cand[j] = altSections[j]; }
            }
        }
        if (restarted) candErr = checkError (cand);   // the check points and errors of the kept candidate
        double fitWorst = 0.0;
        evaluateModels (p, nullptr, m, numModels, nullptr, nullptr, &fitWorst);
        if (candErr < bestErr)
        {
            bestErr = candErr;
            accepted = true;
            for (int j = 0; j < numModels; ++j) best[j] = cand[j];
        }
        if (round + 1 == kFitRounds || normalisedError (candErr) < 0.5) break;

        // exchange: the check points the probes missed (errors well above the fitted probe error) become probes,
        // largest first
        const double threshold = std::max (lnFromNormalised (0.5), 1.25 * fitWorst);
        int added = 0;
        for (; added < 6 && p.n < kMaxProbes; ++added)
        {
            int pick = -1;
            for (int i = 0; i < g.n; ++i)
                if (err[(size_t) i] > threshold && g.lnA[(size_t) i] > std::log (CheckPoints::kFloor) && (pick < 0 || err[(size_t) i] > err[(size_t) pick]))
                    pick = i;
            if (pick < 0) break;
            const double hz = g.f[(size_t) pick];
            for (int i = 0; i < g.n; ++i) if (std::abs (g.f[(size_t) i] - hz) < 0.01 * hz) err[(size_t) i] = 0.0;
            const int before = p.n;
            p.addPoint (hz, g.c[(size_t) pick], g.s[(size_t) pick], g.w[(size_t) pick]);
            if (p.n > before) p.lnT[(size_t) p.n - 1] = g.lnA[(size_t) pick] - g.lnRest[(size_t) pick];
        }
        if (added == 0) break;
    }
    if (! accepted) return;
    for (int k = 0; k < n; ++k)
        for (int j = 0; j < np; ++j)
            if (groupOf[(size_t) k] == chosen[j]) out.s[(size_t) k] = best[j];
    if (correctionSlot) out.s[(size_t) n] = best[np];
    out.refined = true;
}

inline bool sameSection (const ASection& x, const ASection& y) noexcept
{
    return same (x.n0, y.n0) && same (x.n1, y.n1) && same (x.n2, y.n2) && same (x.d0, y.d0) && same (x.d1, y.d1) && same (x.d2, y.d2) && same (x.f, y.f) && same (x.fm, y.fm)
        && x.orient == y.orient;
}

/** Realises an analog cascade at fs: one matched section per analog section, first-order sections merged in
    pairs, the constant gain folded into the first section, then (if asked) the band's correction section;
    unused slots are identity. */
inline void realise (const ACascade& a, double fs, bool withCorrection, SectionList& out, const ACascade* target = nullptr,
                     bool refine = true) noexcept
{
    SlotMap map;
    out.n = 0;
    out.refined = false;
    int pendingFirst = -1;   // slot of a first-order section waiting for a partner
    Biquad q;
    bool inverted = false;
    for (int i = 0; i < a.n; ++i)
    {
        const ASection& sec = a.s[(size_t) i];
        const bool sameAsPrevious = i > 0 && sameSection (sec, a.s[(size_t) i - 1]);   // n equal notch sections
        if (! sameAsPrevious)
        {
            q = matchSection (sec, fs, inverted);
            if (! usable (q)) { q = identityBiquad(); inverted = false; }   // never expected; keeps the audio path safe
        }
        double cz = 0.0;
        const NumKind kind = numeratorKind (sec, fs, cz);
        if (sec.order() == 1 && pendingFirst >= 0)
        {
            const size_t slot = (size_t) pendingFirst;
            out.s[slot] = mergeFirstOrder (out.s[slot], q);
            map.secondAnalog[slot] = i;
            if (kind == NumKind::dcZero) map.kind[slot] = NumKind::dcZero;
            pendingFirst = -1;
            continue;
        }
        if (out.n >= kMaxSections) break;
        if (sec.order() == 1) pendingFirst = out.n;
        const size_t slot = (size_t) out.n++;
        map.firstAnalog[slot] = i;
        map.secondAnalog[slot] = -1;
        map.kind[slot] = kind;
        map.czOverSz[slot] = cz;
        map.inverted[slot] = inverted;
        out.s[slot] = q;
    }
    if (out.n == 0)
    {
        map.firstAnalog[0] = 0; map.secondAnalog[0] = -1; map.kind[0] = NumKind::general; map.inverted[0] = false;
        out.s[(size_t) out.n++] = identityBiquad();
    }
    out.s[0] = scaled (out.s[0], a.gain);
    if (withCorrection && a.n > 0)
    {
        const bool correctionSlot = out.n < kMaxSections;
        if (refine) refineBand (target != nullptr ? *target : a, fs, map, correctionSlot, out);
        else if (correctionSlot) out.s[(size_t) out.n] = identityBiquad();   // same layout as the refined design
        if (correctionSlot) ++out.n;
    }
    for (int i = out.n; i < kMaxSections; ++i) out.s[(size_t) i] = identityBiquad();
}

/** Brickwall transition: 0 below f0, 1 above, raised cosine over kBrickwallTransitionOct centred on f0. */
inline double brickStep (double f, double f0) noexcept
{
    if (! (f > 0.0)) return 0.0;
    const double x = std::log2 (f / f0) / kBrickwallTransitionOct + 0.5;
    if (x <= 0.0) return 0.0;
    if (x >= 1.0) return 1.0;
    return 0.5 - 0.5 * std::cos (kPi * x);
}

/** -3 dB edges of a second-order band pass of Q at f0 (also the -3 dB edges of the cascades used here). */
inline void bandEdges (double f0, double q, double& lo, double& hi) noexcept
{
    const double h = 0.5 / q, r = std::sqrt (1.0 + h * h);
    lo = f0 * (r - h);
    hi = f0 * (r + h);
}

/** Detector and audition regions are realised by the bilinear transform, prewarped so that the region's edges
    are exact: a second-order Butterworth low or high pass prewarped at f0 (exactly -3 dB there), a second-order
    band pass prewarped at both -3 dB edges (the analog band pass of centre W0 = sqrt (L H) and bandwidth
    B = H - L, L and H the prewarped edges tan (pi f / fs), has its -3 dB points at exactly L and H, and the
    bilinear map |H_d (e^jw)| = |H_a (j tan (w / 2))| carries them to the digital edges). The bilinear map only
    reparametrises the frequency axis, so the digital filter never exceeds the analog maximum of 0 dB and
    nothing overshoots near Nyquist (a matched low pass near 0.49 fs bulges mid-band); its cramping near Nyquist
    is harmless for a side-chain or solo filter. An upper edge above 0.4999 fs is held there. Every coefficient
    is continuous in f0 and Q. */
inline void designRegion (Shape shape, double f0, double q, double fs, bool audition, SectionList& out) noexcept
{
    for (auto& s : out.s) s = identityBiquad();
    out.n = 0;
    out.refined = false;
    auto secondOrder = [&out] (double k, double qd, int kind)   // kind: 0 low pass, 1 high pass, 2 band pass
    {
        const double norm = 1.0 / (1.0 + k / qd + k * k);
        Biquad b;
        if (kind == 0)      { b.b0 = k * k * norm; b.b1 = 2.0 * b.b0; b.b2 = b.b0; }
        else if (kind == 1) { b.b0 = norm; b.b1 = -2.0 * norm; b.b2 = norm; }
        else                { b.b0 = k / qd * norm; b.b1 = 0.0; b.b2 = -b.b0; }
        b.a1 = 2.0 * (k * k - 1.0) * norm;
        b.a2 = (1.0 - k / qd + k * k) * norm;
        out.s[0] = b;
        out.n = 1;
    };
    auto prewarp = [fs] (double hz) { return std::tan (kPi * std::min (hz, 0.4999 * fs) / fs); };
    switch (shape)
    {
        case Shape::bell: case Shape::notch: case Shape::bandPass:
        {
            double lo = 0.0, hi = 0.0;
            bandEdges (f0, q, lo, hi);
            const double L = prewarp (lo), H = prewarp (hi), w0 = std::sqrt (L * H);
            secondOrder (w0, w0 / (H - L), 2);
            break;
        }
        case Shape::lowShelf:  secondOrder (prewarp (f0), kButterworthQ, 0); break;   // low pass at f0
        case Shape::highShelf: secondOrder (prewarp (f0), kButterworthQ, 1); break;   // high pass at f0
        case Shape::lowCut:    secondOrder (prewarp (f0), kButterworthQ, audition ? 1 : 0); break;   // detector: low pass, audition: high pass
        case Shape::highCut:   secondOrder (prewarp (f0), kButterworthQ, audition ? 0 : 1); break;
        case Shape::tiltShelf: case Shape::flatTilt: case Shape::numShapes:
            break;   // identity (full band)
    }
}

/** The prototype a bell or cut above 0.49 fs is realised from at 0.49 fs (see designDigital): its resonance
    moved down to fDesign with the distance from the analog root to j 2 pi fDesign kept (sigma' =
    |s_root - j 2 pi fDesign|, Q' = fDesign / (2 sigma')), and a bell takes the prototype's gain at fDesign.
    Designed at 0.49 fs with its own Q, a resonance above Nyquist would ring at 0.49 fs with its full gain. */
inline BandSpec aboveLimitStart (const BandSpec& b, double fDesign, const ACascade& target) noexcept
{
    double qr = 0.0;
    for (int i = 0; i < target.n; ++i)
        sectionResonances (target.s[(size_t) i], [&qr] (double, double q) { qr = std::max (qr, q); });
    BandSpec start = b;
    if (qr > 0.0)
    {
        // a complex root pair (Q > 0.5) has a resonance to move; the move fades in over Q 0.5 .. 0.7 so that
        // the start design stays continuous in Q (and it is continuous in f0: no move at f0 = fDesign)
        const double sigma = b.freq / (2.0 * qr), dist = b.freq - fDesign;
        const double qNew = fDesign / (2.0 * std::sqrt (sigma * sigma + dist * dist));
        const double weight = fdetail::smoothStep ((qr - 0.5) / 0.2);
        start.q = std::max (kMinQ, b.q * std::pow (std::min (1.0, qNew / qr), weight));
    }
    if (b.shape == Shape::bell) start.gainDb = gainToDb (std::abs (target.at (fDesign)));
    return start;
}

} // namespace fdetail

// ============================================================================================================

/** Zero-latency filter: the analog-matched digital realisation of the band (see the top of this file).
    Deterministic, allocation-free, the same section count refined or not.
    refine = false, the motion design: the matched sections only (closed form, ~1 us on average, ~2 us for a
    flat tilt; the correction slot is the identity). Every slot is a continuous function of f0, gain and Q (no
    branch switches a slot between structures), so a band that glides or is modulated by its dynamics can be
    redesigned every control step and simply update its per-slot state-variable sections. A numerical refit
    is not continuous in the parameters (it can land in a different solution for a nearby setting).
    refine = true, the rest design: then refined where it misses the analog magnitude (a numerical fit: ~45 us
    on average over random bands, its worst case bounded by kRefineWork to ~2-3 ms) - for a band at rest,
    computed off the audio thread (it needs ~64 KB of stack; the motion design ~4 KB).
    Above 0.49 fs (up to 30 kHz at any rate): a shelf or tilt shelf is designed at its own frequency (its roots
    above Nyquist are moved below it by impulseInvariantPoles' soft cap); a cut or bell is matched at 0.49 fs
    with its resonance moved down (aboveLimitStart) and, refined, fitted to the prototype at its own frequency;
    a notch or band pass is designed at 0.49 fs. */
inline void designDigital (const BandSpec& spec, double sampleRate, SectionList& out, bool refine) noexcept
{
    const double fs = fdetail::sanitiseRate (sampleRate);
    const BandSpec b = fdetail::sanitise (spec);
    // shelves (whose resonant pairs are realised so that none can alias) and the flat tilt (fixed shelf
    // centres) are designed at their own frequency
    const bool shelf = b.shape == Shape::lowShelf || b.shape == Shape::highShelf || b.shape == Shape::tiltShelf;
    const double fDesign = b.shape == Shape::flatTilt || shelf ? b.freq : std::min (b.freq, kMaxDesignFraction * fs);
    fdetail::ACascade a;
    if (b.freq <= fDesign || b.shape == Shape::notch || b.shape == Shape::bandPass)
    {
        // (a notch or band pass above 0.49 fs stays at 0.49 fs: its gain never exceeds 0 dB)
        fdetail::buildAnalog (b, fDesign, a);
        fdetail::realise (a, fs, true, out, nullptr, refine);
        return;
    }
    // A bell or cut above 0.49 fs. Its resonant roots would alias, so the matched sections are designed at
    // 0.49 fs and then refined against the prototype at the band's own frequency (what the display shows).
    // Designed at 0.49 fs with its own Q and gain, a resonance placed above Nyquist would ring there with its
    // full gain, so it starts from fdetail::aboveLimitStart.
    fdetail::ACascade target;
    fdetail::buildAnalog (b, b.freq, target);
    fdetail::buildAnalog (fdetail::aboveLimitStart (b, fDesign, target), fDesign, a);
    fdetail::realise (a, fs, true, out, &target, refine);
}

/** The zero-latency filter, refined (see designDigital (spec, fs, out, refine)). */
inline void designDigital (const BandSpec& spec, double sampleRate, SectionList& out) noexcept { designDigital (spec, sampleRate, out, true); }

namespace fdetail
{
/** An evaluation frequency: |f|, NaN -> 0, and at most 1 THz (every prototype is at its asymptote there, to
    double precision, and (f / f0)^2 cannot overflow). */
inline double evaluationFreq (double hz) noexcept { return std::isfinite (hz) ? std::min (std::abs (hz), 1.0e12) : (std::isnan (hz) ? 0.0 : 1.0e12); }
}

/** The analog prototype H(j 2 pi f). */
inline std::complex<double> analogResponse (const BandSpec& spec, double freqHz) noexcept
{
    const BandSpec b = fdetail::sanitise (spec);
    fdetail::ACascade a;
    fdetail::buildAnalog (b, b.freq, a);
    return a.at (fdetail::evaluationFreq (freqHz));
}

/** Magnitude a linear-phase realisation should have: |analog|, or for Brickwall an ideal brickwall (1 in the
    pass band, 0 beyond; shelves step their gain in dB), with a raised-cosine transition 1/24 octave wide
    centred on each edge. */
inline double linearPhaseMagnitude (const BandSpec& spec, double freqHz) noexcept
{
    const BandSpec b = fdetail::sanitise (spec);
    const double f = fdetail::evaluationFreq (freqHz);
    if (b.slope != Slope::brickwall || ! usesSlope (b.shape)) return std::abs (analogResponse (b, f));
    const double up = fdetail::brickStep (f, b.freq);   // 0 below f0 -> 1 above
    switch (b.shape)
    {
        case Shape::lowCut:    return up;
        case Shape::highCut:   return 1.0 - up;
        case Shape::lowShelf:  return dbToGain (b.gainDb * (1.0 - up));
        case Shape::highShelf: return dbToGain (b.gainDb * up);
        case Shape::tiltShelf: return dbToGain (b.gainDb * (up - 0.5));
        case Shape::bandPass:
        case Shape::notch:
        {
            double lo = 0.0, hi = 0.0;
            fdetail::bandEdges (b.freq, b.q, lo, hi);
            const double pass = fdetail::brickStep (f, lo) * (1.0 - fdetail::brickStep (f, hi));
            return b.shape == Shape::bandPass ? pass : 1.0 - pass;
        }
        case Shape::bell: case Shape::flatTilt: case Shape::numShapes: break;
    }
    return std::abs (analogResponse (b, f));
}

/** Response of a digital cascade at freqHz (periodic in fs; a non-finite frequency reads as DC). The phase is
    reduced modulo 2 pi before scaling (w = 2 pi frac (f / fs)), so a huge but finite frequency neither
    overflows nor loses its fraction to rounding of 2 pi f. */
inline std::complex<double> digitalResponse (const SectionList& list, double freqHz, double sampleRate) noexcept
{
    const double fs = fdetail::sanitiseRate (sampleRate);
    const double cycles = std::isfinite (freqHz) ? std::fmod (freqHz / fs, 1.0) : 0.0;
    const double w = kTwoPi * (std::isfinite (cycles) ? cycles : 0.0);
    std::complex<double> h (1.0, 0.0);
    const int n = std::min (kMaxSections, std::max (0, list.n));
    for (int i = 0; i < n; ++i) h *= list.s[(size_t) i].response (w);
    return h;
}

/** Side-chain filter of a dynamic band (the region it changes): Bell / Notch / Band Pass: 2nd-order band pass
    at f0 with the band's Q clamped to 0.3 .. 12; Low Shelf / Low Cut: 2nd-order low pass at f0; High Shelf /
    High Cut: 2nd-order high pass at f0; Tilt Shelf / Flat Tilt: identity (n = 0). f0 is clamped to 0.49 fs.
    Bilinear designs prewarped at the region's edges (see fdetail::designRegion): exactly -3 dB at f0 or at the
    band edges, never above 0 dB. */
inline void designDetector (const BandSpec& spec, double sampleRate, SectionList& out) noexcept
{
    const double fs = fdetail::sanitiseRate (sampleRate);
    const BandSpec b = fdetail::sanitise (spec);
    fdetail::designRegion (b.shape, std::min (b.freq, kMaxDesignFraction * fs), std::min (12.0, std::max (0.3, b.q)), fs, false, out);
}

/** Band solo filter: the detector's regions, but a cut auditions its pass band (Low Cut: high pass at f0,
    High Cut: low pass at f0); Bell / Notch / Band Pass: band pass at f0 with the band's Q. */
inline void designAudition (const BandSpec& spec, double sampleRate, SectionList& out) noexcept
{
    const double fs = fdetail::sanitiseRate (sampleRate);
    const BandSpec b = fdetail::sanitise (spec);
    fdetail::designRegion (b.shape, std::min (b.freq, kMaxDesignFraction * fs), b.q, fs, true, out);
}
} // namespace vernier::dsp
