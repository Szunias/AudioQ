#pragma once

#include <juce_audio_processors/juce_audio_processors.h>
#include "dsp/GoboEngine.h"
#include "dsp/PathAnalysis.h"
#include "Presets.h"
#include "dsp/OffsetFinder.h"

struct GoboAnalysisThread;

/** Parameter IDs (APVTS, version hint 1). */
namespace ids
{
    inline const juce::String reduction  { "REDUCTION" };
    inline const juce::String residual   { "RESIDUAL" };
    inline const juce::String floor      { "FLOOR" };
    inline const juce::String adaptMode  { "ADAPT_MODE" };      // Track / Learn / Hold
    inline const juce::String learnTime  { "LEARN_TIME" };
    inline const juce::String speed      { "SPEED" };
    inline const juce::String pathLength { "PATH_LENGTH" };
    inline const juce::String lookahead  { "LOOKAHEAD" };       // 0 / 1 / 3 / 10 ms, non-automatable
    inline const juce::String refOffset  { "REF_OFFSET" };      // 0..500 ms, non-automatable
    inline const juce::String refMode    { "REF_MODE" };        // Auto / Mono sum / Dual
    inline const juce::String sourceType { "SOURCE_TYPE" };     // Playback / Close mic
    inline const juce::String proximity  { "PROXIMITY_BOUND" };
    inline const juce::String focusLow   { "FOCUS_LOW" };
    inline const juce::String focusHigh  { "FOCUS_HIGH" };
    inline const juce::String refGate    { "REF_GATE" };
    inline const juce::String listen     { "LISTEN" };          // Output / Removed / Model / Input
    inline const juce::String mix        { "MIX" };
    inline const juce::String outputGain { "OUTPUT_GAIN" };
    inline const juce::String bypass     { "BYPASS" };
}

/**
    GOBO — reference-based, real-time bleed canceller.

    Main bus: the mic that contains the bleed (mono or stereo, in == out).
    Sidechain "Reference": the signal that is bleeding in (beat, click, the
    other mic...), mono or stereo, optional.
*/
class GoboAudioProcessor : public juce::AudioProcessor,
                           private juce::Timer
{
public:
    GoboAudioProcessor();
    ~GoboAudioProcessor() override;

    //==============================================================================
    void prepareToPlay (double sampleRate, int samplesPerBlock) override;
    void releaseResources() override;
    void reset() override;
    bool isBusesLayoutSupported (const BusesLayout& layouts) const override;
    void processBlock (juce::AudioBuffer<float>&, juce::MidiBuffer&) override;
    void processBlockBypassed (juce::AudioBuffer<float>&, juce::MidiBuffer&) override;
    using AudioProcessor::processBlock;
    using AudioProcessor::processBlockBypassed;

    //==============================================================================
    juce::AudioProcessorEditor* createEditor() override;
    bool hasEditor() const override { return true; }

    const juce::String getName() const override { return "GOBO"; }
    bool acceptsMidi() const override  { return false; }
    bool producesMidi() const override { return false; }
    bool isMidiEffect() const override { return false; }
    double getTailLengthSeconds() const override { return 0.0; }

    int getNumPrograms() override;
    int getCurrentProgram() override;
    void setCurrentProgram (int) override;
    const juce::String getProgramName (int) override;
    void changeProgramName (int, const juce::String&) override {}

    void getStateInformation (juce::MemoryBlock& destData) override;
    void setStateInformation (const void* data, int sizeInBytes) override;

    juce::AudioProcessorParameter* getBypassParameter() const override;

    //==============================================================================
    // Editor API (message thread)

    juce::AudioProcessorValueTreeState& getAPVTS() noexcept { return apvts; }
    juce::UndoManager& getUndoManager() noexcept           { return undoManager; }
    GoboEngine& getEngine() noexcept                       { return engine; }

    /** Single consumer (the editor): acquire() then front(). */
    TripleBuffer<GoboTelemetry>& getTelemetry() noexcept      { return engine.getTelemetry(); }
    TripleBuffer<GoboPathSnapshot>& getPathSnapshot() noexcept { return engine.getPathSnapshot(); }

    /** Start a Learn pass (sets ADAPT_MODE to Learn; one undo step). */
    void startLearn();
    /** Forget the learned path. */
    void resetPath();
    /** Hold on/off (sets ADAPT_MODE to Hold or back to Track; one undo step). */
    void setHold (bool shouldHold);
    /** True while there is a path Hold can freeze: a restored model, or one that has converged. */
    bool hasLearnedPath();

    /** Full-resolution learned IR of filter (mainChannel, reference). */
    bool getImpulseResponse (int mainChannel, int reference, std::vector<float>& ir) ;
    /** PathAnalysis of filter (0, reference) with lookahead / ref offset applied. */
    PathAnalysis analysePath (int reference = 0);
    /** One-line text report of the learned path (for the clipboard). */
    juce::String makePathReport();
    /** Writes the learned path(s) as a 32-bit float WAV (one channel per filter). */
    bool exportImpulseResponse (const juce::File& file);

    /** Coarse offset finder (GCC-PHAT). */
    void startOffsetSearch();
    void cancelOffsetSearch();
    OffsetFinder::Status getOffsetStatus() const;
    /** Applies the found lag to REF_OFFSET / LOOKAHEAD (one undo step). */
    void applyFoundOffset();
    /** One 100 ms tick of the message-thread housekeeping (Learn lock, misalignment watchdog). */
    void housekeepingTick();
    /** True if the current offset search was started automatically (no clear path found). */
    bool wasOffsetSearchAutomatic() const noexcept { return autoOffsetTried && autoSearchActive; }

    PresetManager& getPresets() noexcept { return presets; }

    /** A/B compare: slot 0 or 1. Switching stores the current state into the active slot. */
    void selectAbSlot (int slot);
    int  getAbSlot() const noexcept { return abSlot; }
    void copyAbSlotToOther();

    bool isSidechainConnected() const noexcept { return sidechainConnected.load(); }

    /** UI scale persisted with the session (0.75 .. 2.0). */
    float getUiScale() const noexcept { return uiScale.load(); }
    void  setUiScale (float s) noexcept { uiScale.store (juce::jlimit (0.75f, 2.0f, s)); }

    static juce::AudioProcessorValueTreeState::ParameterLayout createLayout();

private:
    void timerCallback() override;
    void readParams (GoboParams& p) const noexcept;
    void runEngine (juce::AudioBuffer<float>& buffer, bool forceBypass);
    void setParamValue (const juce::String& id, float plainValue);
    /** For changes GOBO makes on its own (Learn locking into Hold, a forced Track): kept out of the undo history. */
    void setParamValueOutsideUndo (const juce::String& id, float plainValue);

    juce::UndoManager undoManager;
    juce::AudioProcessorValueTreeState apvts;
    GoboEngine engine;
    PresetManager presets;
    OffsetFinder offsetFinder;
    std::unique_ptr<GoboAnalysisThread> analysisThread;

    struct Raw
    {
        std::atomic<float>* reduction = nullptr; std::atomic<float>* residual = nullptr; std::atomic<float>* floor = nullptr;
        std::atomic<float>* adaptMode = nullptr; std::atomic<float>* learnTime = nullptr; std::atomic<float>* speed = nullptr;
        std::atomic<float>* pathLength = nullptr; std::atomic<float>* lookahead = nullptr; std::atomic<float>* refOffset = nullptr;
        std::atomic<float>* refMode = nullptr; std::atomic<float>* sourceType = nullptr; std::atomic<float>* proximity = nullptr;
        std::atomic<float>* focusLow = nullptr; std::atomic<float>* focusHigh = nullptr; std::atomic<float>* refGate = nullptr;
        std::atomic<float>* listen = nullptr; std::atomic<float>* mix = nullptr; std::atomic<float>* outputGain = nullptr;
        std::atomic<float>* bypass = nullptr;
    } raw;

    juce::CriticalSection modelBlobLock;   // message thread only
    juce::CriticalSection stateTreeLock;   // direct writes to apvts.state vs getState / setState on a host's thread
    uint32_t seenLearnLocks = 0;           // housekeepingTick: last Learn lock event acted on
    std::atomic<bool> forceTrackPending { false };   // set when a model was converted to a new rate
    void adaptModelToRate (double rate);
    juce::MemoryBlock pendingModel;
    bool prepared = false;
    double preparedRate = 0.0;
    std::atomic<bool> sidechainConnected { false };
    std::atomic<float> uiScale { 1.0f };

    std::array<juce::ValueTree, 2> abStates;
    std::array<PresetManager::Selection, 2> abPresets;   // the preset each slot's settings came from
    int abSlot = 0;

    // automatic misalignment check (message thread)
    int  poorPathTicks = 0;
    bool autoOffsetTried = false, autoSearchActive = false;

    JUCE_DECLARE_NON_COPYABLE_WITH_LEAK_DETECTOR (GoboAudioProcessor)
};
