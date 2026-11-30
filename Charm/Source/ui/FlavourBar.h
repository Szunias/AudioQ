#pragma once

#include <juce_audio_processors/juce_audio_processors.h>
#include <array>
#include <memory>

/**
    Flavour selector (428 x 50 design units): six pill chips bound to the "FLAVOUR" choice parameter.

    Each chip carries a small line glyph (tape reels, cloud, sparkle, flame, double arrow,
    speaker with echo arcs) and its short name. The selected chip is tinted with its own flavour
    colour, outlined and softly glowing; the others sit back in bg2 with dim text and lift a
    little on hover. Selection and hover changes ease in over ~150 ms.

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
    std::array<juce::Path, kNumChips> chipShapes, glyphs;
    std::array<juce::AffineTransform, kNumChips> glyphPlacement;
    std::array<juce::GlyphArrangement, kNumChips> labels;
    std::array<float, kNumChips> hoverAmount {}, selectAmount {};

    int selected = 0;
    bool showFocusRing = false;
    juce::Colour accent { 0xffffb547 };
    double lastTickMs = 0.0;

    JUCE_DECLARE_NON_COPYABLE_WITH_LEAK_DETECTOR (FlavourBar)
};
