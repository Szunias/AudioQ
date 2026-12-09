# VERNIER

**A precision equaliser you can read.** 24 bands, analog-matched zero-latency filters, natural and linear
phase, dynamic EQ, mid/side and left/right per band, an analyser that marks resonances, EQ match, and a view
of where your track collides with the others. VST3, AU (macOS) and standalone, by Szunio.

## What it does

- **24 bands**, each a Bell, Low / High Shelf, Low / High Cut, Notch, Band Pass, Tilt Shelf or Flat Tilt.
  Slopes from 6 to 96 dB/oct and Brickwall. 10 Hz - 30 kHz, +-30 dB, Q 0.025 - 40.
- **Three ways to process**:
  - *Zero Latency*: analog-matched filters. A bell near 20 kHz keeps the shape it would have in an analog
    circuit instead of being squeezed toward Nyquist (no "cramping"), with no delay. While you move a band it
    runs the closed-form matched design, which follows any modulation without clicks. When it comes to rest, a
    numerical fit to the analog curve, made on a background thread, fades in over 64 samples. The audio thread
    never waits for a fit. Bands set above Nyquist (up to 30 kHz) keep their analog tail in the audible range.
  - *Natural Phase*: the analog filters' magnitude and phase, as an FIR with a few milliseconds of latency.
  - *Linear Phase* (Low, Medium, High, Very High, Maximum): no phase shift at all; more resolution in the
    lows costs more latency. The header shows the latency of the current mode in milliseconds.
- **Dynamic EQ on any bell, shelf or tilt**: threshold, range (cut or boost), ratio, attack, release, above or
  below the threshold, from the band's own frequencies or an external side-chain. The display shows the range
  and where the band is right now; the band panel shows the detector level against the threshold. **AUTO**
  sets the threshold for you: play the track while it is lit and the threshold settles where only the louder
  moments of that band cross it (or only the quieter ones, in BELOW mode). Setting the threshold yourself (the
  THRESH knob, the table) ends the learn there.
- **Placement per band**: Stereo, Left, Right, Mid or Side. Bands in other placements draw their own dashed
  curve, labelled L / R / M / S.
- **Analyser**: input (filled), output (line) and side-chain, range, speed, resolution, tilt, freeze and peak
  hold. **Resonance markers** point at the narrow peaks that stand out of the spectrum; click one and VERNIER
  drops a cut on it, or drag from it to place the new band yourself.
- **EQ Match**: learn this track and a reference (the side-chain or another VERNIER instance), choose amount,
  smoothing and number of bands, apply.
- **Sketch**: draw the curve you want; VERNIER fits bands to it.
- **Collisions**: pick another track that runs VERNIER; the display marks in red where the two mask each
  other, and CARVE drops a gentle cut where it is worst.
- **Band table**: every band and every setting in one list, editable in place, with each dynamic band's live
  gain change.
- **Output**: gain scale (negative values invert the curve), output level and pan, auto gain (from the static
  curve of the tonal bands, so it never pumps with the dynamics and a cut never turns the rest up; at most
  +-24 dB), polarity, **delta** (hear only what the EQ adds or removes),
  solo per band, bypass with the same latency as the processed signal.
- Presets (factory and user), A / B with copy, undo / redo of your own edits, resizable interface 75 - 200 %.

## Using the display

- Double-click empty space: a new band (a cut when you click near the ends of the range).
- Drag a band: frequency and gain (Shift: fine; Alt: Q). On cuts, notches and band passes the vertical drag
  is Q. Wheel: Q. Double-click a band: on / off. Right-click: shape, slope, placement, dynamic, solo, delete.
- Drag across empty space to select several bands, then move them together. Ctrl / Cmd-click adds or removes
  a band from the selection.
- Keys: arrows move the selected band (Shift: fine), Delete removes it, S solos it, Escape deselects,
  Ctrl / Cmd + A selects all.
- The readout at the top left shows the frequency, the note, the EQ gain and the analyser level under the
  mouse, or the hovered band's settings.

## Building

Requirements: CMake 3.22+, a C++17 compiler; on Linux the usual JUCE dependencies
(`libasound2-dev libx11-dev libxrandr-dev libxinerama-dev libxcursor-dev libxcomposite-dev libfreetype-dev libfontconfig1-dev`).

```
cmake -S Vernier -B Vernier/build -DCMAKE_BUILD_TYPE=Release        # fetches JUCE 8.0.10
cmake --build Vernier/build --config Release --parallel 4
```

Pass `-DJUCE_DIR=/path/to/JUCE` to use a local checkout. Targets: `Vernier_VST3`, `Vernier_AU` (macOS),
`Vernier_Standalone`, `VernierTests`, `VernierHostValidator` and one `vernier_<module>_test` per DSP module.

The panel's typeface is embedded: a subset of [Inter](https://github.com/rsms/inter) 4.0 with tabular figures
(`Resources/fonts`, SIL Open Font License 1.1).

## Testing

- `ctest --test-dir Vernier/build -R unit_`: the DSP unit tests (filter design accuracy and stability, the FIR
  engine, dynamics, analyser calibration, curve fitting, the instance registry).
- `xvfb-run -a Vernier/build/VernierTests_artefacts/Release/VernierTests`: the processor suite (every shape
  measured through the plugin, latency of every mode, placements, bypass, delta, solo, gain scale, auto gain,
  dynamics and side-chain, state, presets, A / B, robustness, CPU, editor snapshots).
- `VernierHostValidator path/to/VERNIER.vst3`: loads the VST3 like a host and runs the pluginval-style checks.
- CI builds and runs the unit tests and the processor suite on Linux and Windows; on Linux it also runs the
  host validator and pluginval at strictness 10.

See `DESIGN.md` for the parameters and the DSP modules.
