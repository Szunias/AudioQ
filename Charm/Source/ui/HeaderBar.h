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

    /** The Save preset dialog (also opened from the preset menu) and the About box. Dialogs are local to this
        editor: an overlay on the editor's canvas that blocks only this editor (never the host or another CHARM
        instance, as an app-modal window would), with Return / Escape for the default / cancel button. */
    void showSaveDialog();
    void showAbout();
    /** The open dialog's overlay (nullptr when none is open). */
    juce::Component* getOpenDialog() const noexcept;

private:
    class IconButton;
    class PresetButton;
    class SurpriseButton;
    class Dialog;
    struct DialogButton { juce::String text; int result; };

    void showPresetMenu();
    void showMainMenu();
    void showMenu (juce::PopupMenu&, juce::Component& target, int minWidth, std::function<void (int)> onResult);
    void showMessage (const juce::String& title, const juce::String& text);
    void savePreset (const juce::String& name);
    void confirmOverwrite (const juce::String& name);
    /** Opens a dialog; onResult receives the button's result (0 for Escape) and the text field's contents. */
    void openDialog (const juce::String& title, const juce::String& message, std::vector<DialogButton> buttons,
                     bool withTextField, const juce::String& initialText,
                     std::function<void (int, const juce::String&)> onResult);
    void closeDialog (int result);
    /** Message thread: re-reads the user preset folder (other instances may have saved since). */
    void rescanPresets();
    void updatePresetDisplay();
    bool soundDiffersFromPreset() const;
    void buildWordmark();

    CharmAudioProcessor& proc;

    std::unique_ptr<IconButton> prevButton, nextButton, undoButton, redoButton, bypassButton, menuButton;
    std::unique_ptr<PresetButton> presetButton;
    std::unique_ptr<SurpriseButton> surpriseButton;
    std::unique_ptr<juce::ButtonParameterAttachment> bypassAttachment;
    std::unique_ptr<Dialog> dialog;
    std::unique_ptr<Dialog> retired;   // closed by one of its own buttons / keys: deleted once that call has returned
    std::function<void (int, const juce::String&)> dialogResult;
    juce::Component::SafePointer<juce::Component> openMenu;   // our popup menu window while it is showing
    juce::String attachTried;          // detached preset name a rescan has already been tried for

    std::vector<juce::RangedAudioParameter*> soundParams;   // what a preset stores (session params excluded)

    juce::Path wordmark, spark;
    juce::Rectangle<float> wordmarkBounds;
    juce::Point<float> sparkCentre;
    juce::Colour accent { 0xffffb547 };
    juce::String undoTip, redoTip;
    int slowCounter = 0, attachPoll = 0;
    bool bypassedShown = false;

    JUCE_DECLARE_NON_COPYABLE_WITH_LEAK_DETECTOR (HeaderBar)
};
