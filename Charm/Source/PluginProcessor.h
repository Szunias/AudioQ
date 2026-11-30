#pragma once

#include <juce_audio_processors/juce_audio_processors.h>
#include "dsp/CharmEngine.h"
#include "dsp/Analyzer.h"
#include "Presets.h"
#include "ParamUndo.h"
#include <atomic>
#include <memory>

namespace ParamIDs
{
    inline constexpr const char* magic     = "MAGIC";
    inline constexpr const char* flavour   = "FLAVOUR";
    inline constexpr const char* tone      = "TONE";
    inline constexpr const char* mix       = "MIX";
    inline constexpr const char* duck      = "DUCK";
    inline constexpr const char* variation = "VARIATION";
    inline constexpr const char* autoGain  = "AUTO_GAIN";
    inline constexpr const char* output    = "OUTPUT";
    inline constexpr const char* sync      = "SYNC";
    inline constexpr const char* bpm       = "BPM";
    inline constexpr const char* throwFx   = "THROW";
    inline constexpr const char* bypass    = "BYPASS";
}

/**
    CHARM processor: parameters, host tempo, bypass crossfade, the Listen assistant
    (analysis on a background thread, suggestions applied on the message thread as
    one undoable step) and state.
*/
class CharmAudioProcessor : public juce::AudioProcessor,
                            private juce::AsyncUpdater
{
public:
    CharmAudioProcessor();
    ~CharmAudioProcessor() override;

    //==============================================================================
    void prepareToPlay (double sampleRate, int samplesPerBlock) override;
    void releaseResources() override;
    void reset() override;
    bool isBusesLayoutSupported (const BusesLayout&) const override;
    void processBlock (juce::AudioBuffer<float>&, juce::MidiBuffer&) override;
    using AudioProcessor::processBlock;

    juce::AudioProcessorEditor* createEditor() override;
    bool hasEditor() const override { return true; }

    const juce::String getName() const override { return "CHARM"; }
    bool acceptsMidi() const override { return false; }
    bool producesMidi() const override { return false; }
    bool isMidiEffect() const override { return false; }
    /** Worst case: Dub at MAGIC 1 with a high-feedback variation and 1.5 s echoes needs ~75 s to fall below
        -90 dB; THROW held can sustain longer. A fixed, conservative value (hosts are not told about changes). */
    double getTailLengthSeconds() const override { return 90.0; }

    int getNumPrograms() override { return 1; }
    int getCurrentProgram() override { return 0; }
    void setCurrentProgram (int) override {}
    const juce::String getProgramName (int) override { return {}; }
    void changeProgramName (int, const juce::String&) override {}

    void getStateInformation (juce::MemoryBlock&) override;
    void setStateInformation (const void*, int) override;

    juce::AudioProcessorParameter* getBypassParameter() const override;

    //==============================================================================
    // Editor API (message thread)
    juce::AudioProcessorValueTreeState& getAPVTS() noexcept { return apvts; }
    juce::UndoManager& getUndoManager() noexcept { return undoManager; }
    /** UI undo/redo: records an open knob gesture first, so a click always undoes what the user just did. */
    void undo() { paramUndo->undo(); }
    void redo() { paramUndo->redo(); }
    ParamUndo& getParamUndo() noexcept { return *paramUndo; }
    PresetManager& getPresets() noexcept { return *presets; }

    bool pullTelemetry (charm::CharmTelemetry& t) noexcept { return engine.pullTelemetry (t); }
    /** Output samples the engine's safety stage replaced because they were not finite (see
        CharmEngine::repairedSamples): 0 unless the input carried NaN / inf or a module diverged. */
    uint32_t getRepairedSampleCount() const noexcept { return engine.repairedSamples(); }

    // Listen assistant
    enum class ListenState { idle, listening, done, failed };
    void startListening();
    void cancelListening();
    ListenState getListenState() const noexcept { return listenState.load(); }
    float getListenProgress() const noexcept { return listenProgress.load(); }
    /** Plain-language result of the last Listen ("Vocal at 92 BPM ... -> Dream 45 %"). */
    juce::String getListenMessage() const;
    /** The last analysis (valid when state == done). */
    charm::Analyzer::Report getLastReport() const;
    /** What the last Listen result suggested (and applied): flavour, MAGIC, tone, Mix-Ready. */
    charm::Analyzer::Suggestion getLastSuggestion() const;
    /** What the last applied Listen result did with the tempo: none (nothing reliable detected), adopted
        (the BPM parameter was set to getListenTempoBpm()) or host (the host tempo was kept). */
    enum class ListenTempo { none, adopted, host };
    ListenTempo getListenTempo() const noexcept { return listenTempo.load(); }
    /** True once the last published Listen result has been applied to the parameters (on the message thread). */
    bool isListenResultApplied() const noexcept { return resultApplied.load(); }
    /** Why the last Listen failed: nothing reached the input, or not enough to read (too short or too quiet). */
    enum class ListenFailure { noSignal, notEnough };
    ListenFailure getListenFailure() const noexcept { return listenFailure.load(); }
    /** UI thread: the input's sample peak (linear) since the last call (works while bypassed too). */
    float takeInputPeak() noexcept { return inputPeak.exchange (0.0f); }
    /** Drops the meter peaks gathered while no editor was taking them (call when an editor opens). */
    void clearMeterPeaks() noexcept { inputPeak.store (0.0f); engine.clearPeaks(); }
    float getListenTempoBpm() const noexcept { return listenTempoBpm.load(); }
    /** "Surprise me": a reproducible new variation (and, optionally, a different flavour), one undo step. */
    void surprise (bool changeFlavour);

    float getUiScale() const noexcept { return uiScale; }
    void setUiScale (float s) noexcept { uiScale = s; }

    /** Test hook: the lock Listen's analysis runs under (holding it stands in for an analysis in flight). */
    juce::CriticalSection& getAnalysisLockForTests() noexcept { return analyzerLock; }

    static juce::AudioProcessorValueTreeState::ParameterLayout createLayout();

private:
    void handleAsyncUpdate() override;
    void applySuggestion (const charm::Analyzer::Report&, const charm::Analyzer::Suggestion&);
    void setParam (const char* id, float plainValue);
    class ListenThread;

    static constexpr size_t kClearSlice = 32768;   // delay memory zeroed per bypassed block (~128 KB)

    juce::UndoManager undoManager;
    juce::AudioProcessorValueTreeState apvts;
    std::unique_ptr<ParamUndo> paramUndo;
    std::unique_ptr<PresetManager> presets;

    charm::CharmEngine engine;
    charm::Analyzer analyzer;
    juce::CriticalSection analyzerLock;   // analyse() (Listen thread) vs. prepare() (prepareToPlay)
    std::unique_ptr<ListenThread> listenThread;

    std::atomic<float>* pMagic = nullptr;
    std::atomic<float>* pFlavour = nullptr;
    std::atomic<float>* pTone = nullptr;
    std::atomic<float>* pMix = nullptr;
    std::atomic<float>* pDuck = nullptr;
    std::atomic<float>* pVariation = nullptr;
    std::atomic<float>* pAutoGain = nullptr;
    std::atomic<float>* pOutput = nullptr;
    std::atomic<float>* pSync = nullptr;
    std::atomic<float>* pBpm = nullptr;
    std::atomic<float>* pThrow = nullptr;
    juce::AudioParameterBool* bypassParam = nullptr;

    // audio-thread state
    juce::AudioBuffer<float> bypassDry;
    double currentSampleRate = 48000.0;
    float bypassMix = 0.0f;      // 0 = processed, 1 = bypassed
    float throwEnv = 0.0f;
    bool wasFullyBypassed = false;
    /** The host delivered a tempo in the last processed block (SYNC on, a playhead and a BPM). Listen adopts
        the tempo it detected only when this is false: "SYNC on" alone does not mean a host clock exists. */
    std::atomic<bool> hostTempoSeen { false };
    std::atomic<ListenTempo> listenTempo { ListenTempo::none };
    std::atomic<float> listenTempoBpm { 0.0f };
    std::atomic<bool> resultApplied { false };
    std::atomic<ListenFailure> listenFailure { ListenFailure::noSignal };
    std::atomic<float> inputPeak { 0.0f };            // input sample peak since the UI last took it
    std::atomic<double> firstSignalAt { -1.0 };       // samplesSinceListen at the first block with signal

    // Listen. Every Listen press and every Cancel starts a new request; a result is published (and later
    // applied) only for the request that is still current, so a Cancel during an analysis wins.
    std::atomic<ListenState> listenState { ListenState::idle };
    std::atomic<float> listenProgress { 0.0f };
    std::atomic<double> samplesSinceListen { 0.0 };   // since the press
    std::atomic<double> signalSinceListen { 0.0 };    // ... of them with signal (drives the progress)
    std::atomic<double> silentRun { 0.0 };            // current run of silent samples
    std::atomic<uint32_t> listenRequest { 0 };
    mutable juce::SpinLock resultLock;
    charm::Analyzer::Report lastReport {};
    charm::Analyzer::Suggestion lastSuggestion {};
    charm::Analyzer::Suggestion pendingSuggestion {};
    juce::String listenMessage;
    bool suggestionPending = false;
    uint32_t pendingRequest = 0;            // the request pendingSuggestion answers (under resultLock)

    std::atomic<bool> clearUndoPending { false };   // a state restored off the message thread: clear there

    float uiScale = 1.0f;

    JUCE_DECLARE_NON_COPYABLE_WITH_LEAK_DETECTOR (CharmAudioProcessor)
};
