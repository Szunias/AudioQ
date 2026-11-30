# GOBO

**Learn the bleed. Subtract it. Keep the take.**

GOBO is a real-time, reference-based **bleed canceller** (VST3 / AU / Standalone, built with JUCE). If the
sound that is bleeding into your mic exists as its own track, such as the beat you played on the monitors,
the click in your headphones, a wedge feed or the other podcast host's mic, GOBO learns the exact acoustic
path from that track into the mic and **subtracts a prediction of the bleed, in phase, live in the DAW**.

A gobo is the movable isolation panel you put between sources in a studio. This one is virtual and works
after the fact.

- **It identifies the bleed; it does not guess it.** The bleed source goes to the sidechain. A partitioned
  frequency-domain Kalman filter estimates the path (delay, polarity, gain, speaker, room and mic colouration)
  and the linear prediction is subtracted. The wanted source keeps its phase and its transients.
- **Partial removal is exact.** "Bleed −9 dB" is linear rebalancing with no gating or masking artefacts.
- **You can see what it does.** The learned path is shown as an impulse response with delay, distance,
  polarity and RT60. The dB actually removed and a per-band *linear ceiling* are on screen at all times.
  **Export IR** writes the learned path as a 32-bit float WAV. Time zero is the moment the reference sounds, with
  the lookahead removed and the reference offset added, so a convolver reproduces the bleed at its real delay.
- **It is never worse than the input.** A guard rolls back a diverging model, and a per-band clamp keeps the
  output at or below the input.

## How it works

```
mic ──[delay 10 ms]────────────────┬─► Kalman canceller ─► e = mic − ŷ ─► post stage ─► out
ref ──[delay 10 ms − LA + offset]──┘        │ learns h               (WOLA, perfect reconstruction)
                                            └─ ŷ = h * ref           L = M − α·Ŷ   exact subtraction
                                                                     O = G·L       optional residual stage
```

1. **Linear canceller.** Overlap-save partitioned-block frequency-domain adaptive filter with a diagonal
   Kalman update (Enzner & Vary; Kuech et al.). The step size is never hand-tuned: it is large while the
   model is uncertain and only the reference sounds, and it collapses on its own when the singer or talker
   dominates. That is what makes it robust to double talk. Mono-sum and dual (2-input MISO) reference
   topologies are supported, with exact coefficient mapping when **Auto** switches between them.
2. **Never-worse protection.** In Track mode, snapshot rollback if the error ever exceeds the input. In Hold
   mode, a subtraction gate. In every mode, a per-ERB-band output ≤ input clamp.
3. **Residual suppressor (optional).** Estimates what the linear stage could not remove. It uses a
   regression of residual power on model power, computed only on bleed-dominant frames so the performer does
   not bias it, plus a late-tail term that extends the learned path's measured decay beyond the model length.
   It applies only attenuation, with an onset-adaptive release so syllable starts are not clipped. At
   Residual 0 the plugin is strictly linear.
4. **Constant latency.** About 31 ms at 44.1 to 192 kHz (1504 samples at 48 kHz). It never changes with any
   control, and bypass is latency-compensated.

## Quick start

1. Put GOBO on the **mic track**.
2. Send the **bleed source** (beat, click, other mic) to GOBO's **sidechain**, unprocessed and exactly as
   played. Pre-fader or post-fader both work.
3. Press play. In **Track** mode (the default) GOBO learns continuously and keeps improving while the
   performer is present. Use **Learn → Hold** only when you want to freeze a path, for example a static room
   with very sparse material.

| DAW | Sidechain routing |
|---|---|
| Reaper | Track channels 3/4 → GOBO's sidechain pins |
| Ableton Live | *Sidechain* dropdown in the device header |
| FL Studio | Route the bleed track to the mixer insert's sidechain |
| Bitwig | Sidechain selector in the device |
| Cubase / Nuendo | Activate side-chain, then route the bleed track to it |
| Logic (AU) | Sidechain menu in the plugin header |
| Standalone | Device inputs 1–2 = mic, 3–4 = reference |

If the DAW recorded the take with a **record-offset error** (the bleed is hundreds of ms away from the
reference), you usually don't have to do anything. When the reference plays but no clear path appears
within a few seconds, GOBO runs a GCC-PHAT offset search in the background (−10 ms to +500 ms). It then
offers the measured correction ("Found +187.40 ms — Apply"), which sets *Ref Offset* or *Lookahead* for you.
You can also press **Find offset** at any time. GOBO never changes the alignment until you press Apply.

## Controls

| Group | Control | What it does |
|---|---|---|
| Remove | **Reduction** | How far the modelled bleed is turned down. *Full* is complete subtraction; partial values are exact linear rebalancing. |
| | **Residual** | Strength of the residual suppressor (0 % = strictly linear). |
| | **Floor** | Maximum attenuation of the residual stage. It never removes more than *Reduction* asks for. |
| Model | **Adapt** | *Track* (continuous), *Learn* (fast learning, locks into *Hold* at the convergence plateau), *Hold* (frozen path, exact recall). User presets store *Hold* as *Track*: it freezes this session's learned path, which a preset cannot carry. |
| | **Speed** | Tracking speed (20 s to 0.2 s). Raise it for moving performers. |
| | **Path length** | How much of the room's response is modelled (10 to 250 ms). |
| | **Lookahead** | Lets the model reach bleed that arrives *before* the reference (0/1/3/10 ms). Latency does not change. Presets can lengthen it but never shorten it, so a measured alignment survives a preset change. |
| | **Ref Offset** | Extra reference delay for record-offset errors (0 to 500 ms); usually set by *Find offset*. |
| | **Reference** | *Auto* (mono-sum, promoted to dual when the stereo reference is decorrelated or out of phase, where a mono sum would cancel), *Mono sum*, *Dual*. |
| | **Source** | *Playback* (electrical reference) or *Close mic* (acoustic cross-bleed: adds causality and proximity constraints). |
| | **Proximity** | Close mic only: the maximum per-band path gain. |
| | **Focus** | Cancel only part of the spectrum (for example a click above 400 Hz). |
| | **Ref gate** | Adaptation pauses when the reference is below this level. |
| Output | **Listen** | *Output*, *Removed* (exact delta), *Model* (what GOBO thinks the bleed is), *Input* (level-matched, for a fair A/B). |
| | **Mix / Output** | Latency-aligned dry/wet and output trim. |

At **Reduction 0 dB** GOBO becomes a measurement tool: the output nulls with the input while it keeps
showing the path, delay, polarity and RT60.

The panel follows the same rules as CHARM: light comes only from lamps that mean something. Amber marks the bleed
and the model, cyan the cleaned output, red only GUARD and a missing reference. An engaged key (LEARN, HOLD) is lit,
never a solid slab, and every control shares the same corners.

## Measured results (honest numbers)

All numbers come from the automated suite (`GoboTests`) and the render harness (`GoboRender`). Both use
deterministic synthetic signals and known acoustic paths, at 48 kHz with 512-sample blocks.

**Render harness, Track mode**, measured after the first half of each take:

| Scenario | Vocal SDR in → out | Bleed removed | Path readout | CPU (one core) |
|---|---|---|---|---|
| Beat over monitors (stereo beat, room RT60 0.35 s, vocal −3 dB re bleed) | −2.5 → 15.1 dB | 17.6 dB | 4.13 ms (true 4.10), RT60 0.37 s | 1.6 % |
| Headphone click (vocal 20 dB above the bleed) | 20.2 → 30.1 dB | 9.8 dB | 14.00 ms, inverted: **wrong** (true 0.40 ms, see below) | 0.7 % |
| Podcast crosstalk (Close-mic mode) | 13.4 → 27.8 dB | 14.5 dB | 2.60 ms (true 2.60) | 1.0 % |
| 187 ms DAW record offset | −5.8 → 14.9 dB | 20.6 dB | 190.0 ms (true 190.0) | 1.2 % |

**Selected test-suite results** (each one is an asserted pass/fail gate):

- Pink-noise reference: ERLE 53 dB after 1 s and 64 dB at steady state; path misalignment −66 dB.
- Path readout: delay within 0.001 ms and correct polarity for 0.5–40 ms paths; RT60 within 2 %.
- Partial reduction: −6 / −12 / −24 dB reproduced to ±0.01 dB.
- Late reference (2 ms) with 3 ms lookahead: 71 dB. Record offsets of 37 / 187 / 480 / −6 ms found within
  0.02 ms; 74–100 dB removed after *Apply*. The watchdog finds a 187 ms offset on its own, with no user
  action.
- Long room (RT60 0.35 s, 120 ms model): 18 dB linear, 28 dB with the residual stage. With the residual
  stage at 60 %, the vocal's band levels move by only 0.20 dB on average (0.21 dB for rap locked to the 16th
  grid).
- Overdriven monitor (tanh soft-clip): 20.9 dB linear, 25.5 dB with the residual stage.
- Adversarial references (copy or inverse of the target, +20 dB unrelated noise, switching sources): never
  louder than the input by more than 0.5 dB in any 200 ms window.
- Bit-identical output for host block sizes 1 to 4096 and random sizes; zero heap allocations on the audio
  thread; bit-identical session recall in Hold.
- CPU: 1.3 % of one core with default settings; 6.4 % in the worst case (stereo, dual, 250 ms). The CPU and
  repaint gates are the design budget (1.5 % default, 6.7 % worst case, 8 ms full repaint) and measure the
  thread's CPU time (best of three segments), so waiting on a busy machine does not count; shared CI runners
  multiply the gates by AUDIOQ_CPU_GATE_SCALE (1.6).
- Session and routing robustness (T27): dragging Ref Offset away and back in Hold keeps the path
  (60.2 → 59.5 dB); a path learned at 48 kHz is resampled when the session reopens at 96 kHz (24.2 dB in
  the first half second, against 13.8 dB from scratch) and the mode moves to Track; the offset search finds
  a 120 ms offset on a reverberant room (RT60 0.35 s). A/B slots are saved with the session.
- Model changes (T29): switching Reference one block after a Lookahead change keeps the Hold path (57.0 dB,
  was 2.8 dB). Lookahead 10 → 0 ms keeps the room tail (59.3 dB, was 17.4 dB). A path converted between
  44.1 and 48 kHz at the default 3 ms lookahead stays aligned: 54.0 / 71.5 dB in the first half second,
  was 31.2 / 32.3 dB. *Auto* promotes an out-of-phase reference (L = −R) to dual (45.7 dB, was 0 dB).
- Bounded work per callback (T29): Hold entry, the Learn lock, loading a model, re-alignment and the guard
  rollback spread their whole-model work over the next hops (about 8 hops for the default 80 ms model). No
  callback runs more FFTs than a Track callback (before: up to 137 against 9 by default, 408 against 24 in
  the worst case). The worst callback around these events now costs at most about as much as the worst
  Track callback (≤ 1.12×, against 1.4–3.8× before). At 96 kHz with 64-sample blocks the default
  configuration's worst event callback went from 0.68 ms, the whole 0.67 ms period, to 0.18 ms.

**Where it is weaker, stated plainly:**

- **Sparse or tonal references converge more slowly than noise-like ones.** On a deliberately sparse
  synthetic beat (sustained pad, bass, isolated kicks), the linear stage reaches about 17–24 dB, while the
  offline least-squares optimum for the same excitation is about 28–35 dB. The diagonal Kalman approximation
  learns slowly in directions the music barely excites. Dense real-world mixes behave closer to the
  noise-like case.
- **Moving performers.** A singer moving fast (0.2 ms/s, about 7 cm/s) is tracked to about 15 dB median at
  Speed 100 %, and to about 10 dB at the default Speed.
- **A short Learn → Hold pass is not better than Track on music.** Learning keeps improving for tens of
  seconds, so Track is the default.
- **The path readout of a narrowband click is not reliable.** The headphone-click scenario's click is a
  1 / 1.5 kHz tone burst, so the learned response is pinned down only in that band. Above it the path is
  barely constrained, and the vocal (20 dB louder than the bleed) pushes a spurious high-frequency tap at
  about 14 ms there. In Track mode that tap ends up larger than the direct path, so the readout shows
  14.00 ms with inverted polarity instead of 0.40 ms. The readout does not flag it as unclear, because the
  spurious tap is as sharp as a real one. After *Learn → Hold* (learning during the count-in) the readout
  shows 0.40 ms, but the spurious tap is only 0.3 dB smaller, so treat that result as luck too. The
  cancellation itself hardly suffers: 9.8 dB is removed in Track and 10.4 dB after *Learn → Hold*.
  With broadband references (the beat, the podcast talker and the noise tests above) the readout is right.
- **Acoustic cross-bleed** (hi-hat in a snare mic) is a second-tier use. Expect partial reduction, especially
  above about 5 kHz where the coherence between mics is low.
- **Very small buffers at high rates.** A hop's work runs in the callback that completes the hop (512
  samples at 96 kHz). With 64-sample buffers at 96 kHz the worst case (stereo, dual, 250 ms) needs about
  0.9 ms in that callback, more than the 0.67 ms period. Use 128 samples or more there. The default
  configuration needs about a quarter of the period.

## Building

```bash
cmake -S Gobo -B Gobo/build -DCMAKE_BUILD_TYPE=Release      # fetches JUCE 8.0.10
cmake --build Gobo/build --config Release --target Gobo_VST3 Gobo_Standalone
```

Pass `-DJUCE_DIR=/path/to/JUCE` to use a local JUCE checkout instead. Artefacts are written to
`Gobo/build/Gobo_artefacts/Release/` (VST3, Standalone, and AU on macOS).

## Testing

```bash
cmake --build Gobo/build --config Release --target GoboTests GoboHostValidator GoboRender
Gobo/build/GoboTests_artefacts/Release/GoboTests            # measured DSP + processor + GUI checks (xvfb-run on Linux)
Gobo/build/GoboHostValidator_artefacts/Release/GoboHostValidator Gobo/build/Gobo_artefacts/Release/VST3/GOBO.vst3
Gobo/build/GoboRender_artefacts/Release/GoboRender --out demo   # golden scenarios -> WAV + metrics.json
```

- **GoboTests** drives the real `AudioProcessor`. Its checks cover convergence, identification, double
  talk, partial reduction, late references, path readout, block-size and sample-rate invariance, the
  never-worse guarantees, the soak test, real-time safety (an allocation counter, and an FFT counter that
  bounds the work per callback), state recall, CPU, nonlinear speakers, moving performers, Auto reference
  mode, the offset finder, the delta/mix identities and GUI rendering time.
- **GoboHostValidator** loads the built VST3 the way a DAW does. It checks every sample rate × block size
  combination, random block sizes, parameter fuzzing with concurrent automation, state round trip, bypass
  latency, sidechain layouts, the realtime factor and the editor.
- CI (`.github/workflows/gobo.yml`) builds on Linux, Windows and macOS, runs both, and runs **pluginval at
  strictness 10**.
- The DSP core and processor went through an adversarial multi-agent review (four lenses: DSP correctness,
  real-time threading, host/state handling, numerics; every finding independently verified before it was
  accepted). All 14 confirmed findings are fixed and covered by tests, for example: a second Lookahead /
  Ref Offset change during a re-alignment shifted filters twice; a model snapshot from a previous sample rate
  could be read past its buffer; the local-source estimates froze in Hold, which switched the residual
  stage off exactly while the performer played; a fresh Learn pass could be flipped straight back to Hold.

- A second audit (presets, undo, session state, test hygiene) is covered by T28: a preset never shortens a
  measured Lookahead, user presets store *Hold* as *Track*, the loaded preset is kept by identity (sessions, A/B
  slots, deletes, Save never silently overwrites another preset), every user action is one undo step, a corrupt
  model header is rejected before anything is allocated, and the test noise is identical on every platform.
- A third audit (DSP) is covered by T29. A Reference change during a re-alignment waits for the sweep to
  finish. A shorter Lookahead shrinks the window only after the shift. Model conversion resamples in
  true-delay time, so the sub-sample rounding of the lookahead at the two rates no longer misaligns the path.
  *Auto* also promotes when the mono sum would cancel. Whole-model work is spread over hops.

Current status (AUDIOQ_CPU_GATE_SCALE=1.6, as in CI): GoboTests 130/130 (128/128 with `--quick`),
GoboHostValidator 340/340.

## Source layout

```
Gobo/Source/dsp/BleedCanceller.h   partitioned frequency-domain Kalman canceller
Gobo/Source/dsp/GoboEngine.h       complete signal path, guards, residual stage, telemetry
Gobo/Source/dsp/RealFFT.h          half-size complex real FFT (~4x faster than JUCE's fallback)
Gobo/Source/dsp/OffsetFinder.h     GCC-PHAT record-offset finder
Gobo/Source/dsp/PathAnalysis.h     delay / distance / polarity / RT60 readout
Gobo/Source/ui/                    vector UI: path, spectrum, timeline, model panel, controls
Gobo/Tests/                        GoboTests, HostValidator, synthetic signals
Gobo/Tools/                        GoboRender harness, fast syntax checker
```

## License

MIT. See [LICENSE](../LICENSE).
