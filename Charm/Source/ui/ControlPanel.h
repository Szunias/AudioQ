#pragma once

#include <juce_audio_processors/juce_audio_processors.h>
#include "../dsp/Telemetry.h"
#include <memory>

/**
    The right-hand panel (200 x 420 design units): "FINE TUNE".

        TONE   MIX          small arc knobs (bipolar arcs for Tone and Output)
        MIX-READY  OUTPUT   Mix-Ready carries a tiny live ducking meter (0 .. -12 dB)
        [AUTO GAIN]  +1.8 dB
        [120.0 BPM]  [SYNC] host tempo readout ("HOST 124.0 BPM") or a draggable / typeable BPM
        [   THROW   ]       momentary dub throw, glows with the throw envelope

    Every control is bound to its parameter through a ParameterAttachment (gestures + undo via the
    APVTS undo manager). Knobs: drag (Shift / Ctrl / Cmd = fine), wheel, double-click = default.
    Keyboard: Tab reaches every control (focus ring); knobs and tempo take arrows / Page Up / Down /
    Home / End (Delete = default; Return types a tempo), THROW is held with Space or Return.
*/
class ControlPanel : public juce::Component
{
public:
    explicit ControlPanel (juce::AudioProcessorValueTreeState&);
    ~ControlPanel() override;

    /** Called by the editor at 60 Hz. Repaints only what visibly changed. */
    void setTelemetry (const charm::CharmTelemetry&);
    /** Current flavour accent (cross-fading); repaints when it moves noticeably. */
    void setAccent (juce::Colour);

    void paint (juce::Graphics&) override;
    void resized() override;

private:
    class ArcKnob;
    class Pill;
    class TempoField;
    class ThrowPad;

    void updateGainText (const charm::CharmTelemetry&);

    juce::AudioProcessorValueTreeState& apvts;

    std::unique_ptr<ArcKnob> toneKnob, mixKnob, duckKnob, outputKnob;
    std::unique_ptr<Pill> autoGainPill, syncPill;
    std::unique_ptr<juce::ButtonParameterAttachment> autoGainAttachment, syncAttachment;
    std::unique_ptr<TempoField> tempoField;
    std::unique_ptr<ThrowPad> throwPad;

    juce::Colour accent { 0xffffb547 };
    juce::String gainText;
    juce::Rectangle<int> gainTextArea;
    float duckShown = 0.0f;
    int frameCounter = 0;

    JUCE_DECLARE_NON_COPYABLE_WITH_LEAK_DETECTOR (ControlPanel)
};
