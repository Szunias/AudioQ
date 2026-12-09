# VERNIER - design

VERNIER is a precision equaliser in the AudioQ family (by Szunio). It covers what engineers expect from a
flagship digital EQ (24 bands, analog-matched zero-latency filters, natural and linear phase, dynamic EQ,
mid/side and left/right placement, analyser with spectrum grab, EQ match, inter-instance collision view) and
adds what makes it clearer and faster to use. It is an original design: its own name, panel and code.

## Feature list

Parity:
- 24 bands. Shapes: Bell, Low Shelf, High Shelf, Low Cut, High Cut, Notch, Band Pass, Tilt Shelf, Flat Tilt.
  Slopes 6, 12, 18, 24, 30, 36, 48, 72, 96 dB/oct and Brickwall (cuts, shelves, band pass, notch).
- Frequency 10 Hz - 30 kHz, gain +-30 dB, Q 0.025 - 40.
- Processing: Zero Latency (analog-matched: no cramping near Nyquist), Natural Phase (analog magnitude and
  phase, small latency), Linear Phase (Low / Medium / High / Very High / Maximum resolution).
- Dynamic EQ per band: threshold, range (signed), internal or external side-chain, attack / release. Dynamics
  move the band's gain, so they apply to bells, shelves and tilts (a cut, notch or band pass has no gain).
- Placement per band: Stereo, Left, Right, Mid, Side.
- Analyser: pre / post / side-chain, range, speed, tilt, resolution, freeze, peak hold, spectrum grab.
- EQ Match against the side-chain or another instance, with amount and number of bands.
- Collision detection between instances in the same host, with an instance list.
- Auto gain, gain scale (including negative: inverts the curve), output level, output pan, polarity,
  bypass with latency-matched dry, band solo (audition), per-band bypass, undo / redo, A / B, presets,
  piano-roll note readout, display ranges +-3 / 6 / 12 / 30 dB, resizable UI, mono / stereo / multichannel.

Better:
- Band table: every band and every setting in one editable list (a second view of the same state).
- Dynamics you can read: static and live curve, the range as a band, a live gain-change meter per band,
  ratio and knee (not only range), above / below mode, auto threshold.
- Resonance markers: the analyser marks the strongest narrow peaks; click one to drop a band on it.
- Delta listen: hear only what the EQ adds or removes (latency-aligned).
- Sketch: draw a curve with the mouse and VERNIER fits bands to it (the same fitter as EQ Match).
- Collisions name the other track and offer a one-click carve (a dynamic cut, side-chained in spirit to the
  masking region).
- Every readout states its unit; note names on hover; keyboard editing of the selected band.

## Parameters (APVTS IDs)

Per band n = 1..24 (prefix `bN_`):

| ID | Type | Range / values | Default |
|---|---|---|---|
| used | bool | | false |
| on | bool (band enabled) | | true |
| shape | choice | Bell, Low Shelf, High Shelf, Low Cut, High Cut, Notch, Band Pass, Tilt Shelf, Flat Tilt | Bell |
| freq | float, log | 10 .. 30000 Hz | spread per band |
| gain | float | -30 .. +30 dB | 0 |
| q | float, log | 0.025 .. 40 | 1.0 |
| slope | choice | 6, 12, 18, 24, 30, 36, 48, 72, 96 dB/oct, Brickwall | 12 (cuts: 24) |
| place | choice | Stereo, Left, Right, Mid, Side | Stereo |
| dyn | bool | | false |
| range | float | -30 .. +30 dB | -6 |
| thresh | float | -80 .. 0 dBFS | -24 |
| ratio | float, log | 1 .. 20 (20 shown as inf) | 4 |
| attack | float, log | 0.1 .. 300 ms | 10 |
| release | float, log | 5 .. 3000 ms | 150 |
| sc | choice | Internal, External | Internal |
| below | bool (act below the threshold) | | false |

Global: `mode` (Zero Latency, Natural Phase, Linear Low, Linear Medium, Linear High, Linear Very High,
Linear Maximum), `gainScale` (-100 .. 200 %), `outGain` (-36 .. +36 dB), `outPan` (-100 .. 100),
`autoGain` (bool), `polarity` (bool), `delta` (bool), `bypass` (bool). UI state (analyser settings, display
range, solo, selection) is stored in the plugin state, not as parameters.

## DSP modules (`Source/dsp`, header-only, pure C++17, no JUCE)

All modules: real-time safe after `prepare` (no allocation, no locks, no exceptions on the audio thread),
deterministic, NaN-safe (a non-finite input never leaves non-finite state behind), and covered by a unit test
in `Tests/unit/<module>_test.cpp` built with `g++ -std=c++17 -O2 -Wall -Wextra` (no warnings).

Given (already written): `Common.h` (Biquad, Tdf2, kPi, dB helpers), `Fft.h` (RealFft<T>).

### FilterDesign.h

```cpp
namespace vernier::dsp {
enum class Shape : int { bell = 0, lowShelf, highShelf, lowCut, highCut, notch, bandPass, tiltShelf, flatTilt, numShapes };
enum class Slope : int { db6 = 0, db12, db18, db24, db30, db36, db48, db72, db96, brickwall, numSlopes };
struct BandSpec { Shape shape = Shape::bell; double freq = 1000.0; double gainDb = 0.0; double q = 1.0; Slope slope = Slope::db12; };
constexpr int kMaxSections = 16;
struct SectionList { std::array<Biquad, kMaxSections> s {}; int n = 0; };

int  slopeOrder (Slope) noexcept;          // 1..16; brickwall -> 16 in IIR form
bool usesGain (Shape) noexcept; bool usesQ (Shape) noexcept; bool usesSlope (Shape) noexcept;

void designDigital  (const BandSpec&, double sampleRate, SectionList& out, bool refine) noexcept;   // zero-latency filter
void designDigital  (const BandSpec&, double sampleRate, SectionList& out) noexcept;   // = refine true
// SectionList also carries `bool refined` (a numerical fit was kept: the sections are not the closed-form ones)
std::complex<double> analogResponse (const BandSpec&, double freqHz) noexcept;        // analog prototype H(j 2 pi f)
double linearPhaseMagnitude (const BandSpec&, double freqHz) noexcept;                // |analog|, ideal brickwall
std::complex<double> digitalResponse (const SectionList&, double freqHz, double sampleRate) noexcept;
void designDetector (const BandSpec&, double sampleRate, SectionList& out) noexcept;  // dynamic-band side-chain filter
void designAudition (const BandSpec&, double sampleRate, SectionList& out) noexcept;  // band solo filter
}
```

Requirements:
- Analog prototypes: Bell (peaking, gain G, Q, magnitude symmetric in dB); 2nd-order shelves with Q (Q > 0.7071
  overshoots); higher-order shelves as Butterworth shelving filters (zeros at radius G^(1/N), poles at radius 1,
  Butterworth angles; Q scales the highest-Q section); Low / High Cut as Butterworth of the slope's order (odd
  orders add a first-order section; Q multiplies the highest-Q section's Q by Q / 0.7071 to add resonance);
  Notch and Band Pass (2nd order, Q = bandwidth; higher slopes cascade sections with the same centre);
  Tilt Shelf = a shelf with -G/2 below and +G/2 above the frequency (slope sets order);
  Flat Tilt = a straight line in dB over log frequency through the band frequency, gain G meaning G/5 dB per
  octave, built from first-order shelves one octave apart from 10 Hz to 40 kHz (ripple <= 0.3 dB in
  20 Hz - 20 kHz).
- Digital (zero latency): every section is analog-matched, not bilinear: poles by impulse invariance
  (z = exp(s T)) and a numerator that matches the analog magnitude at DC, Nyquist and a third point (Vicanek,
  "Matched Second Order Digital Filters", 2016; one-pole matched shelves for first-order sections). Required
  accuracy against |analogResponse|: within 0.1 dB up to 0.4 fs and 0.5 dB up to 0.48 fs for bells and shelves
  at fs >= 44.1 kHz, for f0 in 20 Hz .. 20 kHz, |G| <= 24, Q in 0.1 .. 20. Cuts: corner within 0.1 dB of -3 dB
  (Butterworth, Q 0.7071) for f0 < 0.3 fs; correct ultimate slope (+-1 dB/oct). Frequencies above 0.49 fs
  (up to 30 kHz at any rate): the digital filter follows the analog prototype at the band's true frequency in
  the audio band (a high cut there passes the band; a bell there is the tail of its analog response), never
  ringing at 0.49 fs with a resonance the prototype does not show in band; a notch or band pass above 0.49 fs
  is designed at 0.49 fs.
- Two realisations, and how the engine uses them (EqEngine, zero-latency mode):
  - `refine = false`, the *motion design*: the closed-form matched sections only (correction slot = identity).
    Microseconds per call, continuous in every parameter (a band that glides or is modulated by its dynamics
    redesigns every 32 samples and simply updates its state-variable sections), and bounded: its magnitude
    never exceeds max(analog in-band peak, 0 dB) by more than a few dB (no mid-band bulge near Nyquist, no
    resonance at 0.49 fs for a band above Nyquist). The accuracy requirements above apply to it below fs/4;
    above, it may fall a little short of the analog curve.
  - `refine = true`, the *rest design*: the matched cascade refined by a numerical fit where it misses the
    analog magnitude; this is what the accuracy requirements above are measured on. It is NOT required to be
    continuous in the parameters and may cost milliseconds: the engine asks for it only once a band's
    parameters have been still for a few control steps, computes it on a worker thread (in place when
    rendering offline), and switches to it (and away from it when the band moves again) by a 64-sample
    cross-fade from the running cascade to a copy of the new one pre-rolled over the band's recent input.
    The switch sample is fixed when the request is made: 50 ms (at least two host blocks) later, and bands
    that settle together are a 6 ms slot apart; the worker takes them earliest-due first, and should it still
    be late the audio thread makes the design itself at that sample. The output therefore never depends on
    thread timing (a real-time render equals an offline one) and the worker keeps ahead of the switches.
    Keep the worst case per call within a few milliseconds (offline renders and the worker pay for it) and the
    section count fixed per shape and slope (the same layout refined or not).
- All poles strictly inside the unit circle for every allowed parameter combination at 44.1 .. 384 kHz.
- Brickwall: `designDigital` uses 16th-order Butterworth; `linearPhaseMagnitude` returns an ideal brickwall
  (1 in the pass band, 0 beyond, a raised-cosine transition 1/24 octave wide).
- Detector (what a dynamic band listens to: the region it changes): Bell / Notch / Band Pass: a 2nd-order band
  pass at f0 with the band's Q (clamped to 0.3 .. 12); Low Shelf and Low Cut: a 2nd-order low pass at f0 (the
  energy below the corner that the band acts on); High Shelf and High Cut: a 2nd-order high pass at f0;
  Tilt Shelf / Flat Tilt: identity (full band).
- Audition (solo): the same regions as the detector, but for cuts the pass band (Low Cut: high pass at f0,
  High Cut: low pass at f0); bell and notch: band pass at f0 with the band's Q.

### FirEngine.h (linear and natural phase)

```cpp
namespace vernier::dsp {
enum class FirMode : int { linear = 0, natural };
// The target: complex response per FFT bin k = 0..N/2 (frequency k * fs / N) for the 2x2 channel matrix
// out_L = H_LL * in_L + H_LR * in_R ; out_R = H_RL * in_L + H_RR * in_R. For linear phase the targets are real
// (zero phase, may be negative); for natural phase they are complex (the analog response, causal).
struct FirTarget { std::vector<std::complex<double>> ll, lr, rl, rr; bool diagonal = true; bool identicalLR = true; };
class FirEngine {
public:
    void prepare (double sampleRate, int maxBlockSize, int kernelLength /*power of 2, 1024..65536*/, FirMode mode, int numChannels /*1 or 2*/);  // allocates
    int  latencySamples() const noexcept;   // linear: kernelLength / 2; natural: a fixed small pre-delay (64 .. 256 samples, scaled with fs)
    int  numBins() const noexcept;          // kernelLength / 2 + 1
    FirTarget& editTarget() noexcept;       // caller fills it (vectors sized numBins() by prepare), then:
    void commitTarget() noexcept;           // designs new kernels (RT-safe, no allocation) and crossfades to them
    void process (float* const* channels, int numChannels, int numSamples) noexcept;
    void reset() noexcept;
};
}
```

Requirements: uniformly partitioned overlap-save convolution (partition 256 or 512, chosen by size) with the
partition delay absorbed into the kernel, so the reported latency is exact (an impulse in appears at exactly
`latencySamples()` for an identity target). Kernel design: IFFT of the target, circular shift to the latency,
window (linear: symmetric Kaiser/Blackman-Harris centred on the latency; natural: one-sided taper at the end),
magnitude error below 0.2 dB above 3 * fs / N for smooth targets. A committed target crossfades over one
partition-aligned window (no click: a step from identity to -12 dB broadband shows no discontinuity above the
crossfade's own envelope). `diagonal` / `identicalLR` skip the cross kernels / the second channel's design.
CPU: kernel 16384 at 48 kHz stereo diagonal under 3 % of one core in the unit test (scaled by
AUDIOQ_CPU_GATE_SCALE); a commit (design) under 2 ms.

### Dynamics.h

```cpp
namespace vernier::dsp {
struct DynSettings { double thresholdDb = -24, rangeDb = -6, ratio = 4, attackMs = 10, releaseMs = 150, kneeDb = 6; bool below = false; };
class DynamicBand {
public:
    void prepare (double sampleRate) noexcept;
    void setSettings (const DynSettings&) noexcept;   // any thread-safe copy is the caller's business
    void reset() noexcept;
    double process (double detectorSample) noexcept;  // one (band-filtered) detector sample in; returns the
                                                      // current gain offset in dB to add to the band's gain
    double offsetDb() const noexcept;                 // last offset
    double levelDb() const noexcept;                  // detector level (dBFS, for the UI)
    static double staticOffset (const DynSettings&, double levelDb) noexcept;   // gain computer, no smoothing
};
}
```

Semantics: the detector measures the band-filtered signal's level (RMS over a short window folded into the
attack / release envelope in dB). Above mode: offset is 0 below threshold - knee/2, then grows as
(level - threshold) * (1 - 1/ratio) through a quadratic knee, limited to |range|, with the sign of range
(range < 0 cuts as the level rises = compression of that band; range > 0 boosts = upward expansion).
Below mode: the offset grows as the level falls under the threshold (range < 0: downward expansion / gate-like
cut of quiet resonances; range > 0: upward compression of quiet detail). Attack / release are the time
constants of the offset (63 %); ratio 20 means infinity. Unit test: static curve exact, time constants within
10 %, no overshoot beyond |range|, silence -> offset 0 (above mode).

### Analyzer.h (UI thread)

```cpp
namespace vernier::dsp {
struct AnalyzerSettings { int fftOrder = 13; double tiltDbPerOct = 4.5; double smoothingOct = 1.0 / 6.0; double decayDbPerSec = 30; bool peakHold = false; };
class SpectrumAnalyzer {
public:
    void prepare (double sampleRate, int maxFftOrder);       // allocates
    void setSettings (const AnalyzerSettings&);
    void push (const float* mono, int n) noexcept;          // newest samples
    bool update (double elapsedSeconds) noexcept;           // computes frames for the pushed audio (hop N/4)
                                                            // and applies decay; true when anything changed
    void render (const double* freqs, int numPoints, float* outDb) const noexcept;  // display values (tilted, smoothed, decayed, held)
    void renderRaw (const double* freqs, int numPoints, float* outDb) const noexcept;  // calibrated, smoothed, untilted, no decay (for match / collisions)
    struct Peak { double freq; float db; float prominenceDb; float q; };
    int findResonances (Peak* out, int maxPeaks, double minProminenceDb = 6.0) const noexcept;  // narrow peaks above the 1-octave-smoothed baseline
    void reset() noexcept;
};
}
```

Calibration: a full-scale sine reads 0 dB (peak) in `renderRaw`, within 0.5 dB at any frequency between bins
(window scalloping compensated by interpolation / power summing). White noise reads flat (+-1 dB) with
smoothing 1/3 octave. Resonance finder: a 3 kHz +12 dB Q 10 resonance on pink noise is found within 2 %.

### CurveFit.h (EQ match and sketch)

```cpp
namespace vernier::dsp {
struct FitOptions { int maxBands = 12; double maxGainDb = 24; double minQ = 0.3, maxQ = 12; bool allowShelves = true; double toleranceDb = 0.5; };
// Fits bells (and shelves at the ends) to a target curve (dB at log-spaced freqs). Returns the band count.
int fitCurve (const double* freqs, const double* targetDb, int numPoints, double sampleRate, const FitOptions&, BandSpec* out) noexcept;
// EQ match target: (reference - current), fractional-octave smoothed, scaled by amount, limited to +-maxDb,
// level-aligned so the 200 Hz - 5 kHz average difference is 0 dB.
void matchTarget (const double* freqs, const float* currentDb, const float* referenceDb, int numPoints,
                  double smoothingOct, double amount, double maxDb, double* outTargetDb) noexcept;
}
```

Fitter: greedy peak picking on the residual, then coordinate refinement of (f, gain, Q) of all bands against
the residual in dB (magnitudes from `FilterDesign`'s analog response), until the RMS residual < toleranceDb
or maxBands. Unit test: a curve made by 4 known bands is matched with RMS error < 0.3 dB using <= 6 bands;
a pink-to-white tilt is matched within 0.75 dB RMS.

### Registry.h (collisions)

```cpp
namespace vernier::dsp {
constexpr int kRegistryBins = 256;   // log-spaced 20 Hz .. 20 kHz
class InstanceRegistry {   // process-wide; called from UI threads only (guarded by a mutex)
public:
    static InstanceRegistry& instance();
    int  add (const std::string& name);
    void remove (int id);
    void rename (int id, const std::string& name);
    void publish (int id, const float* postDbPerBin, const float* preDbPerBin, double nowSeconds);
    struct Entry { int id; std::string name; std::array<float, kRegistryBins> post, pre; double updated; };
    std::vector<Entry> others (int excludeId, double nowSeconds, double maxAgeSeconds = 2.0) const;
};
// Masking severity per bin (0..1): both spectra loud (within `windowDb` of their own maxima) and close to each
// other (within `closeDb`); 0 where either is quiet.
void collisionSeverity (const float* mineDb, const float* otherDb, int n, float* severityOut, double windowDb = 24, double closeDb = 12) noexcept;
double binFrequency (int bin) noexcept;   // centre frequency of a registry bin
}
```
