#pragma once

#include "../PluginProcessor.h"
#include <array>
#include <memory>

/**
    The Listen panel (200 x 420 design units): "AUTO SET-UP".

    The LISTEN key, a recessed display and one key under it. The LISTEN key carries the state in its LED and
    status legend (the printed legend never moves) and a segment strip that fills while it listens:
        idle       LED off
        listening  LED lit, "WAITING" until signal arrives, then how far it is ("40 %") - click cancels
        done       LED green for a few seconds, "DONE" ("UNDONE" once the Listen step is undone)
        failed     LED red, "NO SIGNAL" (nothing reached the input) or "NOT ENOUGH" (too short or too quiet to read)
    The display shows, in every state, the detected SOURCE (one LED per class: lit = detected, dim = only the
    closest guess), the INPUT peak with a signal LED (live while bypassed), and the rows Listen sets (FLAVOUR,
    MAGIC, TONE, MIX-READY, TEMPO). A row dims once its control has moved away from what Listen set, and the
    whole set dims after the Listen step is undone. One short line says why (or what to do). The key under
    the display is always there: CANCEL while listening, UNDO / REDO of the Listen step, disabled otherwise.
*/
class ListenPanel : public juce::Component
{
public:
    explicit ListenPanel (CharmAudioProcessor&);
    ~ListenPanel() override;

    /** Called by the editor at 60 Hz: polls the Listen state and animates. */
    void refresh();
    void setAccent (juce::Colour);
    /** The input's sample peak (linear) since the last call, for the INPUT readout. */
    void setInputPeak (float peak);

    void paint (juce::Graphics&) override;
    void resized() override;

private:
    class ListenButton;
    class TextPill;
    using State = CharmAudioProcessor::ListenState;

    void stateChanged();
    void pollMessage();
    void pollReadout();
    void rebuildMessageLayout();
    void updateUndoButton();
    void disableUndoKey();
    void listenClicked();
    void undoClicked();

    void drawSource (juce::Graphics&);
    void drawInputMeter (juce::Graphics&);
    void drawReadout (juce::Graphics&);

    static constexpr int kNumRows = 5;
    static constexpr const char* kRows[kNumRows] = { "FLAVOUR", "MAGIC", "TONE", "MIX-READY", "TEMPO" };

    CharmAudioProcessor& proc;
    std::unique_ptr<ListenButton> listenButton;
    std::unique_ptr<TextPill> undoButton;

    State state = State::idle;
    bool haveResult = false;                       // a Listen result is on the display
    charm::Analyzer::Report report {};
    charm::Analyzer::Suggestion applied {};
    CharmAudioProcessor::ListenTempo tempoMode = CharmAudioProcessor::ListenTempo::none;
    float tempoBpm = 0.0f;
    std::array<juce::String, kNumRows> rowValues;  // what the last Listen set, in kRows order
    std::array<bool, kNumRows> rowChanged {};      // the control has moved away from it since
    juce::String message, sourceTip;
    juce::TextLayout messageLayout;

    juce::Rectangle<float> display, sourceArea, inputArea, readoutArea, messageArea;
    float inputShown = -100.0f, inputDrawn = -100.0f;   // peak (dBFS) with a falling release
    double signalUntil = 0.0;                            // the INPUT LED holds for a moment after each signal
    bool signalShown = false;
    juce::Colour accent { 0xffe9a93b };
    bool undoShowsRedo = false;
    bool pillUndid = false;      // the pill itself undid the Listen step shown on the display
    int serialAfterPill = 0;     // ParamUndo history serial right after that undo
    int pollCounter = 0;

    JUCE_DECLARE_NON_COPYABLE_WITH_LEAK_DETECTOR (ListenPanel)
};
