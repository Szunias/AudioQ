#pragma once

#include <juce_audio_processors/juce_audio_processors.h>
#include "../dsp/GoboTelemetry.h"
#include "../dsp/OffsetFinder.h"
#include "../dsp/PathAnalysis.h"

#include <array>
#include <atomic>
#include <memory>

class GoboAudioProcessor;

/**
    MODEL column (spec 6.9), laid out for 324 x 410 at 1x. Top to bottom:
      - REMOVED: 34 px readout with the linear / residual split below it;
      - state lamp (10 px dot, 150 ms fade on changes) and a one-line plain explanation;
      - confidence bar, 0..100 %;
      - LEARN (with its progress ring), HOLD (mirrors ADAPT_MODE == Hold), RESET (needs a
        confirm click within 3 s);
      - learned-path card: delay, distance, polarity, peak and energy gain, RT60,
        bleed-to-source ratio, reference mode in effect and C_LR;
      - Find offset: GCC-PHAT search status, Apply once an offset was found;
      - Copy path report (clipboard) and Export IR (32-bit float WAV).

    setTelemetry() is called on the message thread (~30 Hz). It quantises everything to
    the displayed precision, polls the offset finder and repaints only the regions whose
    text actually changed. setPathAnalysis() is called when a new path snapshot arrived.
*/
class ModelPanel : public juce::Component,
                   public juce::TooltipClient,
                   private juce::Timer
{
public:
    explicit ModelPanel (GoboAudioProcessor& processor);
    ~ModelPanel() override;

    void setTelemetry (const GoboTelemetry& t);
    void setPathAnalysis (const PathAnalysis& a);

    //==============================================================================
    void paint (juce::Graphics&) override;
    void resized() override;
    juce::String getTooltip() override;
    std::unique_ptr<juce::AccessibilityHandler> createAccessibilityHandler() override;

private:
    class LearnButton;

    /** Telemetry at display precision: a repaint happens only when one of these changes. */
    struct Readouts
    {
        bool published = false;      // the engine has published telemetry at least once
        bool refConnected = false;
        bool removedValid = false;
        int  removed = 0, linear = 0, residual = 0;   // 0.1 dB
        int  state = 0;              // GoboTelemetry::State
        bool bypassed = false;
        int  rollbacks = 0;          // guard count
        int  confidence = -1;        // %, -1 = no data
        int  bleedToSource = 0;      // 0.1 dB
        int  refMode = 0;            // 0 mono, 1 dual
        int  coherence = 100;        // 0.01
        int  sampleRate = 48000;
    };

    /** Offset finder status at display precision. */
    struct OffsetView
    {
        OffsetFinder::Stage stage = OffsetFinder::Stage::idle;
        bool requested = false;      // Find was pressed, the audio thread has not started yet
        bool automatic = false;      // started by the misalignment watchdog
        bool applied = false;
        int  captured = 0;           // 0.1 s
        int  lag = 0;                // 0.01 ms
        int  psr = 0;                // dB
        int  refOffset = 0;          // 0.01 ms, after Apply
        int  lookahead = 0;          // choice index, after Apply

        bool operator== (const OffsetView& o) const noexcept;
        bool operator!= (const OffsetView& o) const noexcept { return ! operator== (o); }
    };

    enum Cell { delayCell = 0, distanceCell, polarityCell, peakCell, energyCell,
                rt60Cell, ratioCell, refModeCell, coherenceCell, numCells };

    // actions and state
    void adaptModeChanged (int mode);
    void armReset (bool shouldArm);
    void copyReport();
    void chooseExportFile();
    void showExportResult (bool ok);
    void pollOffsetStatus();
    void updateOffsetControls();
    void updateEnablement();
    void updateLearnButton (const GoboTelemetry& t);
    void timerCallback() override;

    // drawing
    void rebuildBackground (float scale);
    void renderBackground (juce::Graphics&, float scale) const;
    void drawRemoved (juce::Graphics&) const;
    void drawLamp (juce::Graphics&) const;
    void drawConfidence (juce::Graphics&) const;
    void drawCard (juce::Graphics&) const;
    void drawOffsetStatus (juce::Graphics&) const;
    juce::String cellValue (Cell) const;
    juce::String describe() const;
    float lampFade() const noexcept;

    //==============================================================================
    GoboAudioProcessor& processor;
    std::atomic<float>* learnTimeParam = nullptr;
    std::atomic<float>* refOffsetParam = nullptr;
    std::atomic<float>* lookaheadParam = nullptr;

    std::unique_ptr<LearnButton> learnButton;
    juce::TextButton holdButton, resetButton, findButton, applyButton, copyButton, exportButton;
    std::unique_ptr<juce::ParameterAttachment> modeAttachment;   // declared after the buttons it drives
    std::unique_ptr<juce::FileChooser> chooser;

    Readouts shownValues;
    OffsetView offsetView;
    PathAnalysis path;
    int  adaptMode = 0;
    bool holdEngaged = false;
    bool removedSeen = false;        // REMOVED shows "—" until the canceller removed something
    bool offsetRequested = false, offsetApplied = false;
    bool resetArmed = false;
    int  lampFrom = 0;               // state the lamp fades from
    double lampChangedMs = -1.0e9;
    double resetDeadlineMs = 0.0, copyDeadlineMs = 0.0, exportDeadlineMs = 0.0;

    // layout at 1x
    juce::Rectangle<int> removedArea, lampArea, confidenceArea, cardArea, offsetStatusArea;
    std::array<juce::Rectangle<int>, numCells> cellAreas;
    int separatorY1 = 0, separatorY2 = 0;

    // static layer (panel, labels, card), rendered at the physical pixel scale
    juce::Image background;
    float backgroundScale = 0.0f;

    JUCE_DECLARE_NON_COPYABLE_WITH_LEAK_DETECTOR (ModelPanel)
};
