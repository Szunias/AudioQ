#pragma once

#include "../PluginProcessor.h"
#include <array>
#include <memory>

/**
    The Listen assistant panel (200 x 420 design units).

    "LISTEN" title, a one-line explainer and a hardware-style Listen key with a status LED, whose look
    follows CharmAudioProcessor::getListenState():
        idle       LED off, "AUTO SET-UP"; the card shows an empty readout of what Listen sets - click to start
        listening  LED blinking, segmented LED progress meter (getListenProgress()) - click cancels
        done       result card: source class + confidence, tempo (when reliable), brightness and the
                   plain-language explanation; "Listen again" and "Undo" (undoes the Listen step only)
        failed     the processor's message, "Listen again"
*/
class ListenPanel : public juce::Component
{
public:
    explicit ListenPanel (CharmAudioProcessor&);
    ~ListenPanel() override;

    /** Called by the editor at 60 Hz: polls the Listen state and animates. */
    void refresh();
    void setAccent (juce::Colour);
    /** Input level (dBFS, from the editor's telemetry) for the meter shown while listening / when nothing was heard. */
    void setInputLevel (float dbfs);

    void paint (juce::Graphics&) override;
    void resized() override;

private:
    class ListenButton;
    class TextPill;
    using State = CharmAudioProcessor::ListenState;

    void stateChanged();
    void updateCardArea();
    void pollMessage();
    void rebuildMessageLayout();
    void updateUndoButton();
    void listenClicked();
    void undoClicked();

    void paintGuide (juce::Graphics&, juce::Rectangle<float>);
    void paintListening (juce::Graphics&, juce::Rectangle<float>);
    void paintResult (juce::Graphics&, juce::Rectangle<float>);
    void paintFailed (juce::Graphics&, juce::Rectangle<float>);

    static constexpr const char* kRows[] = { "FLAVOUR", "MAGIC", "TONE", "MIX-READY", "TEMPO" };   // guide + result readout
    static constexpr float kRowH = 18.0f;                                    // result readout row height
    static constexpr float kResultTextTop = 28.0f + 5.0f * kRowH + 8.0f;     // explanation text offset inside the result card

    CharmAudioProcessor& proc;
    std::unique_ptr<ListenButton> listenButton;
    std::unique_ptr<TextPill> againButton, undoButton;

    State state = State::idle;
    charm::Analyzer::Report report {};
    juce::String message, classText, confidenceText, hintText;
    std::array<juce::String, 5> rowValues;   // what the last Listen set, in kRows order
    juce::TextLayout messageLayout;
    juce::Rectangle<float> cardArea, hintArea;
    float inputShown = -100.0f, inputDrawn = -100.0f;
    juce::Rectangle<float> inputMeterArea() const;
    void drawInputMeter (juce::Graphics&, juce::Rectangle<float>);
    juce::Colour accent { 0xffe9a93b };
    bool undoShowsRedo = false;
    bool pillUndid = false;      // the pill itself undid the Listen step shown on the card
    int serialAfterPill = 0;     // ParamUndo history serial right after that undo
    int pollCounter = 0;

    JUCE_DECLARE_NON_COPYABLE_WITH_LEAK_DETECTOR (ListenPanel)
};
