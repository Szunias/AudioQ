#pragma once

#include <juce_gui_basics/juce_gui_basics.h>
#include "../dsp/GoboTelemetry.h"
#include "../dsp/PathAnalysis.h"

#include <array>
#include <functional>
#include <vector>

/**
    PATH panel (spec 6.6), GOBO's signature view. 640 x 180 at 1x.

    Reads the learned bleed path (filter Main 0 <- Ref) the way an acoustician would:
      - the impulse response as a filled, signed peak-hold waveform (amber: lobes above zero
        at 85 %, below at 55 %); in dual mode the Ref R path is overlaid as a dashed outline;
      - bottom axis in ms (the lookahead region, i.e. negative time, is hatched), top axis
        "≈ distance" in metres, left axis auto-scaled linear amplitude, right axis 0..-60 dB
        for the Schroeder decay;
      - the direct-path hairline with its readout chip (top right), the Schroeder decay curve
        (cyan) and RT60 in the header legend;
      - a debounced warning chip when the reference arrives late or the path is unclear
        (a real button: click or Enter invokes onFindOffset);
      - calm, state-aware guidance before any path has been learned;
      - a hover readout (time, distance, level) for inspecting reflections, and tooltips
        explaining the header readouts.

    Both setters run on the message thread and rebuild geometry only when the data actually
    changed. paint() blits a cached static layer (panel, grid, fixed axes; rendered at the
    physical pixel scale) and fills prebuilt paths. A private timer runs only while the
    amplitude scale glides towards a new value.
*/
class PathView : public juce::Component,
                 public juce::TooltipClient,
                 private juce::Timer
{
public:
    PathView();

    /** New learned path. Copies the taps and re-runs PathAnalysis on trace 0, but only when
        snapshot.serial changed and the taps actually differ from the previous snapshot. */
    void setPath (const GoboPathSnapshot& snapshot);

    /** Engine state (empty-state text), reference activity (warning chip), sample rate. */
    void setTelemetry (const GoboTelemetry& t);

    /** Latest analysis of trace 0; delayMs and distanceM already include the reference offset. */
    const PathAnalysis& getAnalysis() const noexcept { return analysis; }

    /** Invoked when the user clicks the late / unclear-path warning chip. */
    std::function<void()> onFindOffset;

    //==============================================================================
    void paint (juce::Graphics&) override;
    void resized() override;
    void mouseMove (const juce::MouseEvent&) override;
    void mouseExit (const juce::MouseEvent&) override;
    juce::String getTooltip() override;
    std::unique_ptr<juce::AccessibilityHandler> createAccessibilityHandler() override;

private:
    /** "Reference late or offset" chip: a real button (focusable, accessible), warn border. */
    class WarningChip : public juce::Button
    {
    public:
        WarningChip();
        int getPreferredWidth() const noexcept { return preferredWidth; }
        void paintButton (juce::Graphics&, bool isHighlighted, bool isDown) override;
        void resized() override;

    private:
        juce::TextLayout layout;
        juce::Path glyph;
        int preferredWidth = 0;
    };

    /** Time axis of the current snapshot, in ms (reference offset included). */
    struct TimeAxis
    {
        double t0 = 0.0;      // first tap
        double t1 = 0.0;      // last tap
        double tZero = 0.0;   // zero lag: the end of the lookahead region
        bool valid = false;
    };

    /** Header legend items (left of the readout chip), laid out when their content changes. */
    struct Legend
    {
        juce::Rectangle<float> refL, refR, rt60;
        bool showRefs = false, showRt60 = false;
    };

    void timerCallback() override;

    void updateAxis();
    void analyseTaps();
    void retargetScale();
    void setAmpScale (float newScale);
    void updateAmplitudeLabels();
    void rebuildGeometry();
    void rebuildWaveform();
    void rebuildOverlay();
    void updateReadout();
    void updateChipArea();
    void layoutLegend();
    void updateWarning();
    void updateHover();
    void updateEmptyText();

    void renderStaticLayer();
    void paintEmptyState (juce::Graphics&) const;
    void paintLeftAxis (juce::Graphics&) const;
    void paintHeader (juce::Graphics&) const;
    void paintHover (juce::Graphics&) const;

    float xForTime (double ms) const noexcept;
    double timeForX (float x) const noexcept;
    float gridY (int quarter) const noexcept;        // y of the q-th horizontal grid line (0 = top)
    float axisLabelTop (int quarter) const noexcept; // top of the axis label for that grid line

    //==============================================================================
    // Layout (component coordinates, 1x)
    juce::Rectangle<int> plotArea, sectionLabelArea;
    juce::Rectangle<float> chipArea;

    // Copy of the latest snapshot
    std::array<std::vector<float>, 2> taps;
    int irLength = 0, irCount = 0, decimation = 1, lookahead = 0, refOffset = 0;
    double sampleRate = 48000.0;
    unsigned lastSerial = 0;
    bool haveSnapshot = false;
    TimeAxis axis;

    // Analysis of trace 0
    PathAnalysis analysis;
    std::vector<double> energyTail;   // Schroeder integral: energy from tap i to the end
    float dataPeak = 0.0f;            // max |tap| over all traces
    bool hasPath = false;             // some trace carries meaningful energy
    bool readoutValid = false;        // trace 0 has a direct path worth reading out

    // Peak-hold envelope per physical pixel column (or per tap when taps are fewer)
    int numPoints = 0;
    bool perTap = false;
    std::vector<float> pointX;
    std::vector<int> pointTap;        // representative tap of each point
    std::array<std::vector<float>, 2> pointHi, pointLo;

    // Prebuilt geometry (component coordinates)
    juce::Path positiveFill, negativeFill, dualOutline, dualDashes;
    juce::Path schroederLine, schroederStroke, markerHead, chipGlyph;
    float markerX = 0.0f;

    // Left axis: full scale gliding towards its target, plus its labels
    float ampScale = 0.0f, ampTarget = 0.0f;
    std::array<juce::String, 5> ampLabels;
    juce::String ampExponent;         // non-empty when the labels share a x10^k factor
    float ampFactorWidth = 0.0f, ampExponentWidth = 0.0f;

    // Telemetry
    GoboTelemetry::State state = GoboTelemetry::State::noReference;
    bool refActive = false;
    double telemetryRate = 48000.0;
    juce::String emptyPrimary, emptySecondary;
    float emptyBlockWidth = 0.0f;

    // Direct-path readout chip and header legends
    juce::String readoutKey, rt60Text;
    juce::TextLayout readoutLayout;
    float sectionLabelWidth = 0.0f, refLegendWidth = 0.0f, rt60LabelWidth = 0.0f, rt60ValueWidth = 0.0f;
    Legend legend;

    // Late / unclear-path warning (debounced so it never flickers)
    WarningChip warningChip;
    bool warnCondition = false, warnShown = false;
    double warnConditionSince = 0.0;

    // Hover readout
    float hoverX = -1.0f;
    juce::String hoverText;
    float hoverTextWidth = 0.0f;

    // Static layer cache (panel, grid, fixed axes) at the physical pixel scale
    juce::Image staticLayer;
    float pixelScale = 1.0f;
    bool staticDirty = true;

    JUCE_DECLARE_NON_COPYABLE_WITH_LEAK_DETECTOR (PathView)
};
