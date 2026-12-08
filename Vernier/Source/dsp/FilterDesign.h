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
//     minimum phase, so this is stable). A bell cut is then exactly the inverse of the digital boost, and a
//     shelf never needs a pole above Nyquist (where z = exp (s T) would alias);
//   - a section with a resonant pole pair and a resonant zero pair at a different frequency (a shelf with
//     high Q) is split into two sections that each carry one resonance, so both are impulse-invariant;
//   - high-pass sections keep their zeros exactly at DC, notch sections exactly on the unit circle.
//
// Section count depends only on the shape and slope, never on gain, frequency or Q, so a band whose gain moves
// through 0 dB keeps the same filter-state layout (a 0 dB bell is one identity section).

#include "Common.h"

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
struct SectionList { std::array<Biquad, kMaxSections> s {}; int n = 0; };

// Parameter limits (the APVTS ranges); every entry point clamps to them.
constexpr double kMinFreqHz = 10.0, kMaxFreqHz = 30000.0, kMaxGainDb = 30.0, kMinQ = 0.025, kMaxQ = 40.0;
// The digital design clamps the band frequency to this fraction of the sample rate.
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

    int order() const noexcept { return d2 != 0.0 || n2 != 0.0 ? 2 : (d1 != 0.0 || n1 != 0.0 ? 1 : 0); }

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

inline ASection section2 (double n0, double n1, double n2, double d0, double d1, double d2, double f, double fm) noexcept
{
    ASection a; a.n0 = n0; a.n1 = n1; a.n2 = n2; a.d0 = d0; a.d1 = d1; a.d2 = d2; a.f = f; a.fm = fm;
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
    order and Q, so the shelf is symmetric in dB: H_-G = 1 / H_G). Q scales the highest-Q section. */
inline void addShelf (bool high, double gainDb, int order, double q, double f0, ACascade& a) noexcept
{
    // rho = G^(1/(2N)); low shelf: zeros at radius rho, poles at 1/rho (DC gain G, HF gain 1);
    // high shelf = G x (low shelf of 1/G).
    const double rho = std::pow (10.0, gainDb / (40.0 * order));
    double qs[8] {};
    const int pairs = scaledButterworthQs (order, q / kButterworthQ, qs);
    if (order % 2 != 0)
    {
        if (high) a.add (section1 (rho, rho * rho, rho, 1.0, f0, f0));
        else      a.add (section1 (rho, 1.0, 1.0 / rho, 1.0, f0, f0));
    }
    for (int k = 0; k < pairs; ++k)
    {
        const double qk = qs[k];
        if (high) a.add (section2 (rho * rho, rho * rho * rho / qk, rho * rho * rho * rho, rho * rho, rho / qk, 1.0, f0, f0));
        else      a.add (section2 (rho * rho, rho / qk, 1.0, 1.0 / (rho * rho), 1.0 / (rho * qk), 1.0, f0, f0));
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
    G / 5 dB, sum to a straight line of G / 5 dB per octave; the constant gain puts 0 dB at f0. The chain is
    finite, so the shelves missing beyond each end would still tilt the band edges: their tails fall as
    1 / f^2 (and f^2 above), like the end shelves' own, and the sum of the missing tails is 1/4 + 1/16 + ... =
    1/3 of the end shelf's, so moving the end shelves outward ... inward by sqrt (4/3) in frequency absorbs it
    (keeps the line within 0.3 dB over 20 Hz .. 20 kHz at every gain). */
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
    const double at = std::abs (a.at (f0));
    a.gain = at > 0.0 && std::isfinite (at) ? 1.0 / at : 1.0;
}

/** The analog prototype of a (sanitised) band at frequency f0. */
inline void buildAnalog (const BandSpec& b, double f0, ACascade& a) noexcept
{
    a = ACascade {};
    const int order = slopeOrder (b.slope);
    switch (b.shape)
    {
        case Shape::bell:
        {
            // Peaking filter symmetric in dB (H_-G = 1 / H_G): (u^2 + u A / Q + 1) / (u^2 + u / (A Q) + 1),
            // A = 10^(G/40); |H(f0)| = G, the poles carry the boost and the zeros the cut.
            const double A = std::pow (10.0, b.gainDb / 40.0);
            if (b.gainDb == 0.0) a.add (section2 (1.0, 0.0, 0.0, 1.0, 0.0, 0.0, f0, f0));
            else                 a.add (section2 (1.0, A / b.q, 1.0, 1.0, 1.0 / (A * b.q), 1.0, f0, f0));
            break;
        }
        case Shape::lowShelf:  addShelf (false, b.gainDb, order, b.q, f0, a); break;
        case Shape::highShelf: addShelf (true, b.gainDb, order, b.q, f0, a); break;
        case Shape::tiltShelf:
            addShelf (true, b.gainDb, order, b.q, f0, a);
            a.gain = std::pow (10.0, -b.gainDb / 40.0);   // -G/2 below, +G/2 above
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

/** Impulse invariance: z = exp (s T) for the roots of d0 + d1 u + d2 u^2 (u = s / (2 pi f)). */
inline DPoles impulseInvariantPoles (double d0, double d1, double d2, double f, double fs) noexcept
{
    DPoles p;
    const double k = kTwoPi * f / fs;   // s T = k u
    if (d2 != 0.0)
    {
        p.order = 2;
        const double disc = d1 * d1 - 4.0 * d0 * d2;
        if (disc < 0.0)
        {
            const double re = -d1 / (2.0 * d2) * k;
            // the damped frequency is below Nyquist for every section the band builders produce (f0 <= 0.49 fs,
            // shelves oriented with the lower roots as poles); the cap only guards against aliasing.
            const double im = std::min (std::sqrt (-disc) / (2.0 * d2) * k, 0.995 * kPi);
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
    else if (d1 != 0.0)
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
    Falls back to the impulse-invariant pole matched at DC and Nyquist when the point is not between them. */
inline Biquad matchFirstOrder (const ASection& a, double fs) noexcept
{
    const double h0 = a.mag (0.0), hN = a.mag (0.5 * fs);
    Biquad q;
    const double h02 = h0 * h0, hN2 = hN * hN;
    if (std::abs (hN2 - h02) <= 1.0e-13 * (hN2 + h02))
    {
        q.b0 = 0.5 * (h0 + hN);   // flat
        return q;
    }
    const double wm = matchW (a.fm, fs, 0.5 * kPi);
    const double hm2 = a.mag2 (fs * wm / kTwoPi);
    const double sh = std::sin (0.5 * wm), ch = std::cos (0.5 * wm);
    const double R = ch * ch * (hm2 - h02) / (sh * sh * (hN2 - hm2));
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
    const DPoles p = impulseInvariantPoles (a.d0, a.d1, a.d2, a.f, fs);
    const double wm = matchW (a.fm, fs, wMax);
    const double h0 = a.mag (0.0), hN = a.mag (0.5 * fs), hm = a.mag (fs * wm / kTwoPi);

    if (a.n0 == 0.0 && a.n1 == 0.0)
    {
        // high pass (double zero at s = 0): keep the double zero at z = 1, so the stop band falls at exactly
        // 12 dB/oct down to DC; the remaining gain matches the third point (the corner).
        const double sh = std::sin (0.5 * wm);
        const double g = hm * std::sqrt (p.mag2 (wm)) / (4.0 * sh * sh);
        Biquad q; q.b0 = g; q.b1 = -2.0 * g; q.b2 = g; q.a1 = p.a1; q.a2 = p.a2;
        return q;
    }
    if (a.n1 == 0.0 && a.n0 > 0.0 && a.n2 > 0.0)
    {
        // notch (zeros on the jw axis): zeros exactly on the unit circle at the analog zero frequency, the gain
        // matches DC.
        const double wz = std::min (0.999 * kPi, kTwoPi * a.f * naturalFreq (a.n0, a.n2) / fs);
        const double sz = std::sin (0.5 * wz);
        const double g = h0 * std::sqrt (p.mag2 (0.0)) / (4.0 * sz * sz);
        Biquad q; q.b0 = g; q.b1 = -2.0 * g * std::cos (wz); q.b2 = g; q.a1 = p.a1; q.a2 = p.a2;
        return q;
    }
    return matchedNumerator (p, h0, hN, hm, wm);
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
    would alias (above ~Nyquist) are never chosen. */
inline Biquad matchSecondOrder (const ASection& a, double fs) noexcept
{
    const double wMax = 0.995 * kPi;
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
            if (invert (matchDirect (inverseSection (a), fs, wMax), inv)) return inv;
        }
    }
    return matchDirect (a, fs, wMax);
}

inline Biquad matchSection (const ASection& a, double fs) noexcept
{
    switch (a.order())
    {
        case 0:  { Biquad q; q.b0 = a.n0 / a.d0; return q; }
        case 1:  return matchFirstOrder (a, fs);
        default: return matchSecondOrder (a, fs);
    }
}

inline bool usable (const Biquad& q) noexcept
{
    return std::isfinite (q.b0) && std::isfinite (q.b1) && std::isfinite (q.b2) && stableWithMargin (q.a1, q.a2, 0.0);
}

/** Realises an analog cascade at fs: one matched section per analog section, first-order sections merged in
    pairs, the constant gain folded into the first section, unused slots set to identity. */
inline void realise (const ACascade& a, double fs, SectionList& out) noexcept
{
    out.n = 0;
    int pendingFirst = -1;   // index of a first-order section waiting for a partner
    for (int i = 0; i < a.n; ++i)
    {
        Biquad q = matchSection (a.s[(size_t) i], fs);
        if (! usable (q)) q = identityBiquad();   // never expected; keeps the audio path safe regardless
        const bool first = q.b2 == 0.0 && q.a2 == 0.0 && a.s[(size_t) i].order() == 1;
        if (first && pendingFirst >= 0)
        {
            out.s[(size_t) pendingFirst] = mergeFirstOrder (out.s[(size_t) pendingFirst], q);
            pendingFirst = -1;
            continue;
        }
        if (out.n >= kMaxSections) break;
        if (first) pendingFirst = out.n;
        out.s[(size_t) out.n++] = q;
    }
    if (out.n == 0) out.s[(size_t) out.n++] = identityBiquad();
    out.s[0] = scaled (out.s[0], a.gain);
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

inline void designRegion (Shape shape, double f0, double q, double fs, bool audition, SectionList& out) noexcept
{
    ACascade a;
    switch (shape)
    {
        case Shape::bell: case Shape::notch: case Shape::bandPass:
            a.add (bandPassSection (q, f0));
            break;
        case Shape::lowShelf:  addCut (false, 2, kButterworthQ, f0, a); break;   // low pass at f0
        case Shape::highShelf: addCut (true, 2, kButterworthQ, f0, a); break;    // high pass at f0
        case Shape::lowCut:    addCut (audition, 2, kButterworthQ, f0, a); break;   // detector: low pass, audition: high pass
        case Shape::highCut:   addCut (! audition, 2, kButterworthQ, f0, a); break;
        case Shape::tiltShelf: case Shape::flatTilt: case Shape::numShapes:
            break;
    }
    if (a.n == 0)
    {
        out.n = 0;   // identity (full band)
        for (auto& s : out.s) s = identityBiquad();
        return;
    }
    realise (a, fs, out);
}
} // namespace fdetail

// ============================================================================================================

/** Zero-latency filter: the analog-matched digital realisation of the band (see the top of this file). The
    band frequency is clamped to 0.49 fs. */
inline void designDigital (const BandSpec& spec, double sampleRate, SectionList& out) noexcept
{
    const double fs = fdetail::sanitiseRate (sampleRate);
    const BandSpec b = fdetail::sanitise (spec);
    fdetail::ACascade a;
    fdetail::buildAnalog (b, b.shape == Shape::flatTilt ? b.freq : std::min (b.freq, kMaxDesignFraction * fs), a);
    fdetail::realise (a, fs, out);
}

/** The analog prototype H(j 2 pi f). */
inline std::complex<double> analogResponse (const BandSpec& spec, double freqHz) noexcept
{
    const BandSpec b = fdetail::sanitise (spec);
    fdetail::ACascade a;
    fdetail::buildAnalog (b, b.freq, a);
    const double f = std::isfinite (freqHz) ? std::abs (freqHz) : 0.0;
    return a.at (f);
}

/** Magnitude a linear-phase realisation should have: |analog|, or for Brickwall an ideal brickwall (1 in the
    pass band, 0 beyond; shelves step their gain in dB), with a raised-cosine transition 1/24 octave wide
    centred on each edge. */
inline double linearPhaseMagnitude (const BandSpec& spec, double freqHz) noexcept
{
    const BandSpec b = fdetail::sanitise (spec);
    const double f = std::isfinite (freqHz) ? std::abs (freqHz) : 0.0;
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

/** Response of a digital cascade at freqHz. */
inline std::complex<double> digitalResponse (const SectionList& list, double freqHz, double sampleRate) noexcept
{
    const double fs = fdetail::sanitiseRate (sampleRate);
    const double w = kTwoPi * (std::isfinite (freqHz) ? freqHz : 0.0) / fs;
    std::complex<double> h (1.0, 0.0);
    const int n = std::min (kMaxSections, std::max (0, list.n));
    for (int i = 0; i < n; ++i) h *= list.s[(size_t) i].response (w);
    return h;
}

/** Side-chain filter of a dynamic band (the region it changes): Bell / Notch / Band Pass: 2nd-order band pass
    at f0 with the band's Q clamped to 0.3 .. 12; Low Shelf / Low Cut: 2nd-order low pass at f0; High Shelf /
    High Cut: 2nd-order high pass at f0; Tilt Shelf / Flat Tilt: identity (n = 0). */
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
