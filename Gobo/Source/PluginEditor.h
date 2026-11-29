#pragma once

#include <juce_audio_processors/juce_audio_processors.h>
#include "PluginProcessor.h"
#include "ui/LookAndFeel.h"

class GoboAudioProcessorEditor : public juce::AudioProcessorEditor
{
public:
    explicit GoboAudioProcessorEditor (GoboAudioProcessor&);
    ~GoboAudioProcessorEditor() override;

    void paint (juce::Graphics&) override;
    void resized() override;

private:
    GoboAudioProcessor& processor;
    PluginLookAndFeel lnf;

    JUCE_DECLARE_NON_COPYABLE_WITH_LEAK_DETECTOR (GoboAudioProcessorEditor)
};
