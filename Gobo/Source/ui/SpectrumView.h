#pragma once

#include <juce_audio_processors/juce_audio_processors.h>
#include "../dsp/GoboTelemetry.h"
#include "Theme.h"

/**
    SPECTRUM panel (spec 6.7), laid out for 640 x 140 at 1x.

    Left axis, -90..0 dBFS on a 20 Hz..20 kHz log axis:
      - mic input (micLine, 1 px), modelled bleed (amber fill), output (cyan, 1.5 px).
    Right axis, 0..60 dB drawn top-down:
      - dB removed per ERB band (amber steps) and the linear ceiling (dotted).

    Two focus handles edit FOCUS_LOW / FOCUS_HIGH (drag, Shift/Ctrl/Cmd for fine,
    arrow keys when focused, double-click resets the band to 20 Hz..20 kHz).
    Outside the band the plot is dimmed with the same 1/3-octave raised-cosine
    shoulders the engine applies. Hovering the plot shows a crosshair and a
    plain-language description of the ERB band under the mouse.

    setTelemetry() is called on the message thread (~30 Hz); the view smooths the
    spectra, rebuilds its paths only when something changed and repaints then.
*/
class SpectrumView : public juce::Component
{
public:
    explicit SpectrumView (juce::AudioProcessorValueTreeState& apvts);
    ~SpectrumView() override;

    void setTelemetry (const GoboTelemetry& t);

    void paint (juce::Graphics&) override;
    void resized() override;
    void mouseMove (const juce::MouseEvent&) override;
    void mouseDrag (const juce::MouseEvent&) override;
    void mouseExit (const juce::MouseEvent&) override;
    std::unique_ptr<juce::AccessibilityHandler> createAccessibilityHandler() override;

private:
    class FocusHandle;
    using Spectrum = std::array<float, GoboTelemetry::kSpectrumPoints>;

    // geometry
    float hzToX (float hz) const noexcept;
    float xToHz (float x) const noexcept;
    float dbToY (float db) const noexcept;
    float removedToY (float db) const noexcept;
    int   bandAt (float hz) const noexcept;

    // focus band editing (message thread)
    juce::RangedAudioParameter& edgeParam (bool high) const noexcept;
    float edgeHz (bool high) const noexcept { return high ? focusHighHz : focusLowHz; }
    float setEdge (bool high, float hz);
    void  beginEdgeGesture (bool high);
    void  endEdgeGesture (bool high);
    void  setEdgeAsGesture (bool high, float hz);
    void  resetFocusBand();
    void  focusParameterChanged (bool high, float hz);
    void  updateHandleBounds();

    // drawing
    void rebuildBackground (float scale);
    void renderBackground (juce::Graphics&, float scale) const;
    void drawLegend (juce::Graphics&) const;
    void rebuildDataPaths();
    void buildSpectrumPath (juce::Path& p, const Spectrum& s, bool closeToBottom) const;
    void drawFocusDim (juce::Graphics&) const;
    void drawFocusHandle (juce::Graphics&, const FocusHandle&) const;
    void drawInfoBox (juce::Graphics&) const;

    void setHover (juce::Point<float> pos);
    void updateHoverInfo();

    //==============================================================================
    juce::UndoManager* undoManager = nullptr;
    juce::RangedAudioParameter* lowParam  = nullptr;
    juce::RangedAudioParameter* highParam = nullptr;
    float focusLowHz = 20.0f, focusHighHz = 20000.0f;

    // The attachments call into the handles, so they are declared after them (destroyed first)
    std::unique_ptr<FocusHandle> lowHandle, highHandle;
    std::unique_ptr<juce::ParameterAttachment> lowAttachment, highAttachment;

    juce::Rectangle<int>   plotArea;
    juce::Rectangle<float> plot;

    // telemetry (sanitised copy) and the smoothed spectra actually drawn
    GoboTelemetry latest;
    bool hasTelemetry = false;
    float peakMicDb = -120.0f;
    Spectrum micS {}, modelS {}, outS {};
    std::array<float, GoboTelemetry::kMaxBands + 1> bandEdgeX {};

    // data layers, rebuilt only when the data changes (storage is reused)
    juce::Path scratch, micStroke, outStroke, modelFill, modelEdge, removedStroke, ceilingDots;

    // static layer, rendered at the physical pixel scale
    juce::Image background;
    float backgroundScale = 0.0f;

    // hover
    bool hovering = false;
    juce::Point<float> hoverPos;
    int hoverBand = -1;
    juce::String infoPlain;
    juce::TextLayout infoLayout;

    JUCE_DECLARE_NON_COPYABLE_WITH_LEAK_DETECTOR (SpectrumView)
};
