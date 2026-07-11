#pragma once

#include <JuceHeader.h>
#include <atomic>
#include "AudioFilePlayer.h"
#include "MyLookAndFeel.h"

/**
 * NewProjectAudioProcessor
 *
 * Main audio processing class that manages:
 *  - AudioFilePlayer for playback,
 *  - High-pass / Low-pass filters,
 *  - A compressor,
 *  - Gain & tempo (via resampling),
 *  - Granular (grainSize/grainDensity),
 *  - Manual tremolo effect (enabled via a toggle, with rate/depth),
 *  - Bitcrusher (bit depth + downsample reduction),
 *  - Stutter (repeating captured audio chunk),
 *  - Reverse (chunk-based audio reversal),
 *  - Dry/Wet mix for the effects chain,
 *  - A buffer for real-time waveform visualization,
 *  - Detecting dangerously loud volume and stopping audio if it exceeds a threshold.
 */
class NewProjectAudioProcessor : public juce::AudioProcessor
{
public:
    NewProjectAudioProcessor();
    ~NewProjectAudioProcessor() override;

    //==============================================================================
    // Standard JUCE overrides
    //==============================================================================
    void prepareToPlay(double sampleRate, int samplesPerBlock) override;
    void releaseResources() override;

#ifndef JucePlugin_PreferredChannelConfigurations
    /** Restrict the plugin to stereo. */
    bool isBusesLayoutSupported(const BusesLayout& layouts) const override;
#endif

    /** The main audio callback: fetch from AudioFilePlayer and apply effects. */
    void processBlock(juce::AudioBuffer<float>&, juce::MidiBuffer&) override;

    bool hasEditor() const override;
    juce::AudioProcessorEditor* createEditor() override;

    //==============================================================================
    // Basic info
    //==============================================================================
    const juce::String getName() const override;
    bool acceptsMidi()  const override;
    bool producesMidi() const override;
    bool isMidiEffect() const override;
    double getTailLengthSeconds() const override;

    //==============================================================================
    // Programs (unused in this example)
    //==============================================================================
    int  getNumPrograms()                                         override;
    int  getCurrentProgram()                                      override;
    void setCurrentProgram(int index)                             override;
    const juce::String getProgramName(int index)                  override;
    void changeProgramName(int index, const juce::String& newName) override;

    //==============================================================================
    // State management
    //==============================================================================
    void getStateInformation(juce::MemoryBlock& destData) override;
    void setStateInformation(const void* data, int sizeInBytes) override;

    //==============================================================================
    // Accessors
    //==============================================================================
    juce::AudioProcessorValueTreeState& getAPVTS() { return apvts; }
    AudioFilePlayer& getAudioFilePlayer() { return audioFilePlayer; }

    /**
     * Thread-safe method to retrieve the buffer used for real-time wave visualization.
     */
    void getVisualizerBuffer(juce::AudioBuffer<float>& outBuffer);

    //==============================================================================
    // Volume Safety
    //==============================================================================
    bool isDangerousVolumeDetected() const { return dangerousVolumeDetected.load(); }
    void setDangerousVolumeDetected(bool shouldStop) { dangerousVolumeDetected.store(shouldStop); }

    //==============================================================================
    // Effect toggles (thread-safe)
    //==============================================================================
    void setFiltersEnabled(bool enable) { filtersOn.store(enable); }
    void setTremoloEnabled(bool enable) { tremoloOn.store(enable); }
    void setCompressorEnabled(bool enable) { compressorOn.store(enable); }
    void setStutterEnabled(bool enable) { stutterOn.store(enable); if (!enable) stutterCaptured.store(false); }
    void setReverseEnabled(bool enable) { reverseOn.store(enable); if (!enable) reverseChunkReady.store(false); }

private:
    /** Creates the set of parameters used by AudioProcessorValueTreeState. */
    static juce::AudioProcessorValueTreeState::ParameterLayout createParameters();

    //==============================================================================
    // File player
    AudioFilePlayer audioFilePlayer;

    // Filters
    juce::dsp::StateVariableTPTFilter<float> lpf;
    juce::dsp::StateVariableTPTFilter<float> hpf;

    // Compressor
    juce::dsp::Compressor<float> compressor;

    // Parameter storage
    juce::AudioProcessorValueTreeState apvts;

    // Real-time visualization buffer
    juce::AudioBuffer<float> visualizerBuffer;
    juce::CriticalSection    bufferLock;

    // Volume safety (atomic for thread-safe UI/audio thread access)
    std::atomic<bool> dangerousVolumeDetected { false };

    // Effect toggles
    std::atomic<bool> filtersOn { false };
    std::atomic<bool> compressorOn { false };
    std::atomic<bool> tremoloOn { false };
    float tremoloPhase = 0.0f;
    double currentSR = 44100.0;

    // Bitcrusher state (maintained across blocks for continuity)
    float crushHeldSample[2] = { 0.0f, 0.0f };
    int   crushHoldCounter = 0;

    // Stutter state (atomics for thread-safe toggle from UI)
    std::atomic<bool> stutterOn { false };
    juce::AudioBuffer<float> stutterBuffer;
    int  stutterReadPos = 0;
    int  stutterLength = 0;
    std::atomic<bool> stutterCaptured { false };

    // Stutter history buffer (continuously records audio for meaningful captures)
    juce::AudioBuffer<float> stutterHistory;
    int  stutterHistoryWritePos = 0;
    int  stutterHistorySize = 0;

    // Pre-allocated dry buffer for dry/wet mixing (avoids audio-thread allocation)
    juce::AudioBuffer<float> dryBuffer;

    // Reverse (chunk-based glitch for an audible reversed phrase)
    std::atomic<bool> reverseOn { false };
    juce::AudioBuffer<float> reverseBuffer;
    int  reverseReadPos = 0;
    int  reverseLength = 0;
    std::atomic<bool> reverseChunkReady { false };

    JUCE_DECLARE_NON_COPYABLE_WITH_LEAK_DETECTOR(NewProjectAudioProcessor)
};
