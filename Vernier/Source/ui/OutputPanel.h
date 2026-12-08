#pragma once

#include "BandModel.h"
#include "Controls.h"

/** OUTPUT: gain scale (negative inverts the curve), output level, pan, auto gain (with the correction it applies),
    polarity and delta (hear only what the EQ changes). */
class OutputPanel : public juce::Component
{
public:
    explicit OutputPanel (BandModel& m) : model (m)
    {
        setTitle ("Output");
        for (juce::Component* c : std::initializer_list<juce::Component*> { &scale, &level, &pan, &autoKey, &polarityKey, &deltaKey })
            addAndMakeVisible (c);
        scale.setParameter (model.global (vparams::ids::gainScale));
        level.setParameter (model.global (vparams::ids::outGain));
        pan.setParameter (model.global (vparams::ids::outPan));
        autoKey.setParameter (model.global (vparams::ids::autoGain));
        polarityKey.setParameter (model.global (vparams::ids::polarity));
        deltaKey.setParameter (model.global (vparams::ids::delta));
        scale.setTooltip ("Gain scale: scales every band's gain (100 %: as set; 0: flat; negative: the curve inverted).");
        autoKey.setTooltip ("Auto gain: keeps the overall level steady while you EQ (from the static curve, so it does not pump).");
        deltaKey.setTooltip ("Delta: hear only what the EQ adds or removes.");
        polarityKey.setTooltip ("Invert the output polarity.");
    }

    void refresh()
    {
        const bool on = model.global (vparams::ids::autoGain)->getValue() > 0.5f;
        const float ag = on ? model.processor().getAutoGainDb() : 0.0f;
        if (std::abs (ag - agShown) > 0.05f || on != agOn) { agShown = ag; agOn = on; repaint (agArea().toNearestInt()); }
    }

    void resized() override
    {
        const int kw = ((int) getWidth() - 20) / 3;
        scale.setBounds (10, 30, kw, 92);
        level.setBounds (10 + kw, 30, kw, 92);
        pan.setBounds (10 + 2 * kw, 30, kw, 92);
        autoKey.setBounds (14, 142, 98, 24);
        polarityKey.setBounds (118, 142, 62, 24);
        deltaKey.setBounds (186, 142, (int) getWidth() - 200, 24);
    }

    void paint (juce::Graphics& g) override
    {
        Theme::panel (g, getLocalBounds().toFloat());
        g.setFont (Theme::label());
        g.setColour (Theme::textDim);
        g.drawText ("OUTPUT", juce::Rectangle<float> (16.0f, 8.0f, 100.0f, 18.0f), juce::Justification::centredLeft, false);
        if (agOn)
        {
            g.setFont (Theme::font (10.5f));
            g.setColour (Theme::text);
            g.drawText ("auto " + vparams::dbText (agShown), agArea(), juce::Justification::centredRight, false);
        }
    }

private:
    juce::Rectangle<float> agArea() const { return { (float) getWidth() - 120.0f, 8.0f, 106.0f, 18.0f }; }

    BandModel& model;
    vctl::Knob scale { "GAIN SCALE" }, level { "OUTPUT", true }, pan { "PAN", true };
    vctl::LedKey autoKey { "AUTO GAIN" }, polarityKey { "INVERT" }, deltaKey { "DELTA" };
    float agShown = 0.0f;
    bool agOn = false;
};
