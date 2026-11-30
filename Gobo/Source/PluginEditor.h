#pragma once

#include <juce_audio_processors/juce_audio_processors.h>
#include "PluginProcessor.h"
#include "ui/LookAndFeel.h"
#include "ui/HeaderBar.h"
#include "ui/PathView.h"
#include "ui/SpectrumView.h"
#include "ui/TimelineView.h"
#include "ui/ModelPanel.h"
#include "ui/ControlStrip.h"
#include "ui/RoutingOverlay.h"

/**
    GOBO editor. Everything is laid out on a 1000 x 620 design canvas that is
    scaled as a whole (75 % .. 200 %, fixed aspect ratio). A 30 Hz timer pulls
    the audio thread's telemetry and path snapshots and hands them to the views.
*/
class GoboAudioProcessorEditor : public juce::AudioProcessorEditor,
                                 private juce::Timer
{
public:
    explicit GoboAudioProcessorEditor (GoboAudioProcessor&);
    ~GoboAudioProcessorEditor() override;

    void paint (juce::Graphics&) override;
    void resized() override;
    bool keyPressed (const juce::KeyPress&) override;

    /** Pulls telemetry and updates every view (the timer calls this; tests may too). */
    void refreshFromProcessor();

    static constexpr int kDesignWidth  = 1000;
    static constexpr int kDesignHeight = 620;

private:
    void timerCallback() override { refreshFromProcessor(); }

    /** The unscaled design canvas; scaled with an AffineTransform. */
    struct Canvas : juce::Component
    {
        void paint (juce::Graphics& g) override { g.fillAll (theme::bg); }
    };

    GoboAudioProcessor& processor;
    PluginLookAndFeel lnf;
    juce::TooltipWindow tooltips { nullptr, 600 };

    Canvas canvas;
    HeaderBar header;
    PathView pathView;
    SpectrumView spectrumView;
    TimelineView timelineView;
    ModelPanel modelPanel;
    ControlStrip controlStrip;
    RoutingOverlay routingOverlay;

    unsigned lastPathSerial = 0;
    bool overlayShown = false;

    JUCE_DECLARE_NON_COPYABLE_WITH_LEAK_DETECTOR (GoboAudioProcessorEditor)
};
