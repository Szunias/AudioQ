#pragma once

#include "PluginProcessor.h"
#include "ui/Theme.h"
#include "ui/LookAndFeel.h"
#include "ui/HeaderBar.h"
#include "ui/ListenPanel.h"
#include "ui/MagicKnob.h"
#include "ui/FlavourBar.h"
#include "ui/ControlPanel.h"
#include "ui/BottomStrip.h"

/**
    CHARM editor. A fixed 880 x 560 design canvas scaled as a whole (660 x 420 .. 1760 x 1120).

      header        (0, 0, 880, 48)       logo, presets, Surprise, undo/redo, bypass, size
      listen panel  (14, 60, 200, 420)    the assistant
      magic knob    (226, 60, 428, 362)   the hero control + reactive aura
      flavour bar   (226, 430, 428, 50)   six flavour chips
      control panel (666, 60, 200, 420)   tone, mix, mix-ready, output, auto gain, tempo, throw
      bottom strip  (14, 492, 852, 54)    what MAGIC is doing + loudness / ducking meters

    A 60 Hz timer pulls telemetry and the visualisation tap from the processor and feeds the views;
    the accent colour cross-fades when the flavour changes.
*/
class CharmAudioProcessorEditor : public juce::AudioProcessorEditor,
                                  private juce::Timer
{
public:
    explicit CharmAudioProcessorEditor (CharmAudioProcessor&);
    ~CharmAudioProcessorEditor() override;

    void paint (juce::Graphics&) override;
    void resized() override;

    static constexpr int kDesignW = 880, kDesignH = 560;

    /** Test hook: one synchronous refresh as the timer would do it. */
    void refreshFromProcessor();

private:
    void timerCallback() override { refreshFromProcessor(); }
    void setScale (float s);

    CharmAudioProcessor& proc;
    CharmLookAndFeel lnf;

    juce::Component canvas;   // everything lives on the design canvas, scaled by a transform
    HeaderBar header;
    ListenPanel listen;
    MagicKnob magic;
    FlavourBar flavours;
    ControlPanel controls;
    BottomStrip bottom;

    std::vector<float> visWet, visDry;
    charm::CharmTelemetry telemetry;
    double lastFrameMs = -1.0e9;   // when the last fresh telemetry frame arrived
    float accentPos = 0.0f;   // animated flavour index (cross-fade)
    juce::Image backdrop;     // cached background (grain + vignette), rebuilt on resize
    juce::Image bloom;        // low-resolution radial accent bloom, re-tinted when the accent moves
    juce::Colour bloomColour;
    juce::Image composite;    // backdrop + bloom, rebuilt when the accent or the size changes
    juce::Colour compositeColour;
    juce::TooltipWindow tooltipWindow { this, 600 };

    std::unique_ptr<juce::ComponentBoundsConstrainer> constrainer;

    JUCE_DECLARE_NON_COPYABLE_WITH_LEAK_DETECTOR (CharmAudioProcessorEditor)
};
