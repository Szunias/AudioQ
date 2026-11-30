# CHARM — design and module contract

**One knob. It listens first.** CHARM is a creative multi-effect built around a single MAGIC knob. It
combines analog-style drive, tape echo, lush space with shimmer, tempo-locked motion and stereo width,
along curated *flavour* trajectories. Three things make it more than a macro knob:

1. **Listen (assistant).** It analyses the incoming audio (tempo, source type, brightness, dynamics, level)
   and sets itself up: flavour, MAGIC amount, tone, ducking and tempo, with a plain-language explanation.
2. **Mix-ready by design.** The wet signal is spectrally ducked wherever the dry signal needs the space
   (6-band, zero latency), plus envelope ducking. Effects never muddy the source.
3. **Loudness-matched.** Auto-gain keeps the perceived level constant while you turn the knob, so you judge
   the sound and not the volume.

Target: sounds expensive on vocals, guitars, synths, drums and full mixes. Zero latency. Light on CPU
(< 5 % of one core at 48 kHz stereo).

## Signal flow (stereo)

```
in ─► Drive (4x OS saturator) ─► Width ─► body ──────────────────────────────┬─► + ─► AutoGain ─► Output ─► safety ─► out
                                            │                                 │
                                            ├─► TapeEcho ──┬─► wet bus ─► Motion ─► MixReady(duck vs body) ─┘
                                            │              │
                                            └─► Space (FDN + shimmer) ◄─ echo send
```

At MAGIC = 0 every flavour is transparent (drive 0, wet 0): output == input (bit-exact path through
the identity stages is not required, but the deviation must stay below -90 dBFS).

## Module contract (pure C++17, header-only, namespace `charm`, `#include "Common.h"`)

Every module:
- `void prepare (double sampleRate, int maxBlockSize);` allocates everything; `void reset();` clears state.
- `void setParams (const Params&);` any thread-safe-to-call-from-audio-thread setter (no allocation);
  parameters are smoothed internally (no zipper noise on automation).
- `void process (float* left, float* right, int numSamples)` in place (or the signature stated below).
- No allocation, locks, I/O or exceptions in process(). Denormal-safe (use `sanitize` in recursive state).
- Stable and bounded for every parameter combination and 44.1–192 kHz.

### 1. `Saturator.h` — class `Saturator`
```cpp
struct Params { float drive = 0;      // 0..1  -> 0..+30 dB pre-gain (perceptual curve)
                float character = 0;  // 0..2 continuous: 0 tape (soft, odd-heavy, gentle HF loss),
                                      //  1 tube (asymmetric, even harmonics), 2 fuzz (hard, dense)
                float bias = 0;       // -1..1 asymmetry offset (DC removed afterwards)
                float tone = 0;       // -1..1 dark..bright (pre/de-emphasis tilt around the shaper)
                float mix = 1; };     // 0..1 parallel blend (latency-aligned)
```
4x oversampling with polyphase half-band IIR (allpass) up/down filters; automatic gain compensation so
the output level tracks the input level within ±1.5 dB across drive; DC blocker; drive 0 == clean (no
level change, < -90 dB THD). Aliasing for a 7 kHz sine at drive 0.7 (fuzz): images below -60 dB re the
fundamental.

### 2. `TapeEcho.h` — class `TapeEcho` (wet output only)
```cpp
struct Params { float timeL = 0.375f, timeR = 0.5f; // seconds (0.01..2.0); changes glide like tape (no clicks)
                float feedback = 0.4f;   // 0..1.05 (soft-limited in loop, can self-oscillate safely)
                float pingPong = 0;      // 0..1 cross-feedback
                float lowCut = 120, highCut = 6000;  // in-loop filters (Hz)
                float age = 0.3f;        // 0..1 per-repeat saturation + bandwidth loss + subtle hiss
                float wow = 0.2f;        // 0..1 wow/flutter depth (drift + flutter LFOs)
                float diffusion = 0;     // 0..1 allpass smear inside the loop (repeats melt into reverb)
                float width = 1; };      // 0..1 stereo spread of the outputs
void process (const float* inL, const float* inR, float* outL, float* outR, int n);
```
The first repeat arrives at exactly `time` (±1 sample, measured with an impulse at wow 0). The decay per
repeat follows the feedback (−6 dB at feedback 0.5, ±1 dB). Never NaN or blowing up at feedback 1.05.

### 3. `Space.h` — class `Space` (wet output only), FDN reverb + shimmer
```cpp
struct Params { float size = 0.5f;      // 0..1 (room .. hall .. cathedral), scales delay lengths
                float decay = 2.5f;     // RT60 seconds 0.2..20
                float damping = 0.5f;   // 0..1 HF decay faster (frequency-dependent RT)
                float preDelay = 0.02f; // seconds 0..0.25
                float diffusion = 0.7f; // 0..1 input diffusion (allpass cascade)
                float modulation = 0.3f;// 0..1 chorusing of the tail (kills metallic ringing)
                float shimmer = 0;      // 0..1 pitch-shifted feedback amount
                float shimmerInterval = 12; // semitones (+12, +7, +19, -12 ...)
                float lowCut = 150;     // Hz on the input
                float width = 1; };     // 0..1
void process (const float* inL, const float* inR, float* outL, float* outR, int n);
```
8-line FDN with Householder feedback, mutually-prime delay lengths, per-line damping that realises the
requested RT60 (measured RT60 within ±15 % at size 0.5), smooth dense tail without flutter or metallic
ringing (modulated delay taps), decorrelated stereo output. Shimmer: a clean granular pitch shifter
(2+ overlapping Hann grains, ~60–90 ms) inside the feedback path; +12 shifts a 440 Hz tone to 880 Hz
(±0.5 %). Bounded at shimmer 1 + decay 20 s.

### 4. `Motion.h` — class `Motion` (in place on the wet bus)
```cpp
struct Params { float bpm = 120;
                float rateBeats = 1;    // LFO period in beats (1/16 .. 8 bars)
                float pan = 0;          // 0..1 auto-pan depth
                float tremolo = 0;      // 0..1 amplitude modulation depth
                float filter = 0;       // 0..1 tempo-synced filter sweep depth (SVF, resonant but tame)
                float chorus = 0;       // 0..1 stereo ensemble (modulated short delays, width)
                float shape = 0;        // 0 sine .. 1 smoothed square
                float phase = 0; };     // 0..1 transport phase offset
void setTransportBeats (double beatPosition); // optional host sync (phase-lock to the song position)
```
### 5. `MixReady.h` — class `MixReady`
```cpp
struct Params { float amount = 0.5f;    // 0..1 spectral ducking depth (0 = off)
                float envelope = 0.3f;  // 0..1 broadband envelope ducking (classic ducked echo)
                float release = 0.25f; };// seconds
void process (float* wetL, float* wetR, const float* dryL, const float* dryR, int n);
```
6-band Linkwitz-Riley (LR4) split of the wet bus at 150, 400, 1k, 2.5k, 6k Hz; per-band envelopes of
wet and dry (same crossover on the dry reference); wet band gain reduced where the dry band dominates
(up to ~-12 dB at amount 1), fast attack (~5 ms), musical release. Zero latency. With amount 0 and
envelope 0 the bands must sum back flat (magnitude within ±0.1 dB, allpass phase is fine). Crossovers (and
their compensating allpasses, alike) are clamped to 0.45 fs, so 8 and 11.025 kHz stay stable and flat.

### 6. `Analyzer.h` — class `Analyzer` (the Listen assistant) and `Loudness.h` — classes `LoudnessMeter`, `AutoGain`
Analyzer: `push (const float* mono, int n)` on the audio thread (wait-free ring, decimated to ~12 kHz),
`bool analyse (Report&)` on a non-audio thread over the last ~8 s:
```cpp
struct Report { float bpm; float bpmConfidence;          // onset-autocorrelation tempo, 60..190 BPM
                int sourceClass; float classConfidence;  // 0 vocal, 1 drums, 2 bass, 3 keys/pad, 4 guitar, 5 full mix
                float brightness;  // spectral centroid (Hz)
                float crestDb;     // peak-to-RMS
                float onsetsPerSecond;
                float levelDb;     // RMS dBFS
                bool  silent; };
```
Tempo within ±1 BPM (or an exact octave flagged by lower confidence) on synthetic drum loops at 80, 95,
120 and 140 BPM. The classifier must separate the provided synthetic vocal, drum loop, bass line, pad and
full mix in tests (simple robust features: spectral flatness, pitch salience, onset density, centroid,
low-band ratio).
LoudnessMeter: ITU-R BS.1770 K-weighting, 400 ms short-term loudness (LUFS). A 1 kHz sine at -20 dBFS reads
-23.0 LUFS (±0.3). AutoGain: given input and output loudness, produces a smoothed make-up gain (τ ≈ 1.5 s,
clamp ±12 dB, frozen when the input is below -50 LUFS).

## Engine and flavours (owned by the lead)

`CharmEngine` wires the modules and maps MAGIC (0..1) along a flavour's curated trajectory.
`Flavours.h` holds keyframes at MAGIC 0 / 0.25 / 0.5 / 0.75 / 1 for every module parameter, interpolated
with monotone cubic curves. *Variation* perturbs them reproducibly ("Surprise me").

Engine rules (each one is covered by a regression test in `CharmTests` P16 unless noted):

- **Safety knee relative to the dry signal.** The output soft knee only limits what the effect adds on top
  of the dry sample (knee at max(-1 dBFS, |dry|)), so MAGIC 0 is an identity at any level, including hot
  float signals above 0 dBFS.
- **Fixed-time smoothing.** Every engine gain, width and send moves over 20 ms (or the block, if longer),
  whatever the host buffer size. Tone glides (τ = 20 ms, shelf coefficients every 16 samples). The first block
  after prepare / reset starts the Output trim, auto gain and dry width at their targets (no glide from unity).
- **Finite output.** The output stage maps a non-finite sample to 0 (last line of defence downstream) and
  counts it (`CharmEngine::repairedSamples()`, `CharmAudioProcessor::getRepairedSampleCount()`). A NaN / inf
  burst at the input leaves as silence and poisons no module. Since the repair (and the knee) would also keep a
  diverging module "finite and <= 0 dBFS", the suites require the count to stay 0 (P2, P13, P14,
  `charm_engine_test`), and the low-rate sweeps also require the output level to stay within 1.5 dB of the input.
- **Echo folding.** Beat-synced echoes longer than 2 s fold down by octaves, both sides by the same factor
  (the L/R rhythm is kept), with hysteresis (unfold below 1.8 s).
- **THROW.** The send is pushed while held; the return and extra feedback stay open so the phrase rings out,
  and new input is normalised by that open return, so the next phrase is not thrown too. Free-time flavours
  (Wide's Haas line) throw into the Space instead, with a longer decay while it rings. It is momentary:
  session state stores it released (as presets do).
- **Variation is a seed.** It is quantised to the displayed index (#1..#999): one number is one sound.
- **Untrusted values.** Session state, presets and automation are sanitised (NaN/inf replaced, ranges
  clamped) before they reach the DSP.
- **Real-time resets.** Engaging bypass drops the engine state in microseconds; the delay memory (up to
  ~6 MB at 192 kHz) is zeroed in bounded slices over the following bypassed blocks. Host `reset()` clears
  all tails.
- **Undo** records the user's own edits only (UI gestures, Listen, Surprise, preset loads), never host
  automation, THROW or bypass. A restored session clears it (posted to the message thread when the host
  restores on another thread).
- **Listen** adopts the tempo it detected only when the host delivered none in the last block (no playhead,
  no BPM, Sync off, standalone); a Cancel (or a new Listen) during an analysis drops that analysis' result.
  (Covered in `CharmTests` P12.)
