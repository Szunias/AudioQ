#pragma once

#include <juce_audio_processors/juce_audio_processors.h>
#include "../dsp/GoboTelemetry.h"
#include "Theme.h"

class GoboAudioProcessor;

/**
    Header bar (spec 6.5), laid out for 1000 x 44 at 1x.

    Left to right:
      GOBO wordmark (custom vector letterforms, 18 px cap height) + "by Szunio",
      preset browser  < name >  (click the name for the Factory / User menu, Save, Delete),
      A|B compare slots + copy, undo / redo,
      reference chip  "REFERENCE · Stereo→Dual · −14.2 dBFS"  with a level LED
      (warn border and "NO REFERENCE" when the sidechain carries nothing),
      latency readout  "31.3 ms · 1504 smp",  BYPASS (host bypass parameter).

    setTelemetry() is called on the message thread (~30 Hz). It also polls the preset,
    A/B and undo state, so every display stays in sync with changes made elsewhere
    (host automation, state restore, keyboard shortcuts). Only children whose content
    changed are repainted.

    Save / replace / delete dialogs are AlertWindows added to this component's parent
    (the scaled editor canvas), so they scale with the UI and stay inside the plugin window.
*/
class HeaderBar : public juce::Component
{
public:
    explicit HeaderBar (GoboAudioProcessor& processor);
    ~HeaderBar() override;

    void setTelemetry (const GoboTelemetry& t);

    void paint (juce::Graphics&) override;
    void resized() override;

private:
    class HeaderButton;
    class PresetNameButton;
    class AbSwitch;
    class ReferenceChip;
    class LatencyReadout;

    using DialogCallback = std::function<void (int result, juce::AlertWindow& window)>;

    void showPresetMenu();
    void handlePresetMenuResult (int result);
    void showSaveDialog();
    void savePreset (const juce::String& name);
    void writePreset (const juce::String& name);
    void confirmDelete (int index);
    void showMessage (const juce::String& title, const juce::String& message);
    std::unique_ptr<juce::AlertWindow> makeDialog (const juce::String& title, const juce::String& message);
    void openDialog (std::unique_ptr<juce::AlertWindow> window, DialogCallback onResult);

    void refreshPresetDisplay();
    void refreshAbState();
    void refreshUndoState();
    bool isCurrentPresetModified() const;

    GoboAudioProcessor& processor;

    juce::Path wordmark;                    // filled GOBO letterforms, positioned at 1x
    juce::Point<float> bylineBaseline;      // left end of the "by Szunio" baseline
    juce::Rectangle<int> presetBox;         // shared frame behind < name >
    int separatorX = 0;                     // hairline between the brand and the tools

    std::unique_ptr<HeaderButton> prevButton, nextButton, copyButton, undoButton, redoButton, bypassButton;
    std::unique_ptr<PresetNameButton> presetName;
    std::unique_ptr<AbSwitch> abSwitch;
    std::unique_ptr<ReferenceChip> refChip;
    std::unique_ptr<LatencyReadout> latency;
    std::unique_ptr<juce::AudioProcessorValueTreeState::ButtonAttachment> bypassAttachment;

    std::unique_ptr<juce::AlertWindow> dialog;   // the open save / confirm dialog, if any

    // Parameters that define a preset's sound. Not Bypass, not Adapt mode (Learn locks into
    // Hold on its own) and not Ref offset (a measured calibration of the session's routing,
    // which presets leave alone).
    std::vector<juce::RangedAudioParameter*> presetParams;
    juce::RangedAudioParameter* refGateParam = nullptr;

    int shownPresetIndex = -1, shownPresetCount = -1;
    bool shownPresetModified = false;
    juce::String shownPresetName;

    JUCE_DECLARE_NON_COPYABLE_WITH_LEAK_DETECTOR (HeaderBar)
};
