# Working on VERNIER

VERNIER is an original 24-band dynamic EQ by Szunio, part of the AudioQ family. The target is the feature set of
the flagship EQs, made clearer.

**Start with `TODO.md`.** It describes the current state, what is broken, and the remaining work in order. Keep
it current: when you finish an item, move it to the done list. `DESIGN.md` describes the parameters, the DSP
modules and the UI, and `README.md` the user-facing features.

## Scope

- Work only in `Vernier/` and `.github/workflows/vernier.yml`.
- Leave the original AudioQ sampler at the repository root alone (`Source/`, `AudioQ.jucer`, `CMakeLists.txt`),
  as well as `Charm/` and `Gobo/`.
- Keep it original:
  - No other product's name, branding or look in code, UI, docs or presets.
  - Use VERNIER's own flat vector style and `Theme` colours, with caps captions.
  - No glows, no icons in pills, nothing that looks generated.

## Build and test

```
cmake -S Vernier -B Vernier/build -DCMAKE_BUILD_TYPE=Release      # fetches JUCE 8.0.10, or -DJUCE_DIR=...
cmake --build Vernier/build --config Release --parallel 4

ctest --test-dir Vernier/build -R unit_                           # DSP unit tests (8)
Vernier/build/VernierTests_artefacts/Release/VernierTests         # processor + editor suite
Vernier/build/VernierTests_artefacts/Release/VernierTests V3      # one group: V1-V9, VC, VG (VD/VE diagnostics)
Vernier/build/VernierHostValidator_artefacts/Release/VernierHostValidator \
    Vernier/build/Vernier_artefacts/Release/VST3/VERNIER.vst3      # loads the VST3 like a host
```

- On headless Linux, prefix the editor-using commands with `xvfb-run -a`.
- Environment variables:
  - `VERNIER_SNAPSHOT_DIR=<dir>` makes the V9 group render the editor to PNGs.
  - `VERNIER_FUZZ_SEED=<n>` picks the fuzz seed.
  - `AUDIOQ_CPU_GATE_SCALE=1..4` loosens the CPU gates on a busy machine.

## The bar for a change

- Zero compiler warnings. JUCE's recommended warning flags are on.
- Every fix needs a regression test that fails before the fix and passes after it: VernierTests groups, or
  `Tests/unit` for a DSP module.
- Before a commit that CI should see, the full VernierTests suite, `ctest -R unit_` and the host validator all
  pass.
- Comments say *why*. No dead code.

## Invariants the tests guard

Do not break these:

- **Audio thread:** no allocation, no locks, no unbounded work.
  - Refined filter designs run on the RefineWorker. The audio thread designs in place only when the worker is
    late.
- **Determinism:** a real-time render is bit-identical to an offline render (V8). The switch to a refined design
  happens at a deterministic sample (`refineDue`).
- **State:**
  - A restored instance renders identically, which the host validator checks.
  - Every PARAM is stored with both "norm" and "raw".
  - Saving state is safe from any thread.
- **Gestures:** one host gesture per parameter per edit. A drag touches only the parameters it moves.
- **Undo:** one undo step per user edit, with a clear name.
  - Runs of wheel notches or arrow presses fold into one step (`ParamUndo::endCompound` with `continueLast`).
- **UI state:** it lives in the processor under a lock (`setUiProperty` / `getUiProperty`). The editor never
  writes `apvts.state`.
- **Solo:** it ends whenever its band goes away (`BandModel::resetBand`), when the editor closes, and on
  restoreSound and setStateInformation.

## Commits

- Short, descriptive messages prefixed `VERNIER:`.
- Mark work-in-progress snapshots `[skip ci]`. The last commit of a finished round goes without it, so CI runs:
  Linux and Windows, plus pluginval at strictness 10 on Linux.

## Several agents at once

- Split the work by file ownership.
- Edit shared files (e.g. `Tests/VernierTests.cpp`, `PluginProcessor.*`) only with exact-string edits, never with
  a script that rewrites the whole file.
- Serialise builds in the shared build directory, e.g. with `flock`.
- Have every finding verified by a second agent before it is fixed.
