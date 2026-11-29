#include "PluginEditor.h"

GoboAudioProcessorEditor::GoboAudioProcessorEditor (GoboAudioProcessor& p)
    : AudioProcessorEditor (&p), processor (p)
{
    setLookAndFeel (&lnf);
    setSize (1000, 620);
}

GoboAudioProcessorEditor::~GoboAudioProcessorEditor()
{
    setLookAndFeel (nullptr);
}

void GoboAudioProcessorEditor::paint (juce::Graphics& g)
{
    g.fillAll (theme::bg);
}

void GoboAudioProcessorEditor::resized() {}
