# AudioQ

**AudioQ** is a powerful VST3 audio plugin created with the JUCE framework. It allows you to load and manipulate audio files in real-time with a wide range of controllable parameters and effects.

![AudioQ Logo](https://igorszuniewicz.com/assets/images/projects-audioq/AudioQLogo.jpeg)

## Features

- **Audio File Loading**: Drag & drop WAV/AIFF/MP3 files directly into the plugin
- **Real-time Waveform Visualization**: See your audio in both offline and real-time views
- **Playback Control**: Play, stop, loop, and adjust tempo (20-300 BPM)
- **Creative Modes**:
  - **Random Mode**: Automatically loops random segments (0.1-3 seconds)
  - **Granular Mode**: Ultra-short loop segments (0.05-0.2 seconds) for granular synthesis
- **DSP Effects**:
  - Low-pass and High-pass Filters (20-20000 Hz)
  - Compressor with threshold, ratio, attack, and release controls
  - Custom Tremolo effect with rate (0.1-10 Hz) and depth controls
- **Volume Safety**: Automatic peak protection that halts playback if levels exceed 0.99
- **Full Automation**: All parameters are automatable via AudioProcessorValueTreeState (APVTS)

## Parameters

- **GAIN**: 0.0 to 3.1623 (~+10 dB)
- **TEMPO**: 20-300 BPM (changes playback speed)
- **LPF/HPF**: 20-20000 Hz cutoff frequencies
- **Compressor**:
  - Threshold: -60 to 0 dB
  - Ratio: 1-20
  - Attack: 1-200 ms
  - Release: 5-1000 ms
- **Granular Controls**:
  - Grain Size: 0.05-0.5 seconds
  - Grain Density: 0.1-1.0
- **Tremolo**:
  - Rate: 0.1-10 Hz
  - Depth: 0-1

## Building from Source

### Requirements

- [JUCE Framework](https://juce.com/) (v8.0+ recommended)
- Visual Studio 2022 (Windows) or Xcode (macOS)
- C++17 or later

### Build Instructions

1. Clone this repository:
```bash
git clone https://github.com/Szunias/AudioQ.git
cd AudioQ
```

2. Open `AudioQ.jucer` in Projucer

3. Configure your build settings and module paths

4. Export to your IDE (Visual Studio/Xcode)

5. Build the VST3 target

The compiled plugin will be in `Builds/VisualStudio2022/x64/Release/VST3/AudioQ.vst3` (Windows) or equivalent path on macOS.

## Installation

Copy the `AudioQ.vst3` folder to your VST3 directory:

- **Windows**: `C:\Program Files\Common Files\VST3\`
- **macOS**: `/Library/Audio/Plug-Ins/VST3/` or `~/Library/Audio/Plug-Ins/VST3/`

## Usage

1. Load AudioQ in your DAW (Ableton Live, FL Studio, Reaper, etc.)
2. Drag and drop an audio file onto the plugin window
3. Use the play/stop buttons to control playback
4. Adjust parameters using the rotary sliders
5. Experiment with Random and Granular modes for creative effects
6. Enable Tremolo for amplitude modulation

## Technical Details

- **Framework**: JUCE 8.0
- **Plugin Format**: VST3
- **Sample Rate**: Supports all standard rates (44.1kHz, 48kHz, 96kHz, etc.)
- **Processing**: 32-bit float, stereo
- **State Preservation**: Full parameter state saving/loading

## Development

AudioQ uses:
- `dsp::StateVariableTPTFilter` for filtering
- `dsp::Compressor` for compression
- Custom DSP implementation for tremolo effect
- `AudioTransportSource` for playback with resampling
- Thread-safe buffer access with `CriticalSection`

## Author

**Igor Szuniewicz**  
Szunio LLC

- Website: [igorszuniewicz.com](https://igorszuniewicz.com)
- GitHub: [@Szunias](https://github.com/Szunias)

## License

© Igor Szuniewicz. All rights reserved.

This project was created for educational and demonstration purposes.

## Demo

Check out the [AudioQ showcase video](https://igorszuniewicz.com/assets/images/projects-audioq/AudioQ%20Showcase.mp4) to see it in action!
