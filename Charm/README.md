# CHARM

**One knob. It listens first.**

CHARM is a creative multi-effect for vocals, guitars, keys, drums and whole mixes. One big **MAGIC** knob moves
analog-style drive, tape echo, a lush reverb with shimmer, tempo-locked motion and stereo width along a curated path,
the *flavour*. Three things make it more than a macro knob:

1. **Listen.** Press it while your track plays. CHARM analyses the audio (what the source is, its tempo, brightness and
   density) and sets itself up: flavour, MAGIC amount, tone and ducking, the original variation, and the tempo when
   there is no host tempo and the detected one is reliable.
   The panel shows the detected source, the input level and what Listen set (a row dims once you change that
   control), with one line on why. One undo step takes you back.
2. **Mix-ready by design.** The effect is ducked out of the way of the dry signal: a six-band, zero-latency spectral
   ducker keeps echoes and reverb out of the frequencies the source is using right now, and they bloom in the gaps.
   The **Mix-Ready** control sets how polite it is.
3. **Loudness-matched.** Auto gain (ITU-R BS.1770 loudness) keeps the perceived level constant while you turn MAGIC,
   so you judge the sound and not the volume.

Zero latency. All six flavours are transparent at MAGIC 0.

## Flavours

| Flavour | What MAGIC does |
|---|---|
| **Tape Echo** | Tape delay (dotted 1/8 and 1/4 by default) with wow and saturation; the repeats get darker as MAGIC rises |
| **Dream** | Diffuse echoes into a large modulated hall (2 to 6 s), chorus, a touch of shimmer at the top |
| **Crystal** | Pitched shimmer (an octave up by default) into a long, bright hall (3 to 10 s) with ping-pong echoes; for keys, pads and plucks |
| **Grit** | Saturation from tube bite to fuzz as MAGIC rises, short slaps (1/16 and 1/8 by default) and a small room |
| **Wide** | Mid/side width, Haas taps (11 ms left, 17 ms right by default), ensemble chorus and a short room; the low end stays mono |
| **Dub** | Dark ping-pong echoes (dotted 1/8 by default) with high feedback, a moving filter and a dark room |

Echo times follow the host tempo (or the tempo Listen detected when there is no host clock: standalone, Sync off, or a
host that sends no tempo).

## Controls

- **MAGIC**: the amount, along the flavour's path. Its LED ring shows the value; the window under it shows the value,
  the flavour and its signal chain. Double-click resets.
- **Flavour keys**: pick the character. The selected key's LED is lit.
- **Tone**: dark to bright on the effect (and the drive's tone).
- **Mix**: scales the whole effect; the dry signal is never blended against a phase-shifted copy.
- **Mix-Ready**: how strongly the effect gets out of the source's way (50 % is the flavour's default, 0 is off).
- **Output** and **Auto Gain**.
- **Tempo**: host tempo when available, otherwise a manual BPM. While SYNC is on, its LED dips on every beat.
- **THROW**: hold to throw the current phrase into the echoes (dub style); release and the tail rings out, while
  the next phrase stays at the flavour's normal level. In Wide (Haas delays) the throw goes into the space. A
  performance control: sessions and presets never store it held.
- **Surprise**: a new, reproducible variation of the current flavour (echo divisions, shimmer interval, motion rate);
  Shift-click also picks a different flavour.
- Presets (12 factory, user presets as `.charmPreset` files; presets saved in another CHARM instance, or copied into
  the folder, show up the next time the menu opens), undo/redo of your own edits (host automation, THROW and bypass
  never land in the history), resizable UI (75–200 %).
- Keyboard: Tab reaches every control; knobs and tempo take the arrow keys (Shift = fine), Page Up / Down and
  Home / End, THROW is held with Space or Return. Dialogs (Save, About) sit inside the plugin window and answer
  Return / Escape; they never block the host or other CHARM windows.

## Signal flow

```
in -> Drive (4x oversampled) -> Width (lows stay mono) -> body ---------------------------+-> + -> Auto Gain -> Output -> safety -> out
                                         |                                                 |
                                         +-> Tape Echo --+-> wet -> tilt -> Motion -> Mix-Ready (ducked against body)
                                         |               |
                                         +-> Space (FDN + shimmer) <- echo send
```

## Building

Requirements: CMake 3.22+, a C++17 compiler; on Linux the usual JUCE dependencies
(`libasound2-dev libx11-dev libxrandr-dev libxinerama-dev libxcursor-dev libxcomposite-dev libfreetype-dev libfontconfig1-dev`).

```
cmake -S Charm -B Charm/build -DCMAKE_BUILD_TYPE=Release        # fetches JUCE 8.0.10
cmake --build Charm/build --config Release --parallel
```

Pass `-DJUCE_DIR=/path/to/JUCE` to use a local JUCE checkout. Targets: `Charm_VST3`, `Charm_AU` (macOS),
`Charm_Standalone`, plus `CharmTests`, `CharmHostValidator`, `CharmRender` and one `charm_<module>_test` per DSP module.

The panel's typeface is embedded: a subset of [Inter](https://github.com/rsms/inter) 4.0 with tabular figures, built
by `Resources/fonts/build_fonts.py` and licensed under the SIL Open Font License 1.1 (`Resources/fonts/OFL.txt`).

## Testing

- `ctest --test-dir Charm/build -R unit_` runs the pure C++ DSP unit tests (saturator aliasing and level tracking, echo
  timing and decay per repeat, reverb RT60 and shimmer pitch, ducking flatness, loudness calibration, tempo and source
  classification, engine transparency, loudness match and CPU).
- `CharmTests` runs the processor suite: transparency at MAGIC 0, every flavour x MAGIC x TONE bounded, auto-gain
  loudness match, tempo lock to the host, THROW, bit-exact bypass, layouts, Mix-Ready, CPU, no allocation on the audio
  thread, state/presets/undo, Listen end to end, 8–192 kHz, automation torture, editor snapshots and editor
  behaviour (dialogs, presets across instances, menus, keyboard access, repaint areas, tooltips).
- `CharmHostValidator <CHARM.vst3>` loads the built plugin the way a DAW does and hammers it (pluginval-style checks).
- `CharmRender --out charm-demo --magic-sweep` renders every factory preset over matching material, plus a MAGIC sweep
  per flavour, to WAV.

## Measured

From the test suites (48 kHz stereo unless noted; Linux, Release build):

| What | Result |
|---|---|
| Transparency at MAGIC 0, every flavour (incl. 0 dBFS and +3 dBFS sines) | bit exact |
| Auto gain at MAGIC 1, every flavour (dry vocal, Mix-Ready off: the effect alone adds up to +4 LU) | within 0.25 LU |
| Echo on the host beat (dotted 1/8 at 90 / 120 / 140 BPM; 44.1-192 kHz) | within 0.3 ms |
| Sample rates 8, 11.025, 22.05, 44.1, 88.2, 96 and 192 kHz, every flavour at MAGIC 0.35-0.4 and 1 (full mix) | finite, <= 0 dBFS, no sample repaired, level within 0.35 dB of the input |
| Bypass after the 20 ms crossfade | bit exact |
| CPU at MAGIC 1, every flavour | 2.1-2.8 % of one core |
| Heap allocations on the audio thread (flavour changes, bypass, THROW) | 0 |
| Latency | 0 samples |
| A restored session renders like the original | bit exact |
| Changes at 32-sample buffers (OUTPUT, MIX, flavour) vs. 1024 | same smoothness (20 ms ramps) |
| Bypass engage at 192 kHz | delay memory (6.5 MB) cleared in 45 slices of <= 144 KB, never in one callback |
| Full editor repaint, software renderer, 1x | about 5.5 ms |
| VST3 host validator (incl. 8 and 11.025 kHz) | 332 / 332 checks |

CI (`.github/workflows/charm.yml`) builds on Linux and Windows on every push (macOS with AU on manual dispatch),
runs all of the above and pluginval at strictness 10.
