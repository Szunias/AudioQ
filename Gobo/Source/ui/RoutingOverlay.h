#pragma once

#include <juce_gui_basics/juce_gui_basics.h>
#include "Theme.h"

/**
    Routing overlay (spec 6.11): shown by the editor while the sidechain carries no
    reference. Sized over the PATH + SPECTRUM area (~640 x 328 at 1x).

    A calm card centred in a soft scrim: "Connect the bleed source", three numbered
    steps and an expandable "DAW notes" section with one line per host. Only the card
    takes the mouse (hitTest), so everything around it stays usable.

    The content is static; paint() skips the card entirely when only the scrim
    around it needs repainting (the views underneath keep updating).
*/
class RoutingOverlay : public juce::Component
{
public:
    RoutingOverlay();
    ~RoutingOverlay() override;

    void paint (juce::Graphics&) override;
    void resized() override;
    bool hitTest (int x, int y) override;
    std::unique_ptr<juce::AccessibilityHandler> createAccessibilityHandler() override;

private:
    class NotesToggle;

    struct Step
    {
        juce::AttributedString text;
        juce::TextLayout layout;
        juce::Rectangle<float> badge, body;
        bool highlight = false;              // the step that supplies the missing reference
    };

    void layoutCard();

    std::array<Step, 3> steps;
    juce::Rectangle<int> card;
    juce::Rectangle<float> titleArea, statusArea, notesArea;
    float dividerY = 0.0f;
    std::unique_ptr<NotesToggle> notesToggle;
    bool notesOpen = false;

    JUCE_DECLARE_NON_COPYABLE_WITH_LEAK_DETECTOR (RoutingOverlay)
};
