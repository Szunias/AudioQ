#pragma once

#include <juce_gui_basics/juce_gui_basics.h>
#include "../dsp/Telemetry.h"
#include <array>

/**
    The bottom strip (852 x 54 design units).

    Left (~60 %): "ENGINE" and five segmented LED meters (DRIVE, ECHO, SPACE, MOTION, WIDTH) that show
    how deep each stage works while signal passes through it (dark in silence); the echo meter also shows its
    timing ("1/8. 281 ms").
    Right (~40 %): IN / OUT level meters (30 LED segments, -60..0 dBFS, peak hold) with a dBFS scale, and
    short-term loudness readouts. Purely informative (no parameters).
*/
class BottomStrip : public juce::Component,
                    public juce::TooltipClient
{
public:
    BottomStrip();
    ~BottomStrip() override;

    /** Called by the editor at 60 Hz. Smooths, then repaints only the parts that visibly moved. */
    void setTelemetry (const charm::CharmTelemetry&);
    void setAccent (juce::Colour);

    void paint (juce::Graphics&) override;
    void resized() override;
    juce::String getTooltip() override;

private:
    struct Meter
    {
        float level = -60.0f, drawn = -60.0f;   // dBFS, displayed
        float peak = -60.0f, peakDrawn = -60.0f;
        double holdUntil = 0.0;
    };

    void stepMeter (Meter&, float targetDb, float dt, double now) noexcept;
    void updateTexts (const charm::CharmTelemetry&);
    void drawMeter (juce::Graphics&, const Meter&, juce::Rectangle<float>, bool isOut);

    static constexpr int kNumBars = 5, kSegments = 14;   // activity meters: 14 LED segments each
    std::array<float, kNumBars> barShown {}, barDrawn {};
    std::array<juce::Rectangle<float>, kNumBars> barTrack, barHead;
    Meter inMeter, outMeter;
    juce::Rectangle<float> inTrack, outTrack, inReadout, outReadout, scaleRow, leftArea, rightArea;

    juce::String echoText, inText, outText;
    float presence = 0.0f;   // 0..1: signal passing (input or wet bus above about -60 dBFS)
    juce::Colour accent { 0xffe9a93b };
    double lastTime = 0.0;
    int textCounter = 0;

    JUCE_DECLARE_NON_COPYABLE_WITH_LEAK_DETECTOR (BottomStrip)
};
