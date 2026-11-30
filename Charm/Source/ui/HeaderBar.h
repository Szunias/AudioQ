#pragma once

#include "../PluginProcessor.h"
#include <functional>
#include <memory>
#include <vector>

/**
    The header (880 x 48 design units).

    Left: the CHARM wordmark (vector, wide-kerned, with an accent spark) and "by Szunio".
    Centre: preset browser  < [CATEGORY  Name *  v] >  (menu grouped by category, factory then User,
            "Save preset..." and "Open preset folder"; "*" when the sound differs from the preset).
    Right: SURPRISE (click = new variation, Shift-click / right-click = different flavour too),
           undo / redo, BYPASS, and a menu with UI size (75..200 %) and About.
*/
class HeaderBar : public juce::Component
{
public:
    explicit HeaderBar (CharmAudioProcessor&);
    ~HeaderBar() override;

    /** Called by the editor at 60 Hz: undo/redo state, preset name / modified flag, small animations. */
    void refresh();
    void setAccent (juce::Colour);

    /** UI size chosen from the menu (0.75, 1.0, 1.25, 1.5 or 2.0). */
    std::function<void (float)> onScaleChosen;

    void paint (juce::Graphics&) override;
    void resized() override;

private:
    class IconButton;
    class PresetButton;
    class SurpriseButton;

    void showPresetMenu();
    void showMainMenu();
    void showSaveDialog();
    void showAbout();
    void showMessage (const juce::String& title, const juce::String& text);
    void savePreset (const juce::String& name);
    void confirmOverwrite (const juce::String& name);
    void openDialog (std::unique_ptr<juce::AlertWindow>, std::function<void (int)> onResult);
    void updatePresetDisplay();
    bool soundDiffersFromPreset() const;
    void buildWordmark();

    CharmAudioProcessor& proc;

    std::unique_ptr<IconButton> prevButton, nextButton, undoButton, redoButton, bypassButton, menuButton;
    std::unique_ptr<PresetButton> presetButton;
    std::unique_ptr<SurpriseButton> surpriseButton;
    std::unique_ptr<juce::ButtonParameterAttachment> bypassAttachment;
    std::unique_ptr<juce::AlertWindow> dialog;

    std::vector<juce::RangedAudioParameter*> soundParams;   // what a preset stores (session params excluded)

    juce::Path wordmark, spark;
    juce::Rectangle<float> wordmarkBounds;
    juce::Point<float> sparkCentre;
    juce::Colour accent { 0xffffb547 };
    juce::String undoTip, redoTip;
    int slowCounter = 0;
    bool bypassedShown = false;

    JUCE_DECLARE_NON_COPYABLE_WITH_LEAK_DETECTOR (HeaderBar)
};
