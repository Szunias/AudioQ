#pragma once

#include "BandModel.h"
#include "Controls.h"

/** Header: wordmark, presets (prev / name / next, save), A / B with copy, undo / redo, processing mode (with the
    latency it costs), bypass and the main menu. */
class HeaderBar : public juce::Component
{
public:
    explicit HeaderBar (BandModel&);
    ~HeaderBar() override;

    void refresh();   // ~10 Hz: preset name / modified, A/B, undo state, latency
    std::function<void (float)> onScaleChosen;

    void paint (juce::Graphics&) override;
    void resized() override;

private:
    class IconKey;
    void showPresetMenu();
    void showMainMenu();
    void startSave();
    void finishSave (bool save);

    BandModel& model;
    VernierAudioProcessor& proc;
    juce::Path wordmark;
    juce::Rectangle<float> wordmarkBounds;

    std::unique_ptr<IconKey> prevKey, nextKey, undoKey, redoKey, menuKey;
    vctl::MenuKey presetKey { "" };
    vctl::TextKey aKey { "A" }, bKey { "B" }, copyKey { "A > B" };
    vctl::MenuKey modeKey { "MODE" };
    vctl::LedKey bypassKey { "BYPASS" };
    juce::TextEditor saveField;
    vctl::TextKey saveOk { "SAVE" }, saveCancel { "CANCEL" };
    int counter = 0;

    JUCE_DECLARE_NON_COPYABLE_WITH_LEAK_DETECTOR (HeaderBar)
};
