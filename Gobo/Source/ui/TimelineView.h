#pragma once

#include <juce_gui_basics/juce_gui_basics.h>
#include "../dsp/GoboTelemetry.h"

#include <array>
#include <cstdint>
#include <vector>

/**
    REMOVAL TIMELINE (spec 6.8), laid out for 640 x 74 at 1x.

    A scrolling heatmap of the last 10 s, newest at the right, one pixel column per
    1/51 s of audio (the plot is 512 px wide at 1x):
      - y: the engine's ERB bands, low at the bottom;
      - amber intensity: modelled bleed level in the input, -80 .. -20 dBFS;
      - cyan 1 px outline: where the bleed still leaks at the output (> -60 dBFS). Bands the
        wanted source dominates are excluded (the output level there is the source, not the
        leak), and a 40 dB/s release joins transient leaks into readable regions;
      - a 6 px lane below: the engine state (learning amber, tracking cyan 50 %,
        hold cyan, local source grey, guard warn, listening / no reference dark).

    pushFrame() is called on the message thread (~30 Hz). It advances by the audio time
    that actually elapsed (frameCounter steps x 2 hops) and stores the new columns in a
    ring history. paint() renders only the columns that arrived since the last paint
    into a ring-buffered juce::Image at the physical pixel scale, then blits its two parts
    (oldest..end, start..newest) into a contiguous strip that is drawn in one call, so no
    seam shows at fractional UI scales.

    Click (or Space / Return when focused) toggles freeze. While frozen, the view keeps
    showing a snapshot of the moment it froze (new frames are still recorded and appear
    on unfreeze) and hovering shows a readout: time ago, band, bleed in -> out, state.
*/
class TimelineView : public juce::Component,
                     public juce::TooltipClient
{
public:
    TimelineView();
    ~TimelineView() override;

    /** New telemetry (message thread). Frames whose frameCounter did not change are ignored. */
    void pushFrame (const GoboTelemetry& t);

    bool isFrozen() const noexcept { return frozen; }
    void setFrozen (bool shouldFreeze);

    /** Seconds of audio across the plot width. */
    static constexpr double kSpanSeconds = 10.0;

    //==============================================================================
    void paint (juce::Graphics&) override;
    void resized() override;
    void mouseDown (const juce::MouseEvent&) override;
    void mouseMove (const juce::MouseEvent&) override;
    void mouseExit (const juce::MouseEvent&) override;
    bool keyPressed (const juce::KeyPress&) override;
    void focusGained (FocusChangeType) override { repaint(); }
    void focusLost (FocusChangeType) override   { repaint(); }
    juce::String getTooltip() override;
    std::unique_ptr<juce::AccessibilityHandler> createAccessibilityHandler() override;

private:
    static constexpr int kMaxBands = GoboTelemetry::kMaxBands;

    /** Ring of columns. Column c (counted since the last clear) lives in slot c % columns. */
    struct History
    {
        int columns = 0;
        int numBands = 0;
        unsigned serial = 0;                    // changes whenever the history is cleared
        juce::int64 total = 0;                  // columns written since the last clear
        std::array<float, kMaxBands> bandHz {};
        std::vector<float> bleed, residual;     // slot-major, kMaxBands per slot: dBFS as published
        std::vector<float> leak;                // leak envelope that drives the outline (dBFS)
        std::vector<uint8_t> dominant;          // 1 where the wanted source dominates the band
        std::vector<uint8_t> state;             // GoboTelemetry::State per slot

        int  slotOf (juce::int64 c) const noexcept   { return (int) (c % columns); }
        bool holds (juce::int64 c) const noexcept    { return columns > 0 && c >= 0 && c < total && c >= total - columns; }
        juce::int64 oldest() const noexcept          { return total - columns; }
        const float* bleedAt (int slot) const noexcept    { return bleed.data() + (size_t) slot * kMaxBands; }
        const float* residualAt (int slot) const noexcept { return residual.data() + (size_t) slot * kMaxBands; }
        const float* leakAt (int slot) const noexcept     { return leak.data() + (size_t) slot * kMaxBands; }
        const uint8_t* dominantAt (int slot) const noexcept { return dominant.data() + (size_t) slot * kMaxBands; }
    };

    const History& shown() const noexcept { return frozen ? frozenHistory : live; }
    void clearHistory (History& h, int columns);
    void writeColumns (int count, uint8_t state);

    // geometry
    float bandToY (float bandPos, int numBands) const noexcept;
    float hzToBandPos (const History& h, float hz) const noexcept;

    // heatmap image (ring buffer, rendered lazily in paint)
    void updateHeatmap (float scale, const History& h);
    void updateStrip (const History& h);
    void mapRows (const History& h, int rows);
    void renderColumn (juce::Image::BitmapData& data, int x, const History& h, juce::int64 column);
    void computeLeak (const History& h, juce::int64 column, std::vector<uint8_t>& out) const;
    bool isLeakEdge (int row) const noexcept;
    float sampleRow (const float* bands, int row) const noexcept;

    // drawing
    void rebuildBackground (float scale, const History& h);
    void renderBackground (juce::Graphics&, float scale, const History& h) const;
    void drawHeatmap (juce::Graphics&, const History& h, float scale) const;
    void drawStateLane (juce::Graphics&, const History& h) const;
    void drawStatus (juce::Graphics&) const;
    void drawReadout (juce::Graphics&, const History& h) const;

    // hover readout (frozen only)
    void updateHover (juce::Point<float> pos);
    void clearHover();
    juce::String describeColumn (const History& h, juce::int64 column, int band) const;

    //==============================================================================
    History live, frozenHistory;
    bool frozen = false;
    unsigned serialCounter = 0;
    unsigned lastFrameCounter = 0;
    double columnCarry = 0.0;                   // fractional columns not yet written
    std::array<float, kMaxBands> inBleed {}, inResidual {}, inLeak {}, leakEnvelope {};
    std::array<uint8_t, kMaxBands> inDominant {};

    juce::Rectangle<int>   plotArea, laneArea;
    juce::Rectangle<float> plot, lane;

    // static layer (panel, legend, band axis), rendered at the physical pixel scale
    juce::Image background;
    float backgroundScale = 0.0f;
    unsigned backgroundSerial = 0;

    // ring image: one column per history slot, one row per physical pixel of the plot height;
    // strip: the same columns in time order (oldest at the left), rebuilt when the ring changes
    juce::Image heatmap, strip;
    bool stripDirty = true;
    float heatmapScale = 0.0f;
    unsigned heatmapSerial = 0;
    juce::int64 renderedTotal = -1;            // history.total the image reflects (-1: needs a full render)
    int edgeRows = 1;                           // outline thickness in image rows (1 px at 1x)
    std::vector<int>   rowBand;                 // per image row: lower band index ...
    std::vector<float> rowFrac;                 // ... and interpolation weight towards the next band
    std::vector<uint8_t> leakPrev, leakCur, leakNext;
    std::array<juce::PixelARGB, 256> ramp {};
    juce::PixelARGB emptyPixel, edgePixel;

    // hover (frozen only)
    juce::int64 hoverColumn = -1;               // column under the mouse, -1 for none
    int hoverBand = -1;                         // band under the mouse, -1 over the state lane
    juce::String readoutText;

    JUCE_DECLARE_NON_COPYABLE_WITH_LEAK_DETECTOR (TimelineView)
};
