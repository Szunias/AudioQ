#pragma once

#include <juce_audio_processors/juce_audio_processors.h>
#include "../dsp/GoboTelemetry.h"
#include "Controls.h"

class GoboAudioProcessor;

/**
    CONTROL strip (spec 6.10), laid out for 976 x 136 at 1x.

    Three groups separated by hairlines, each with an uppercase section label:
      REMOVE   Reduction (hero knob, amber arc), Residual, Floor
      MODEL    Speed, Path length, Lookahead / Source / Reference (stacked segmented),
               Proximity (dimmed unless Source is Close mic), Ref gate (small knob)
      OUTPUT   Listen (segmented, accent follows what you hear, with a one-line hint),
               Mix, Output

    All knobs share one caption line and one value line. Every control has a one-line
    plain-language description (tooltip and accessibility help), and Tab walks the
    controls left to right.

    setTelemetry() (message thread, ~30 Hz) only reflects state: it dims controls that
    currently have no effect and draws the live reference level as a small tick on the
    Ref gate knob, repainting just the affected areas.
*/
class ControlStrip : public juce::Component
{
public:
    explicit ControlStrip (GoboAudioProcessor& processor);
    ~ControlStrip() override;

    void setTelemetry (const GoboTelemetry& t);

    void paint (juce::Graphics&) override;
    void paintOverChildren (juce::Graphics&) override;
    void resized() override;

private:
    struct Group   { juce::String label; juce::Rectangle<int> area; };
    struct Caption { juce::String text, unit; juce::Rectangle<int> area; };

    static void placeKnob (ArcKnob& knob, juce::Rectangle<int> slot, int knobBox);
    void updateListen (int index);
    juce::Rectangle<int> gateMarkerBounds() const;

    juce::AudioProcessorValueTreeState& state;

    ArcKnob reduction, residual, floorKnob, speed, pathLength, proximity, refGate, mix, output;
    Segmented lookahead, source, reference, listen;

    std::atomic<float>* reductionValue = nullptr;
    std::atomic<float>* residualValue  = nullptr;
    std::atomic<float>* sourceValue    = nullptr;
    std::atomic<float>* listenValue    = nullptr;
    juce::RangedAudioParameter* gateParam = nullptr;

    std::array<Group, 3> groups;
    std::array<Caption, 4> captions;          // above the segmented controls
    juce::Rectangle<int> listenHintArea;
    juce::String listenHint;
    int listenIndex = -1;

    // Live reference level against the Ref gate, drawn on the knob's arc
    juce::Point<float> gateCentre;
    float gateRadius = 0.0f, gateStartAngle = 0.0f, gateEndAngle = 0.0f;
    float gateLevelDb = -120.0f;              // with meter ballistics
    float gateMarker = -1.0f;                 // 0..1 along the arc; < 0 hides it
    bool gateMarkerActive = false;

    JUCE_DECLARE_NON_COPYABLE_WITH_LEAK_DETECTOR (ControlStrip)
};
