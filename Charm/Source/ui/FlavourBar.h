#pragma once

#include <juce_audio_processors/juce_audio_processors.h>
#include <array>
#include <memory>

/**
    Flavour selector (428 x 50 design units): six mode keys bound to the "FLAVOUR" choice parameter.

    Each key is a hardware-style key with a small LED and the flavour's name. The selected key is latched
    in and its LED is lit in that flavour's colour; the LED fades over ~70 ms when the selection moves.

    Click selects (one undoable gesture). With keyboard focus: Left/Right (and Home/End) move the
    selection. Each chip is an accessible radio button with the flavour tagline as its tooltip.
*/
class FlavourBar : public juce::Component,
                   private juce::Timer
{
public:
    explicit FlavourBar (juce::AudioProcessorValueTreeState&);
    ~FlavourBar() override;

    /** The editor's current (cross-faded) accent; used for the keyboard focus ring. */
    void setAccent (juce::Colour);

    /** Currently selected flavour index (test hook). */
    int getSelected() const noexcept { return selected; }

    static constexpr int kWidth = 428, kHeight = 50, kNumChips = 6;

    //==============================================================================
    void paint (juce::Graphics&) override;
    void resized() override;
    bool keyPressed (const juce::KeyPress&) override;
    void focusGained (FocusChangeType) override;
    void focusLost (FocusChangeType) override;
    std::unique_ptr<juce::AccessibilityHandler> createAccessibilityHandler() override;

private:
    class Chip;

    void select (int index);
    void parameterChanged (float newValue);
    void chipStateChanged();
    void timerCallback() override;

    juce::RangedAudioParameter* param = nullptr;
    std::unique_ptr<juce::ParameterAttachment> attachment;

    std::array<std::unique_ptr<Chip>, kNumChips> chips;
    std::array<juce::Rectangle<float>, kNumChips> chipBounds;
    std::array<juce::Point<float>, kNumChips> ledCentres;
    std::array<juce::GlyphArrangement, kNumChips> labels;
    std::array<float, kNumChips> hoverAmount {}, selectAmount {};

    int selected = 0;
    bool showFocusRing = false;
    juce::Colour accent { 0xffe9a93b };   // focus ring (the lamp colour)
    double lastTickMs = 0.0;

    JUCE_DECLARE_NON_COPYABLE_WITH_LEAK_DETECTOR (FlavourBar)
};
