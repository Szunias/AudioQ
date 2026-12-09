#pragma once

#include <juce_audio_processors/juce_audio_processors.h>
#include "Params.h"
#include "ParamUndo.h"
#include "dsp/EqEngine.h"
#include "dsp/Analyzer.h"
#include "dsp/Registry.h"

class PresetManager;

/**
    VERNIER processor.

    Audio thread: snapshots the parameters, runs the EqEngine, feeds the analysis taps. A change of processing
    mode needs a differently sized engine: it is built on the message thread and handed to the audio thread
    through an atomic slot (the old one comes back the same way to be deleted there), and the latency reported
    to the host follows. Message thread: the AnalysisHub turns the taps into spectra (also while no editor is
    open, so other instances can see this one in their collision view) and publishes them to the registry.
*/
class VernierAudioProcessor : public juce::AudioProcessor,
                              private juce::AsyncUpdater,
                              private juce::Timer
{
public:
    VernierAudioProcessor();
    ~VernierAudioProcessor() override;

    //==============================================================================
    void prepareToPlay (double sampleRate, int samplesPerBlock) override;
    void releaseResources() override;
    void reset() override;
    bool isBusesLayoutSupported (const BusesLayout&) const override;
    void processBlock (juce::AudioBuffer<float>&, juce::MidiBuffer&) override;
    using AudioProcessor::processBlock;

    juce::AudioProcessorEditor* createEditor() override;
    bool hasEditor() const override { return true; }

    const juce::String getName() const override { return "VERNIER"; }
    bool acceptsMidi() const override { return false; }
    bool producesMidi() const override { return false; }
    bool isMidiEffect() const override { return false; }
    double getTailLengthSeconds() const override;

    int getNumPrograms() override { return 1; }
    int getCurrentProgram() override { return 0; }
    void setCurrentProgram (int) override {}
    const juce::String getProgramName (int) override { return {}; }
    void changeProgramName (int, const juce::String&) override {}

    void getStateInformation (juce::MemoryBlock&) override;
    void setStateInformation (const void*, int) override;
    juce::AudioProcessorParameter* getBypassParameter() const override;
    void updateTrackProperties (const TrackProperties&) override;

    //==============================================================================
    juce::AudioProcessorValueTreeState& getAPVTS() noexcept { return apvts; }
    juce::UndoManager& getUndoManager() noexcept { return undoManager; }
    ParamUndo& getParamUndo() noexcept { return *paramUndo; }
    void undo();
    void redo();
    PresetManager& getPresets() noexcept { return *presets; }

    /** Editor UI state (analyser settings, display range, size ...), saved with the session. Any thread: it is
        kept apart from the APVTS state, under its own lock (a host may save while the editor writes). */
    void setUiProperty (const juce::Identifier& name, const juce::var& value);
    juce::var getUiProperty (const juce::Identifier& name, const juce::var& defaultValue) const;

    double getSampleRateForUi() const noexcept { return currentSampleRate; }
    vernier::ProcMode getEngineMode() const noexcept { return (vernier::ProcMode) engineMode.load(); }
    /** Bands running a numerically refined design (tests: call between processBlock calls, not concurrently). */
    int getRefinedBandCount() const noexcept { return engine != nullptr ? engine->refinedBandCount() : 0; }
    int getEngineLatency() const noexcept { return engineLatency.load(); }
    bool isSidechainConnected() const noexcept { return sidechainActive.load(); }

    // live dynamics (UI)
    float getBandOffsetDb (int band) const noexcept;
    float getBandLevelDb (int band) const noexcept;
    float getAutoGainDb() const noexcept;
    /** Output peak (linear) of a channel since the last call (one reader: the display's meter). */
    float takeOutputPeak (int ch) noexcept { return outPeak[(size_t) juce::jlimit (0, 1, ch)].exchange (0.0f, std::memory_order_relaxed); }

    /** Solo (audition) a band from the UI; -1 = none. Not a parameter: never saved or automated. */
    void setSoloBand (int band) noexcept { soloBand.store (band); }
    int getSoloBand() const noexcept { return soloBand.load(); }

    //==============================================================================
    /** Spectra for the display and for EQ match / collisions (message thread). */
    class AnalysisHub
    {
    public:
        enum Source { pre = 0, post, sidechain, numSources };
        vernier::dsp::SpectrumAnalyzer& analyzer (Source s) noexcept { return analyzers[(size_t) s]; }
        /** Audio reached this tap within the last kSignalHoldSeconds (frames between two host blocks see none:
            a large host buffer must not make the spectrum flicker). */
        bool hasSignal (Source s) const noexcept { return silentFor[(size_t) s] < kSignalHoldSeconds; }
        static constexpr double kSignalHoldSeconds = 0.5;
        /** Display settings shared by all three analysers (message thread). Stored within the analysers' own
            limits, so what the menu shows and the session saves is what they use. */
        const vernier::dsp::AnalyzerSettings& getSettings() const noexcept { return settings; }
        void setSettings (vernier::dsp::AnalyzerSettings s)
        {
            using SA = vernier::dsp::SpectrumAnalyzer;
            const vernier::dsp::AnalyzerSettings d;
            s.fftOrder = juce::jlimit (SA::kMinOrder, SA::kMaxOrder, s.fftOrder);
            s.tiltDbPerOct = std::isfinite (s.tiltDbPerOct) ? juce::jlimit (-12.0, 12.0, s.tiltDbPerOct) : d.tiltDbPerOct;
            s.smoothingOct = std::isfinite (s.smoothingOct) ? juce::jlimit (0.0, 2.0, s.smoothingOct) : d.smoothingOct;
            s.decayDbPerSec = std::isfinite (s.decayDbPerSec) ? juce::jlimit (0.0, 2000.0, s.decayDbPerSec) : d.decayDbPerSec;
            settings = s;
            for (auto& a : analyzers) a.setSettings (s);
        }
        juce::String name;
    private:
        friend class VernierAudioProcessor;
        std::array<vernier::dsp::SpectrumAnalyzer, numSources> analyzers;
        vernier::dsp::AnalyzerSettings settings;
        double preparedRate = 0.0;
        std::array<double, numSources> silentFor { 1.0e9, 1.0e9, 1.0e9 };   // seconds since the tap last carried audio
    };
    AnalysisHub& getAnalysis() noexcept { return hub; }
    /** Message thread: drains the taps into the analysers. The editor calls it at its frame rate; without an
        editor the processor's own timer does at a low rate. Returns true when a new frame was computed. */
    bool updateAnalysis (double elapsedSeconds);
    void setEditorIsOpen (bool open) noexcept { editorOpen = open; }

    int getRegistryId() const noexcept { return registryId; }
    juce::String getTrackName() const { const juce::ScopedLock sl (nameLock); return trackName; }

    // A / B comparison: two complete sound states; switching keeps the history (an undo step)
    void selectAB (int slot);
    int getABSlot() const noexcept { return abSlot.load(); }
    void copyCurrentToOtherAB();

    /** All parameters that make the sound (not bypass / mode / output) as a value tree, and back. */
    juce::ValueTree captureSound() const;
    void restoreExactly (const juce::ValueTree& paramState);
    void restoreSound (const juce::ValueTree&, const juce::String& undoName);

private:
    void handleAsyncUpdate() override;
    void timerCallback() override;
    void rebuildEngineIfNeeded();
    void pickUpPendingEngine() noexcept;
    struct Tap;
    void pushTap (Tap&, const float* const* ch, int numCh, int n) noexcept;

    juce::AudioProcessorValueTreeState apvts;
    juce::UndoManager undoManager;
    std::unique_ptr<ParamUndo> paramUndo;
    std::unique_ptr<PresetManager> presets;
    vparams::Pointers ptrs;
    vernier::EngineParams engineParams;

    std::unique_ptr<vernier::EqEngine> engine;          // audio thread
    std::atomic<vernier::EqEngine*> pendingEngine { nullptr };
    std::atomic<vernier::EqEngine*> retiredEngine { nullptr };
    std::atomic<int> engineMode { 0 }, engineLatency { 0 };
    std::atomic<bool> rebuildRequested { false };
    enum class SwapPhase { none, fadingOut, readyToSwap, muted, fadingIn };
    SwapPhase swapPhase = SwapPhase::none;   // audio thread: where an engine swap stands (see pickUpPendingEngine)
    int swapCount = 0;                       // samples left in the current phase
    void applySwapGain (juce::AudioBuffer<float>& main, int ch, int n) noexcept;

    double currentSampleRate = 48000.0;
    int currentBlockSize = 512;
    std::atomic<int> soloBand { -1 };
    std::atomic<bool> sidechainActive { false };

    struct Tap
    {
        static constexpr int kSize = 1 << 15;
        juce::AbstractFifo fifo { kSize };
        std::vector<float> buffer = std::vector<float> ((size_t) kSize, 0.0f);
        std::atomic<float> peak { 0.0f };
    };
    std::array<Tap, AnalysisHub::numSources> taps;
    std::vector<float> tapScratch;                         // audio thread
    std::vector<float> hubScratch = std::vector<float> (4096, 0.0f);   // message thread
    std::atomic<double> analysisRate { 48000.0 };
    std::array<std::atomic<float>, 2> outPeak {};
    void prepareAnalysers (double rate);
    struct Telemetry
    {
        std::array<std::atomic<float>, vernier::kNumBands> offset {}, level {};
        std::atomic<float> autoGain { 0.0f };
        Telemetry() { for (auto& l : level) l.store (-120.0f); }
    } telemetry;
    AnalysisHub hub;
    bool editorOpen = false;
    double lastPublish = 0.0, lastHubUpdate = 0.0;

    int registryId = -1;
    juce::CriticalSection nameLock;
    juce::String trackName;

    juce::CriticalSection abLock;                 // abStates (getStateInformation may run on another thread)
    std::array<juce::ValueTree, 2> abStates;
    std::atomic<int> abSlot { 0 };

    juce::CriticalSection uiLock;                 // uiState: the editor writes it, getStateInformation may read it on another thread
    juce::ValueTree uiState { "UI" };

    JUCE_DECLARE_NON_COPYABLE_WITH_LEAK_DETECTOR (VernierAudioProcessor)
};
