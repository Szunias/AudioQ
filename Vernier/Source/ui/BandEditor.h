#pragma once

#include "BandModel.h"
#include "Controls.h"

/**
    The selected band's controls (bottom panel): shape, slope, placement, on / solo / delete, frequency, gain, Q,
    and the dynamics section (dynamic on, side-chain, above / below, threshold, range, ratio, attack, release)
    with a live meter of the detector level against the threshold and the band's current gain change.
    Controls that do not apply to the band's shape are shown dimmed, not hidden, so the layout never jumps.
*/
class BandEditor : public juce::Component, private juce::ChangeListener, private juce::AudioProcessorParameter::Listener
{
public:
    BandEditor (BandModel&, EditorState&);
    ~BandEditor() override;

    void refresh();   // ~60 Hz: live meter, dimming

    void paint (juce::Graphics&) override;
    void resized() override;

private:
    void changeListenerCallback (juce::ChangeBroadcaster*) override { bind(); }
    void bind();
    juce::Rectangle<float> meterArea() const;

    BandModel& model;
    EditorState& state;
    int bound = -2;
    bool slopeShownUsed = true;

    vctl::MenuKey shapeKey { "SHAPE" }, slopeKey { "SLOPE" };
    vctl::ChoiceKeys placeKeys { juce::StringArray { "ST", "L", "R", "M", "S" } };
    vctl::LedKey onKey { "ON" }, dynKey { "DYNAMIC" }, autoKey { "AUTO" };
    vctl::TextKey soloKey { "SOLO" }, deleteKey { "DELETE" }, prevKey { "<" }, nextKey { ">" };
    vctl::ChoiceKeys scKeys { juce::StringArray { "INT", "EXT" } };
    vctl::ChoiceKeys belowKeys { juce::StringArray { "ABOVE", "BELOW" } };
    vctl::Knob freq { "FREQ" }, gain { "GAIN", true }, q { "Q" };
    vctl::Knob thresh { "THRESH" }, range { "RANGE", true }, ratio { "RATIO" }, attack { "ATTACK" }, release { "RELEASE" };

    float levelShown = -120.0f, offsetShown = 0.0f;

    // AUTO threshold: while lit, the threshold follows a percentile of the band's detector level, in one host
    // gesture. Any other edit of that threshold (the THRESH knob, the table, undo, a preset) ends the learn first.
    void setAutoLearning (bool on);
    void learnThreshold();
    void parameterValueChanged (int, float) override {}
    void parameterGestureChanged (int, bool starting) override;
    juce::RangedAudioParameter* autoParam = nullptr;   // the threshold being learned, while its gesture is open
    int autoBand = -1;
    std::vector<float> autoLevels;
    int autoFrames = 0;

    JUCE_DECLARE_NON_COPYABLE_WITH_LEAK_DETECTOR (BandEditor)
};
