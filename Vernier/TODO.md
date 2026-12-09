# VERNIER: status and remaining work

Hand-off file for whoever (person or agent) picks the work up. Keep it current: tick items off, add what you
find. Rules for working on the code are in `CLAUDE.md` next to this file.

## Where things stand (2026-12-09)

- Branch `ccr-eef3d3a4-rcd8bk`. The last commits are work-in-progress snapshots marked `[skip ci]`: CI has not
  run on them.
- **HEAD (cf5c933) does not compile.** A UX round was cut off mid-way. Its edits to `Source/ui/EqDisplay.h`,
  `Source/ui/BandModel.h` and `Source/ui/Controls.h` declare things `EqDisplay.cpp` does not define yet. The first
  error is `EqDisplay.cpp:904: no declaration matches 'void EqDisplay::nudgeSelected(double, double)'` (the header
  now has a third `noteStep` argument). See step 0.
- **203c602 is the last state that builds.** On it, the full `VernierTests` suite passed 109 of 109.
  - The unit tests passed 8 of 8 and the host validator had 0 failures out of 6417 checks, both last run at
    0a242d6.
  - The engine changes listed under step 1 were already in 203c602 when the 109 tests passed. They have no
    tests of their own yet.

### Done

- **DSP modules:** all reviewed adversarially, fixed, and covered by unit tests (`Tests/unit`).
  - FilterDesign (82/82), FirEngine, Dynamics, Analyzer (106/106), CurveFit (67/67) and InstanceRegistry.
- **Processor review:**
  - P1: mode changes fade out, wait out the new latency, then fade in (`SwapPhase` in PluginProcessor).
  - P2: a discrete change undone within its fade no longer leaves the band faded out.
  - P3–P7 and P9 are fixed. P8 and P10 were rejected by the verifier.
- **Engine integration:**
  - E1: FIR targets follow band fades (`committedMix`).
  - E8 is the same issue as P1.
- **UI review U1–U18 is fixed, with tests in groups VC and VG.**
  - Typed table values are normalised once, and the entry commits on Return, focus loss or a click elsewhere.
  - A drag makes one host gesture per parameter it moves.
  - Pressing or releasing Shift mid-drag re-anchors the drag instead of jumping.
  - The analyser menu ids no longer overlap, and settings are sanitised.
  - Solo ends with its band, on editor close, on restoreSound and on setStateInformation.
  - Resonance markers hide while a cut sits on them.
  - Sketch keeps L/R/M/S, dynamic and disabled bands.
  - Selection drops bands that are gone.
  - A negative gain scale drags the right way.
  - Closing the editor mid-drag ends the drag.
  - AUTO threshold is one gesture.
  - Escape leaves sketch mode and turns the key off.
  - Menus open at the target and use the VERNIER look.
  - Wheel and arrow runs coalesce into one undo step (`ParamUndo::endCompound` with `continueLast`).
  - UI state is held by the processor under a lock; the editor never writes `apvts.state`.
- **Engine code is written but has no tests yet (step 1):** E2, E5, E6, E9, E12, E13, E14, E15, and the parser
  half of X2.

---

## Step 0: get a tree that builds

Finish the cut-off UX edits (recommended), or put the three files back with
`git checkout 203c602 -- Vernier/Source/ui/EqDisplay.h Vernier/Source/ui/BandModel.h Vernier/Source/ui/Controls.h`
and redo step 3 from scratch.

What the partial edits already contain (`git show cf5c933`):

- **`BandModel.h`:**
  - `effectiveGain (band, gainScale, extraGainDb)` caps the effective gain at ±30 dB (E12 UI).
  - The band curve uses it.
- **`EqDisplay.h`** declares the following, none of which is implemented in `EqDisplay.cpp` yet:
  - Audition while dragging (X5): `setAuditionOnDrag`, `getAuditionOnDrag`, `onAuditionOnDragChanged`,
    `startAudition`, `endAudition`, and the members `auditioned` and `soloBeforeAudition`.
  - Piano roll (X14): `setPianoRoll`, `getPianoRoll`, `drawKeyboard`, and `nudgeSelected (freqFactor, gainDelta,
    noteStep)` with semitone steps.
  - Multi-band menu (X4): `applyBandMenu (clicked, bands, result)`.
  - Sketch notices (X3): `showNotice`, `readoutText`, `notice`, `noticeUntil`.
  - Live curves drawn only where the band acts (X6): `curvePoint`, `activePath`.
  - The class comment already describes the intended behaviour.
- **`Controls.h`:**
  - A helper that tells whether typed text names a value at all (X2 UI).
  - Knob detents with snap (X15).
  - `onEditStart`, `onEdited` and `onEditEnd` hooks; `setStepsJoin`.
  - A disabled knob draws dimmed and ignores input.
  - A hold-or-click text key with `onPress` and `onRelease (held)`, `kHoldMs = 300`, for the momentary SOLO (X5).
  - `setLit` and `isLit` on the LED key.

---

## Step 1: tests for the engine fixes that are already in the code

Each needs a regression test in the matching group of `Tests/VernierTests.cpp`: V3 for responses, V4/V6 for
dynamics, V5 for output, V8 for CPU and robustness, V7 for text and state. Check that each test fails on 0a242d6
and passes now. Then run the full suite, `ctest -R unit_` and the host validator.

- **E2**, kernel longer than FirEngine allows:
  - Before: at 176.4 and 192 kHz in Linear Maximum (and at 352.8 and 384 kHz in Very High and Maximum), every
    band played an octave high. A +12 dB bell at 1 kHz measured +0.43 dB at 1 kHz and +11.99 dB at 2 kHz.
  - Now: `firKernelLength` is capped at `kMaxFirKernel` (65536), and `buildGridTables` uses
    `fir->kernelLength()`.
  - Test: at 192 kHz, Linear Maximum and Very High, a 1 kHz bell lands at 1 kHz.
- **E15**, Natural Phase kernel raised from 8192 to 16384 at 48 kHz:
  - The reasons for not using 32768 are in the comment in `firKernelLength`: design time against the 21 ms commit
    interval, and CPU.
  - Test: in Natural, a 30 Hz +12 dB Q 4 bell is within 0.35 dB (it was 1 dB short).
- **E14**, pan on a mono instance:
  - Before: pan +1 on a 1-channel engine gave silence, and +0.5 gave −6 dB.
  - Now: pan is ignored when `ch == 1`.
  - Test: a mono engine with pan ±1 keeps its level.
- **E13**, Auto Gain recomputed every 10 ms:
  - Now: `AutoGainInputs::take` re-evaluates only when an input changed.
  - Test idea, a V8 CPU gate: 24 flat tilts, auto gain on, 64-sample blocks. Before, the worst block was 1.9 ms
    against a 1.33 ms period.
- **E12**, effective gain:
  - Now: `effectiveGain` is capped at ±`dsp::kMaxGainDb` (30), and the dead ±60 clamp is gone.
  - Test: +20 dB at 200 % gain scale measures +30 dB, and −12 dB with a −30 dB dynamic range bottoms at −30 dB.
- **E6**, dynamics on shapes without gain:
  - Now: low cut, high cut, notch and band pass are static whatever the Dyn switch says. Telemetry reports an
    offset of 0 and a level of −120.
  - Test: output with Dyn on equals output with Dyn off, and telemetry stays at 0 / −120.
- **E9**, Dyn switched off while the band is acting:
  - Before: the gain snapped from −12 to 0 dB within 2 ms.
  - Now: the detector runs on with range 0, so the offset returns at the release / range glide.
  - Test: the largest per-block gain step after the switch is no bigger than a normal glide.
- **E5**, solo:
  - Before: un-soloing jumped straight from the audition to the full mix (a 0.5 step on a 0.5-peak sine), and the
    audition ignored a shape change.
  - Now: the audition fades out over 20 ms on its last design and state, then swaps, then fades in.
    `soloSpec.shape` is compared as well.
  - Test: un-solo with no step above the sine's own step. A bell changed to a low cut while soloed auditions the
    low cut: about 0 dB at 8 kHz, where the bell's band-pass audition gave −18.8 dB.
- **X2 parser** (`Source/Params.h`, `textdetail::readNumber` / `readNote`, `freqFromText`, `firstNumber`):
  - Cases that must hold:

    | Input | Result |
    | --- | --- |
    | `+2,25 dB` | 2.25 |
    | `-1,5` | −1.5 |
    | `0,7` | 0.7 |
    | `1,5 kHz` | 1500 |
    | `1.5k` | 1500 |
    | `2k5` | 2500 |
    | `1500 Hz` | 1500 |
    | `A4` | 440 |
    | `C#3` | 138.59 |
    | `Eb2` | 77.78 |
    | `A4 +12c` | 443.06 |
    | `4:1` | 4 |
    | `−3` (U+2212 minus) | −3 |

  - Text with no number gives 0 from `firstNumber`. The UI must then keep the old value (X2 UI, step 3).

---

## Step 2: remaining engine findings

All of these are in `Source/dsp/EqEngine.h` and, unless noted, apply to the FIR modes (Natural and Linear).
Do E4 first: E11 depends on it.

### E4 (major): every moving band rebuilds its FIR target on every host block

- **Problem:**
  - `refreshGrid` runs every block, and only dynamic bands with an unchanged frequency wait for `due`.
  - Any static band whose `s.cur` moved re-evaluates 2048 grid points per block. During a gain-scale glide that
    is every band.
  - The commit that uses the result is rate-limited to about one per 21 ms anyway.
- **Measured** at 256-sample blocks, 48 kHz (period 5.33 ms):
  - Dragging one Flat Tilt: average 2.8 ms, worst 6.5 ms.
  - Gain-scale automation over 24 bells: about 4.2 ms average.
  - Gain-scale automation over 24 96 dB/oct shelves: 10.3 ms average.
  - Gain-scale automation over 24 Flat Tilts: 65 ms average, 98 ms worst.
- **Fix:**
  - Gate every band's grid recompute on the commit slot (the same `allowDynamic` test for static bands), so grids
    are evaluated at most once per commit.
  - Add a FilterDesign entry point that builds a band's analog cascade once and evaluates a whole frequency array,
    instead of calling `analogResponse` / `linearPhaseMagnitude` per point.
  - Cap the work per block: refresh at most K bands per block, round-robin, and commit when all dirty bands are
    done.
- **Test:** a V8 CPU gate. Gain scale automated over 24 shelves in Linear High at 64-sample blocks, every block
  under its period (scaled by `AUDIOQ_CPU_GATE_SCALE`).

### E11 (minor): the FIR target is sampled on a 2048-point log grid from 1 Hz

- **Problem:**
  - Grid spacing is 1/141 octave, which is coarser than Linear Maximum's bins above about 300 Hz.
  - A Q 40 +24 dB bell peaks 1.2–1.8 dB short.
  - A Q 40 notch reaches only −22 to −36 dB in Natural and Linear Maximum, against −153 dB in Zero Latency.
  - Bins below 1 Hz take the 1 Hz value, so a 30 Hz 6 dB/oct low cut passes DC at −28.7 dB.
- **Fix (after E4):**
  - Give bin 0 the exact 0 Hz response.
  - Near each band's centre (a few bandwidths), evaluate directly at the FIR bins, and keep the log grid
    elsewhere. Raising `kGrid` to about 8192 also works, but costs more.
- **Test:** in V3, the Q 40 bell and notch land within 0.5 dB / below −40 dB in Linear Maximum, and the low cut
  passes DC below −60 dB.

### E3 (major): FIR-mode detectors act `latency` samples too early

- **Problem:**
  - `runDetectors` reads the undelayed input (`dry[]`, `scratchIn[]`), but the kernel acts on output that is
    `latency` samples old.
  - Measured gain on a burst: Zero Latency −11.8 dB, Linear Low −11.7 dB, Linear High −4.5 dB, Linear Maximum
    −0.06 dB.
  - In Linear Maximum the quiet bed 300–50 ms before the burst is ducked by 3.9 dB instead.
- **Fix:**
  - In FIR modes, drive the detectors from latency-aligned input: `alignedDry()` for the internal key, and an
    equivalent delay line (latency + maxBlock) for the external side-chain in `prepareDetectorSources`.
  - Optionally shorten that delay by about one commit interval, to keep a little lookahead.
  - Do NOT delay parameter snapshots: UI edits would lag by up to 341 ms.
- **Test:** in V6, Linear High and Maximum, a dynamic cut lands on the burst and leaves the bed before it
  alone.

### E7 (major): detector routing

- **Problem:**
  - Stereo and Mid bands detect on 0.5·(L+R), and Side bands on 0.5·(L−R), for an external key too.
  - So a Stereo band is deaf to anti-phase content, and 6 dB less sensitive to hard-panned content (−1.47 dB
    against −7.22 dB centred).
  - A Side band never triggers from a mono (1-channel) or centred side-chain. That breaks "duck the side when the
    vocal plays".
- **Fix:**
  - External key: ignore the band's placement except Left and Right. A 1-channel key feeds both channels.
  - Stereo, Mid and Side bands (internal key): linked detection. Filter both channels with the band's detector and
    combine them as max(|yl|, |yr|) or sqrt(0.5·(yl² + yr²)). This needs a second `detState` per band.
  - Left and Right bands keep their own channel.
- **Test:** in V6:
  - A Side band reacts to a mono and to a centred key.
  - A Stereo band reacts to L = −R content.
  - Hard-left content triggers the same as centred content.

### E10 (minor): band fades

- **Problem:**
  - `runBand` holds `s.mix` constant per 32-sample control step, a 15-step staircase. During a +24 dB shelf
    toggle this gives a 1.5 kHz buzz at −38 dBFS, against −81 dBFS with a per-sample ramp.
  - Shape, slope and placement changes fade the band through bypass (about 20 ms). Changing a 100 Hz low cut from
    48 to 72 dB/oct lets 40 Hz through at −3.9 dB (from −63.7 dB) for that time.
- **Fix:**
  - Interpolate mix per sample, from the previous control step's value to the new one.
  - For a shape or slope change with the same placement, use the existing pre-rolled crossfade (`switchDesign`
    with `coefsOld` / `stateOld` and the history pre-roll), going old cascade → new cascade.
  - For a placement change, run old and new placement in parallel for `kCrossfade` samples, if that can be done
    cleanly.
- **Test:** in V3/V8:
  - The toggle spectrum has no control-rate line above −70 dBFS.
  - A slope change on a low cut never lets 40 Hz above −40 dB.

The real-time vs offline bit-identity (V8) and the host validator's "restored instance renders identically"
must still pass after every engine change.

---

## Step 3: UX round (findings X1–X15, plus the UI halves of E6, E12, E14)

The display items live in `EqDisplay.*` and `BandModel.h`. Everything else is in `Controls.h`, `BandTable`,
`BandEditor`, `ToolsPanel`, `HeaderBar`, `OutputPanel`, `PluginEditor` and `PluginProcessor`. Every item gets a
VC/VG-style editor test where it can be tested headless.

- **X1, global solo indicator:** a toolbar key `SOLO n`.
  - It is lit while any band is soloed, from any source, and a click clears the solo.
  - Its tooltip names the band.
  - The clearing paths are already done.
- **X2 UI:** `Knob::commitText` and the BandTable entry keep the old value when the text holds no number and no
  note name. The helper is already in `Controls.h`.
- **X3, Sketch as a correction:**
  - After a sketch, the curve follows the stroke inside the drawn frequency range and is unchanged outside it.
  - Fit `delta = drawn − current main (stereo) curve`, built from the static band curves.
    - Use only `[x0, x1]`, tapered to 0 over about 1/6 octave at both edges, and 0 outside.
    - Divide by the gain scale. Refuse when |gs| < 0.05.
  - Add the fitted bands into free slots with `model.addBand`, without resetting existing bands.
  - If there are too few free slots, add what fits and say so in the readout (`showNotice`).
  - The sketch is one undo step.
  - Keep the U8/U15 behaviour: Escape, a stroke that changes nothing, `onSketchApplied`, `onSketchModeChanged`.
  - EQ Match keeps replacing all bands (its target is the raw input against the reference), but its button should
    say so, e.g. "REPLACE BANDS WITH MATCH".
- **X4, multi-selection:**
  - The band right-click menu applies Shape, Slope, Placement, Enabled, Dynamic and Invert to every selected band
    (skipping where the shape does not use it), in one compound edit such as "Set shape of 3 bands", under a header
    "N BANDS". Solo stays single-band.
  - The band panel shows "BANDS 2, 3, 5", and its knobs edit all selected bands relatively, in one undo step.
    - Frequency and Q change as ratios, gain as an offset, other parameters absolutely.
  - Its DELETE removes all selected bands.
- **X5, audition:**
  - "Audition while dragging" is a tick item in the band menu and the main menu, persisted in the
    processor-owned UI state (`setUiProperty` / `getUiProperty`).
  - With it on, pressing a node solos it until mouse up. The previous solo is restored on mouse up, on Escape and
    in the destructor.
  - The band-panel SOLO key is momentary when held longer than 300 ms; a short click latches.
- **X6, live curves:**
  - Dynamic bands' live curves, and the selected band's curve, are stroked only where the band acts
    (|dB| > 0.05, padded one point).
  - The area between the static and the live curve is shaded in the band colour at low alpha.
  - Today a dynamic band's line runs along 0 dB across the whole display (see the snapshot).
- **X7, resizable height:**
  - Remove the constrainer's fixed aspect ratio. The scale is width / design width, and the height may grow
    (minimum = design height).
  - The extra height goes to the graph. The bottom panels stay anchored to the bottom, and the table and tools
    take their share of the taller graph.
  - Check the layout at 75 %, 100 % and 200 %, and in a tall window.
- **X9, side-chain state:**
  - Under INT/EXT, the band panel shows "no side-chain: keyed by this band" (Theme warn colour) when an EXT band
    has no side-chain connected, and "side-chain silent" when it is connected but silent.
  - The toolbar SC analyser key dims, with the tooltip "no side-chain input", when nothing is connected. The saved
    view flag is unchanged.
- **X10, instance names:**
  - Each instance registers as "VERNIER n" (registry id + 1). That is also the fallback when the host gives no
    track name.
  - "Name this instance..." in the HeaderBar main menu, stored in the UI state and applied when the host gives no
    name.
  - "This track: <name>" at the top of the Match and Collisions panels.
- **X12, labels:**
  - The copy key reads "A > B" or "B > A" by the active slot, with a matching tooltip.
  - The output polarity key reads "POLARITY", not "INVERT", which reads like curve inversion next to GAIN SCALE.
  - The toolbar's display-range caption reads "SCALE".
- **X13, units:**
  - BandTable headers: "THRESH dBFS", "ATT ms", "REL ms", "SLOPE dB/oct".
  - Q shows 2 decimals, as in the panel.
  - "dB" above the display's left scale and "dBFS" above the analyser scale.
  - The panel's gain-change caption uses the caps style of the other captions.
- **X14, piano roll:**
  - "Piano roll" is a tick item in the analyser "..." menu, persisted.
  - With it on, a 10-unit keyboard strip runs along the bottom of the plot, with C labels.
  - Ctrl+Alt node drags snap to semitones; check the modifier map first, since Alt is Q and Shift is fine.
  - Ctrl+Left / Right nudge to the next semitone.
- **X15, GAIN SCALE detents:**
  - The knob's 100 % sits at about 1:30 with no mark. Draw detents at 0 % and 100 % as major ticks.
  - Dragging snaps to 100 % within ±2 %, unless Shift is held.
- **E6 UI:**
  - For low cut, high cut, notch and band pass, the Dyn key and the dynamic controls are disabled or dimmed, in the
    band panel and the table, with a tooltip saying why.
  - README already says "any bell, shelf or tilt".
- **E12 UI:**
  - Nodes and the dynamic range bar are drawn at the effective gain, capped at ±30 dB (`BandModel::effectiveGain`
    is ready).
  - The hover readout says when a band is capped.
- **E14 UI:** the output PAN knob is disabled, with a tooltip, when the main bus is mono.

After this round, update README's feature list and DESIGN.md's UI section with what it added:
- sketch as correction
- audition while dragging
- piano roll
- resizable height
- multi-band edits
- instance names
- the solo key

---

## Step 4: finish

1. Render the snapshots and look at every one at 75, 100, 150 and 200 % scale. Use
   `VERNIER_SNAPSHOT_DIR=<dir>` with the V9 group.
   - Check for overlaps, clipped text, misaligned elements, and controls that look enabled but are not.
   - Check that every state is readable, including a tall window, the table, MATCH, COLLISIONS, a multi-selection,
     a solo, the piano roll and a mono bus.
2. Run a fresh independent review round: processor/state, engine, UI logic, UX.
   - Have a second reviewer verify each finding before fixing it.
   - Repeat until a round comes back with nothing confirmed.
3. Check that README's numbers and claims still match the code.
4. Make a final commit without `[skip ci]`, then get CI green on Linux and Windows.
   - The workflow is `.github/workflows/vernier.yml`: unit tests, the processor suite, the host validator, and
     pluginval at strictness 10 on Linux.

## Known, accepted trade-offs (do not re-chase)

- **Motion design:** while a band moves, the closed-form design can be off by up to 0.54 dB below fs/4 (a wide,
  low-Q, 48 dB/oct bell at 44.1 kHz). The refined design that takes over at rest meets 0.1 dB.
- **Fast 4 → 20 kHz glides:** shelves and the high cut leave artefacts at −74 to −80 dBFS, from the 32-sample
  control rate. They fall 4–5 dB per halving of the control period.
- **Refined designs:** the worst case is about 2.5 ms and 64 KB of stack, so they run on the RefineWorker, never on
  the audio thread except the late-fallback path.
- **Natural kernel:** 16384, not 32768, at 48 kHz (see E15).
- **Automation timing:** in FIR modes automation acts `latency` early, like most linear-phase EQs. Only the
  detectors are aligned (E3).
