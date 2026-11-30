#pragma once

#include <juce_audio_processors/juce_audio_processors.h>
#include "Theme.h"

/**
    Reusable controls bound to APVTS parameters.

    ArcKnob     rotary knob + caption above + value text below (click to type).
                Vertical drag (200 px full range), Shift/Ctrl/Cmd for fine,
                wheel, double-click resets, tooltip = description + units.
    Segmented   a row of connected pill segments for an AudioParameterChoice
                (or a subset of its choices), one undo gesture per click.
*/
class ArcKnob : public juce::Component,
                private juce::Slider::Listener
{
public:
    ArcKnob (juce::AudioProcessorValueTreeState& state, const juce::String& paramId,
             const juce::String& caption, const juce::String& description,
             juce::Colour valueColour = theme::text);
    ~ArcKnob() override;

    void resized() override;
    void paint (juce::Graphics&) override;

    juce::Slider& getSlider() noexcept { return slider; }
    void setBipolar (bool b);
    /** Dims the knob (e.g. Proximity when Source is not Close mic). */
    void setDimmed (bool shouldDim);

    static constexpr int kCaptionHeight = 14;
    static constexpr int kValueHeight   = 16;

private:
    void sliderValueChanged (juce::Slider*) override;
    void updateValueText();

    juce::AudioProcessorValueTreeState& apvts;
    juce::RangedAudioParameter* param = nullptr;
    juce::Slider slider;
    juce::Label value;
    juce::String caption;
    std::unique_ptr<juce::AudioProcessorValueTreeState::SliderAttachment> attachment;
    bool dimmed = false;

    JUCE_DECLARE_NON_COPYABLE_WITH_LEAK_DETECTOR (ArcKnob)
};

//==============================================================================
class Segmented : public juce::Component,
                  public juce::SettableTooltipClient
{
public:
    /** choices: display labels for each choice index of the parameter (same order). */
    Segmented (juce::AudioProcessorValueTreeState& state, const juce::String& paramId,
               const juce::StringArray& labels, const juce::String& description);
    ~Segmented() override;

    void paint (juce::Graphics&) override;
    void resized() override;
    void mouseDown (const juce::MouseEvent&) override;
    void mouseMove (const juce::MouseEvent&) override;
    void mouseExit (const juce::MouseEvent&) override;
    bool keyPressed (const juce::KeyPress&) override;
    void focusGained (FocusChangeType) override { repaint(); }
    void focusLost (FocusChangeType) override   { repaint(); }

    std::unique_ptr<juce::AccessibilityHandler> createAccessibilityHandler() override;

    int getSelectedIndex() const noexcept { return selected; }
    /** Accent for the selected segment (default amber). */
    void setAccent (juce::Colour c) { accent = c; repaint(); }

private:
    int segmentAt (juce::Point<int>) const;
    void choose (int index);

    juce::RangedAudioParameter* param = nullptr;
    juce::StringArray labels;
    std::unique_ptr<juce::ParameterAttachment> attachment;
    int selected = 0, hover = -1;
    juce::Colour accent { theme::amber };

    JUCE_DECLARE_NON_COPYABLE_WITH_LEAK_DETECTOR (Segmented)
};
